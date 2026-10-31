#include <algorithm>
// End-to-end loader tests on the synthetic PS5-style fixtures (tests/fixtures; never game code).
//   test_loader <dir with ps5link output for eboot.bin, libLdrTestMod.prx, libLdrTestDyn.prx>
// The fixtures are x86-64 code written for these tests, recompiled by recompc and linked by ps5link; running
// them is allowed (the project run policy forbids running PS5 titles, not our own synthetic code).
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "../../src/common/nid.hpp"
#include "ldr/bridge.hpp"
#include "ldr/loader.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        if (c) ++g_pass;                                                                 \
        else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)
#define CHECK_EQ(a, b)                                                                                                     \
    do {                                                                                                                   \
        auto _a = (a); auto _b = (b);                                                                                      \
        if (_a == _b) ++g_pass;                                                                                            \
        else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, (long long)_a, (long long)_b); } \
    } while (0)

// ---- host exports the fixtures import --------------------------------------------------------------
static std::mutex g_recLock;
static std::vector<long> g_records;
extern "C" {
int ldr_test_twice(int x) { return 2 * x; }
long ldr_test_many(long a, long b, long c, long d, long e, long f, long g, long h) {
    return a + 10 * b + 100 * c + 1000 * d + 10000 * e + 100000 * f + 1000000 * g + 10000000 * h;
}
double ldr_test_fma(double a, double b, double c) { return a * b + c; }
double ldr_test_mixed(int a, double b, long c, float d, char e, double f, double g, double h, double i, double j, double k, double l, long m,
                      long n, long o, unsigned short p) {
    // every argument contributes distinguishably; checked against the same formula natively
    return a + b * 2 + double(c) / 1e9 + d * 4 + e * 8 + f * 16 + g * 32 + h * 64 + i * 128 + j * 256 + k * 512 + l * 1024 + m * 2048 +
           n * 4096 + o * 8192 + p;
}
unsigned char ldr_test_narrow(unsigned char a, signed char b, short c, bool d) { return (unsigned char)(a + b + c + (d ? 1 : 0)); }
long ldr_test_call_back(long fn, long a, long b) {
    // a guest function pointer from guest code: called back through the bridge (ABI_BRIDGE §5)
    return ldr::GuestFn<long(long, long)>{uint64_t(fn)}(a, b) + 1;
}
double ldr_test_call_back_d(long fn, double a, int b) { return ldr::GuestFn<double(double, int)>{uint64_t(fn)}(a, b); }
void ldr_test_record(long v) {
    std::lock_guard lk(g_recLock);
    g_records.push_back(v);
}
[[noreturn]] void ldr_test_exit(int code) {
    std::fflush(nullptr);
    _exit(code);
}
long ldr_test_host_data = 0x5eed;
}

static int host_shadowed(int x) { return x + 1000; }
static int host_internal(int x) { return x + 100; }
static std::vector<std::string> g_nids;
static std::vector<ldr_host_export> g_exports;
static void registerHost() {
    struct F { const char* name; ldr_guest_fn thunk; };
    const F fns[] = {
        {"ldr_test_twice", &ldr::HostThunk<&ldr_test_twice>},
        {"ldr_test_many", &ldr::HostThunk<&ldr_test_many>},
        {"ldr_test_fma", &ldr::HostThunk<&ldr_test_fma>},
        {"ldr_test_mixed", &ldr::HostThunk<&ldr_test_mixed>},
        {"ldr_test_narrow", &ldr::HostThunk<&ldr_test_narrow>},
        {"ldr_test_call_back", &ldr::HostThunk<&ldr_test_call_back>},
        {"ldr_test_call_back_d", &ldr::HostThunk<&ldr_test_call_back_d>},
        {"ldr_test_record", &ldr::HostThunk<&ldr_test_record>},
        {"ldr_test_exit", &ldr::HostThunk<&ldr_test_exit>},
    };
    g_nids.reserve(16);
    for (const auto& f : fns) {
        g_nids.push_back(ldr::nid::compute(f.name));
        g_exports.push_back({g_nids.back().c_str(), "libkernel", f.name, LDR_EXPORT_FUNC, 0, f.thunk, nullptr});
    }
    // HLE exports the game-shipped libc.prx fixture shadows (libc) or merely shares a NID with (libSceLibcInternal)
    g_nids.push_back(ldr::nid::compute("ldr_test_shadowed"));
    g_exports.push_back({g_nids.back().c_str(), "libc", "ldr_test_shadowed", LDR_EXPORT_FUNC, 0, &ldr::HostThunk<&host_shadowed>, nullptr});
    g_nids.push_back(ldr::nid::compute("ldr_test_internal"));
    g_exports.push_back({g_nids.back().c_str(), "libSceLibcInternal", "ldr_test_internal", LDR_EXPORT_FUNC, 0, &ldr::HostThunk<&host_internal>, nullptr});
    g_nids.push_back(ldr::nid::compute("ldr_test_host_data"));
    g_exports.push_back({g_nids.back().c_str(), "libkernel", "ldr_test_host_data", LDR_EXPORT_DATA, 0, nullptr, &ldr_test_host_data});
    CHECK_EQ(ldr_register_host_exports(g_exports.data(), g_exports.size()), 0);
}

static uint64_t sym(int h, const char* name) {
    uint64_t va = 0;
    if (ldr_module_symbol(h, name, &va) != 0) {
        std::fprintf(stderr, "FAIL: symbol %s: %s\n", name, ldr_last_error());
        ++g_fail;
    }
    return va;
}

// Run fn in a child process; return its exit status / signal and captured stderr.
static int inChild(const std::function<void()>& fn, std::string* err) {
    int p[2];
    if (pipe(p) != 0) return -1;
    std::fflush(nullptr);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 2);
        close(p[0]);
        fn();
        _exit(0);
    }
    close(p[1]);
    char buf[4096];
    ssize_t n;
    while ((n = read(p[0], buf, sizeof buf)) > 0) err->append(buf, size_t(n));
    close(p[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static void* threadMain(void* arg) {
    const uint64_t fn = *static_cast<uint64_t*>(arg);
    ldr_thread_enter(nullptr, 256 << 10);
    // a fresh thread sees the TLS initialisation image, not the main thread's values
    long first = ldr::GuestFn<long()>{fn}();
    long second = ldr::GuestFn<long()>{fn}();
    ldr_thread_leave();
    return reinterpret_cast<void*>((first << 16) | second);
}

static int g_bindKinds[8];
static std::vector<std::string> g_bindMissing;
static void onBind(const ldr_bind_event* e, void*) {
    if (e->kind < 8) g_bindKinds[e->kind]++;
    if (e->kind == LDR_BIND_MISSING_THUNK) g_bindMissing.push_back(e->module->imports[e->import_index].nid);
}

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: test_loader <ps5link output dir>\n"); return 2; }
    const std::string dir = argv[1];
    ldr_config cfg{};
    cfg.verbose = std::getenv("LDR_VERBOSE") ? 1 : 0;
    CHECK_EQ(ldr_init(&cfg), 0);
    registerHost();
    CHECK_EQ(ldr_set_module_directory(dir.c_str()), 0);
    ldr_set_bind_observer(onBind, nullptr);

    // dependency order: libLdrTestMod.prx first, then the executable
    const int he = ldr_load_with_dependencies("eboot.bin");
    if (he < 0) { std::fprintf(stderr, "load eboot.bin: %s\n", ldr_last_error()); return 1; }
    const int hm = ldr_module_by_name("libLdrTestMod.prx");
    CHECK(hm > 0 && hm < he);
    ldr_module_info mi{}, ei{};
    CHECK_EQ(ldr_module_info_get(hm, &mi), 0);
    CHECK_EQ(ldr_module_info_get(he, &ei), 0);
    CHECK(mi.base >= 0x008000000000ull && ei.base > mi.base);           // guest image arena (ABI_BRIDGE §2)
    CHECK_EQ(mi.base & 0x3fffull, 0ull);                                 // 16 KiB placement
    CHECK_EQ(ldr_module_for_address(ei.entry), he);
    CHECK_EQ(ei.tls_index, 1u);                                          // the executable is TLS module 1
    CHECK_EQ(mi.tls_index, 2u);
    const int hc = ldr_module_by_name("libc.prx");                       // game-shipped guest module, no TLS
    CHECK(hc > 0 && hc < he);
    ldr_module_info ci{};
    CHECK_EQ(ldr_module_info_get(hc, &ci), 0);
    CHECK_EQ(ci.tls_index, 0u);

    // binding report: every import reported once, by kind (PX-LAUNCH)
    CHECK(g_bindKinds[LDR_BIND_GUEST] > 0 && g_bindKinds[LDR_BIND_HOST] > 0 && g_bindKinds[LDR_BIND_HOST_DATA] > 0);
    CHECK_EQ(g_bindKinds[LDR_BIND_LIBC_FALLBACK], 1);
    CHECK(std::find(g_bindMissing.begin(), g_bindMissing.end(), std::string("y6725xCd6ls")) != g_bindMissing.end());
    CHECK_EQ(g_bindKinds[LDR_BIND_MISSING], 0);
    ldr_set_bind_observer(nullptr, nullptr);
    {   // LDR_MISSING_FAIL: the same eboot is refused with every gap listed, nothing stubbed (in a child: state is per process)
        std::string err;
        const int rc = inChild([&] {
            ldr_set_missing_import_policy(LDR_MISSING_FAIL);
            ldr_set_bind_observer([](const ldr_bind_event* e, void*) {
                if (e->kind == LDR_BIND_MISSING) std::fprintf(stderr, "MISSING %s\n", e->module->imports[e->import_index].nid);
            }, nullptr);
            // re-run the executable's binding on a copy of its descriptor under a new file name
            ldr_module_info e2{};
            ldr_module_info_get(ldr_module_by_name("eboot.bin"), &e2);
            static ldr_module_desc copy = *e2.desc;
            copy.file_name = "eboot-strict.bin";
            copy.is_executable = 0;
            copy.tls.present = 0;
            static uint64_t bias2 = 0;
            static const ldr_runtime* rt2 = nullptr;
            copy.bias_slot = &bias2;
            copy.runtime_slot = &rt2;
            const int r = ldr_load_descriptor(&copy);
            std::fprintf(stderr, "strict=%d %s\n", r, ldr_last_error());
            std::_Exit(r == LDR_EUNRESOLVED ? 0 : 1);
        }, &err);
        CHECK_EQ(rc, 0);
        CHECK(err.find("MISSING y6725xCd6ls") != std::string::npos);
        CHECK(err.find("nothing is stubbed") != std::string::npos);
    }

    {   // LDR_MISSING_FAIL with a TLS gap: the TLS import is reported like any other and the report goes on
        // (review PX-LOADER M2: the load used to stop at the first TLS gap with the rest of the imports unexamined)
        std::string err;
        const int rc = inChild([&] {
            ldr_set_missing_import_policy(LDR_MISSING_FAIL);
            ldr_set_bind_observer([](const ldr_bind_event* e, void*) {
                if (e->kind == LDR_BIND_MISSING) std::fprintf(stderr, "MISSING %s\n", e->module->imports[e->import_index].nid);
            }, nullptr);
            ldr_module_info e2{};
            ldr_module_info_get(ldr_module_by_name("eboot.bin"), &e2);
            static ldr_module_desc copy = *e2.desc;
            static std::vector<ldr_import> imps(copy.imports, copy.imports + copy.import_count);
            const std::string tlsNid = ldr::nid::compute("mod_tls");
            for (auto& i : imps)
                if (tlsNid == i.nid) i.library = "libNoSuchModule";  // nobody exports mod_tls under that library
            copy.imports = imps.data();
            copy.file_name = "eboot-strict-tls.bin";
            copy.is_executable = 0;
            copy.tls.present = 0;
            static uint64_t bias3 = 0;
            static const ldr_runtime* rt3 = nullptr;
            copy.bias_slot = &bias3;
            copy.runtime_slot = &rt3;
            const int r = ldr_load_descriptor(&copy);
            std::fprintf(stderr, "strict=%d %s\n", r, ldr_last_error());
            std::_Exit(r == LDR_EUNRESOLVED ? 0 : 1);
        }, &err);
        CHECK_EQ(rc, 0);
        CHECK(err.find("MISSING " + ldr::nid::compute("mod_tls")) != std::string::npos);
        CHECK(err.find("MISSING y6725xCd6ls") != std::string::npos);
        CHECK(err.find("strict=-5 eboot-strict-tls.bin: 3 import(s)") != std::string::npos);  // mod_tls + the 2 of the strict run
    }

    {   // An import table entry with no symbol/relocation is still part of the strict binding contract.
        std::string err;
        const std::string orphanNid = ldr::nid::compute("ldr_test_orphan");
        const int rc = inChild([&] {
            ldr_set_missing_import_policy(LDR_MISSING_FAIL);
            ldr_set_bind_observer([](const ldr_bind_event* e, void*) {
                if (e->kind == LDR_BIND_MISSING) std::fprintf(stderr, "MISSING %s\n", e->module->imports[e->import_index].nid);
            }, nullptr);
            ldr_module_info e2{};
            ldr_module_info_get(ldr_module_by_name("eboot.bin"), &e2);
            static ldr_module_desc copy = *e2.desc;
            static std::vector<ldr_import> imps(copy.imports, copy.imports + copy.import_count);
            static ldr_import orphan{};
            bool found = false;
            for (const auto& i : imps) {
                if (i.build_status == LDR_IMPORT_MISSING) {
                    orphan = i;
                    found = true;
                    break;
                }
            }
            if (!found) std::_Exit(2);
            orphan.nid = orphanNid.c_str();
            orphan.library = "libNoSuchModule";
            orphan.module = "orphan";
            orphan.name = "ldr_test_orphan";
            orphan.sym_type = 2;  // STT_FUNC
            imps.push_back(orphan);  // no ldr_symbol points at this entry
            copy.imports = imps.data();
            copy.import_count = uint32_t(imps.size());
            copy.file_name = "eboot-orphan.bin";
            copy.is_executable = 0;
            copy.tls.present = 0;
            static uint64_t bias4 = 0;
            static const ldr_runtime* rt4 = nullptr;
            copy.bias_slot = &bias4;
            copy.runtime_slot = &rt4;
            const int r = ldr_load_descriptor(&copy);
            std::fprintf(stderr, "strict=%d %s\n", r, ldr_last_error());
            std::_Exit(r == LDR_EUNRESOLVED ? 0 : 1);
        }, &err);
        CHECK_EQ(rc, 0);
        CHECK(err.find("MISSING " + orphanNid) != std::string::npos);
        CHECK(err.find("strict=-5 eboot-orphan.bin: 3 import(s)") != std::string::npos);
    }

    ldr_thread_enter(nullptr, 1 << 20);
    CHECK(ldr_current_state() != nullptr);
    {
        // The deepest frame record: rbp -> {saved rbp 0, return address 0}, rsp at it, 16-aligned.
        const auto* gs = static_cast<rt_guest_state*>(ldr_current_state());
        const uint64_t fp = gs->gpr[RT_GS_RBP];
        CHECK(fp != 0 && (fp & 15) == 0 && gs->gpr[RT_GS_RSP] == fp);
        CHECK_EQ(reinterpret_cast<const uint64_t*>(fp)[0], 0ull);
        CHECK_EQ(reinterpret_cast<const uint64_t*>(fp)[1], 0ull);
    }
    // TCB self pointer and DTV (FreeBSD variant II)
    auto* st = static_cast<rt_guest_state*>(ldr_current_state());
    CHECK_EQ(*reinterpret_cast<uint64_t*>(st->fs_base), st->fs_base);
    CHECK(*ldr_tcb_word(1) != 0);

    // module_start + INIT_ARRAY in order: ctor (+1), ctor2 (*10), module_start (+1000 + args) -- AnyPS5 order is
    // DT_INIT first, then the array: ((0 + 1000) + 1) * 10 = 10010
    CHECK_EQ(ldr_start_all(), 0);
    CHECK_EQ(ldr::GuestFn<long()>{sym(hm, "mod_get_inits")}(), 10010L);
    CHECK_EQ(ldr::GuestFn<long()>{sym(hm, "mod_get_counter")}(), 101L);  // ctor ran once
    // R_X86_64_64 against an unresolved weak import keeps its addend: S + A with S = 0 (review L-0 #1)
    CHECK_EQ(ldr::GuestFn<long()>{sym(hm, "mod_weak_off")}(), 16L);

    // guest -> host imports
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_host")}(20), 41);
    CHECK_EQ(ldr::GuestFn<long()>{sym(he, "t_many")}(), 87654321L);     // 7th and 8th argument on the guest stack
    CHECK_EQ(ldr::GuestFn<int()>{sym(he, "t_narrow")}(), (unsigned char)(200 - 5 - 300 + 1));
    CHECK_EQ(ldr::GuestFn<long()>{sym(he, "t_host_data")}(), 0x5eedL);  // host data export, identity mapped
    // guest-module-first binding by (library, NID), as the PS5 loader binds: libc.prx shadows the host's libc export,
    // serves its second export library, and is NOT used for an import naming another library
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_shadowed")}(1), 2001);
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_jmp")}(2), 14);
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_internal")}(1), 101);
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_internal2")}(1), 8);  // HLE miss -> game libc (AnyPS5 WindowsEntryStubBuilder)
    // __stack_chk_guard: a libkernel data import the loader provides; -fstack-protector-all code checks it
    CHECK(ldr_stack_chk_guard() != 0);
    CHECK_EQ(uint64_t(ldr::GuestFn<long()>{sym(he, "t_guard")}()), ldr_stack_chk_guard());
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_canary")}(5), 15);
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_canary")}(63), int((signed char)(63 * 3)));
    // SSE class arguments/results (xmm0-7, the 9th double on the stack), mixed with INTEGER class
    CHECK(ldr::GuestFn<double(double, double, double)>{sym(he, "t_fma")}(1.5, 4.0, 0.25) == 6.25);
    CHECK(ldr::GuestFn<double()>{sym(he, "t_mixed")}() ==
          ldr_test_mixed(-3, 1.5, -40000000000L, 2.25f, 'A', 1, 2, 3, 4, 5, 6, 7, 11, 12, 13, 65535));
    CHECK(ldr::GuestFn<double(double, int)>{sym(he, "t_callback_d")}(2.5, -4) == -10.0);
    CHECK(ldr::GuestFn<float(float, float)>{sym(he, "t_fdiv")}(1.0f, 4.0f) == 0.25f);
    // guest -> guest imports (function, data, initial-exec TLS)
    CHECK_EQ(ldr::GuestFn<int(int)>{sym(he, "t_guest_import")}(5), 13);
    CHECK_EQ(ldr::GuestFn<long()>{sym(he, "t_guest_data")}(), 101L);
    CHECK_EQ(ldr::GuestFn<int()>{sym(he, "t_tls_ie")}(), 7);              // R_X86_64_TPOFF64 into the module's block
    CHECK_EQ(ldr::GuestFn<int()>{sym(hm, "mod_tls_bump")}(), 8);          // general-dynamic via __tls_get_addr
    CHECK_EQ(ldr::GuestFn<int()>{sym(he, "t_tls_ie")}(), 8);              // same block, two access models
    CHECK_EQ(ldr::GuestFn<int()>{sym(he, "t_tls_mod_fn")}(), 8);
    // local-exec TLS in the executable: 41 + 1, bss part + 2
    CHECK_EQ(ldr::GuestFn<long()>{sym(he, "t_tls_local")}(), 44L);
    CHECK_EQ(ldr::GuestFn<long()>{sym(he, "t_tls_local")}(), 47L);
    // RELATIVE function-pointer table + indirect calls through the address table
    CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(0, 6, 7), 13L);
    CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(1, 6, 7), 42L);
    CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(2, 6, 7), -1L);
    {   // host override of a guest function entry (ldr_override_install, RHI-P0): the guest's indirect call through
        // ops[1] (op_mul) reaches the wrapper, which calls the module's own entry and adjusts the result; removal
        // restores the original; a non-entry or a second install is refused
        const uint64_t opsVa = sym(he, "ops");
        const uint64_t opMul = opsVa ? *reinterpret_cast<const uint64_t*>(opsVa + 8) : 0;
        static ldr_guest_fn s_orig = nullptr;
        static int s_calls = 0;
        auto wrap = +[](void* c) {
            ++s_calls;
            s_orig(c);
            static_cast<rt_guest_state*>(c)->gpr[RT_GS_RAX] += 1000;
        };
        CHECK(opMul != 0);
        CHECK_EQ(ldr_override_install(opMul, wrap, &s_orig), 0);
        CHECK(s_orig != nullptr && s_orig != wrap);
        CHECK(ldr_lookup(opMul) == wrap);
        CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(1, 6, 7), 1042L);
        CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(0, 6, 7), 13L);  // other entries untouched
        CHECK_EQ(ldr::GuestFn<long(long, long)>{opMul}(3, 5), 1015L);                      // host -> guest call too
        CHECK_EQ(s_calls, 2);
        CHECK(ldr_override_install(opMul, wrap, nullptr) != 0);                            // already overridden
        CHECK(ldr_override_install(opMul + 1, wrap, nullptr) != 0);                        // not an entry
        CHECK_EQ(ldr_override_remove(opMul), 0);
        CHECK(ldr_lookup(opMul) == s_orig);
        CHECK_EQ(ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(1, 6, 7), 42L);
        CHECK_EQ(s_calls, 2);
    }
    // host -> guest callbacks (a guest function pointer passed to a host export) and nesting
    CHECK_EQ(ldr::GuestFn<long(long, long)>{sym(he, "t_callback")}(3, 4), 305L);
    CHECK_EQ(ldr::GuestFn<long(long)>{sym(he, "t_nested")}(10), 23L);    // guest -> host -> guest -> host
    // 7 integer arguments host -> guest (one on the guest stack)
    CHECK_EQ(ldr::GuestFn<long(long, long, long, long, long, long, long)>{sym(he, "t_add7")}(1, 1, 1, 1, 1, 1, 100), 721L);
    // the interrupted frame survives a nested call: rsp unchanged
    {
        const uint64_t rsp = st->gpr[RT_GS_RSP];
        (void)ldr::GuestFn<int(int)>{sym(he, "t_host")}(1);
        CHECK_EQ(st->gpr[RT_GS_RSP], rsp);
    }

    // a second guest thread gets its own TLS (initialisation image) and its own DTV
    {
        uint64_t fn = sym(he, "t_tls_local");
        pthread_t t;
        pthread_create(&t, nullptr, threadMain, &fn);
        void* r = nullptr;
        pthread_join(t, &r);
        CHECK_EQ(reinterpret_cast<long>(r), (44L << 16) | 47L);
        CHECK_EQ(ldr::GuestFn<long()>{fn}(), 50L);  // main thread's block untouched
    }

    // dynlib: a module loaded after threads exist (dynamic TLS block, no TPOFF), dlsym, module_stop, unload
    {
        int res = -1;
        const int hd = ldr_dynlib_load_start("/app0/sce_module/libLdrTestDyn.prx", 3, 0, &res);
        CHECK(hd > 0);
        CHECK_EQ(res, 0);
        uint64_t va = 0;
        CHECK_EQ(ldr_dynlib_dlsym(hd, "dyn_tls_next", &va), 0);
        CHECK_EQ(ldr::GuestFn<long()>{va}(), 1001L);
        CHECK_EQ(ldr::GuestFn<long()>{va}(), 1002L);
        CHECK_EQ(ldr_dynlib_dlsym(hd, ldr::nid::compute("dyn_get_started").c_str(), &va), 0);  // by NID
        CHECK_EQ(ldr::GuestFn<long()>{va}(), 3L);                                           // module_start got args = 3
        CHECK_EQ(ldr_dynlib_dlsym(hd, "no_such_symbol", &va), LDR_ENOENT);
        ldr_module_info di{};
        CHECK_EQ(ldr_module_info_get(hd, &di), 0);
        CHECK_EQ(di.tls_offset, 0);  // not in the static area: the surplus is for initial-exec modules only when it fits
        {
            std::lock_guard lk(g_recLock);
            g_records.clear();
        }
        int stop = 0;
        CHECK_EQ(ldr_dynlib_stop_unload(hd, 0, 0, &stop), 0);
        CHECK_EQ(stop, 77);
        {
            std::lock_guard lk(g_recLock);
            // FINI_ARRAY in reverse (dtor2 records -20, dtor records -10), then DT_FINI (module_stop records -30)
            CHECK(g_records == (std::vector<long>{-20, -10, -30}));
        }
        CHECK_EQ(ldr_module_info_get(hd, &di), LDR_ESRCH);
        CHECK(ldr_lookup(di.image_start ? di.image_start : 1) == nullptr);
        // load again: fresh image, fresh TLS
        const int hd2 = ldr_dynlib_load_start("libLdrTestDyn.prx", 3, 0, &res);
        CHECK(hd2 > 0 && hd2 != hd);
        CHECK_EQ(ldr_dynlib_dlsym(hd2, "dyn_tls_next", &va), 0);
        CHECK_EQ(ldr::GuestFn<long()>{va}(), 1001L);
    }

    // a module the executable is bound to cannot be unloaded under it (review PX-LOADER M3: the image was unmapped and the
    // eboot's GOT entries for mod_add3 / mod_counter / mod_tls dangled)
    {
        int stop = -1;
        CHECK_EQ(ldr_dynlib_stop_unload(hm, 0, 0, &stop), LDR_EBUSY);
        CHECK(std::string(ldr_last_error()).find("still imported by") != std::string::npos);
        ldr_module_info mi2{};
        CHECK_EQ(ldr_module_info_get(hm, &mi2), 0);
        CHECK_EQ(mi2.started, 1u);
        const int again = ldr::GuestFn<int(int)>{sym(he, "t_guest_import")}(5);  // still mapped and bound (mod_add3 may keep state)
        CHECK(again > 0);
    }

    // fatal paths, each in a child process
    {
        std::string err;
        int rc = inChild([&] { ldr::GuestFn<int(int)>{sym(he, "t_missing")}(1); }, &err);
        CHECK_EQ(rc, 128 + SIGABRT);
        CHECK(err.find("unresolved import y6725xCd6ls") != std::string::npos);
        CHECK(err.find("ldr_test_missing") != std::string::npos);
        CHECK(err.find("eboot.bin") != std::string::npos);
    }
    {
        std::string err;
        int rc = inChild([&] { ldr::GuestFn<long(int, long, long)>{sym(he, "t_table")}(1000, 0, 0); }, &err);
        CHECK(rc != 0);  // out-of-range index: reads a non-function word -> fatal miss, or a fault
    }
    {
        std::string err;
        int rc = inChild([&] { ldr::GuestFn<int()>{ei.image_start + 1}(); }, &err);
        CHECK_EQ(rc, 128 + SIGABRT);
        CHECK(err.find("not a recompiled function entry") != std::string::npos);
    }
    {
        std::string err;
        int rc = inChild([&] {
            pthread_t t;
            pthread_create(&t, nullptr, [](void*) -> void* {  // no ldr_thread_enter: host-only thread
                ldr::GuestFn<int(int)>{0}(1);
                return nullptr;
            }, nullptr);
            pthread_join(t, nullptr);
        }, &err);
        CHECK_EQ(rc, 128 + SIGABRT);
        CHECK(err.find("not a guest thread") != std::string::npos);
    }
    // the entry point: EntryParams {argc, pad, argv[]}, exits through a host export
    {
        std::string err;
        int rc = inChild([&] {
            const char* av[] = {"/app0/eboot.bin", "x"};
            ldr_run_entry(he, 2, av, 0);
        }, &err);
        CHECK_EQ(rc, (2 + '/' + 'x') & 0x7f);
    }

    std::printf("test_loader: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
