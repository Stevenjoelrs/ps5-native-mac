// bridge.hpp — the SysV-x86-64 guest <-> AAPCS64 host call bridge for scalar signatures (R-5, ABI_BRIDGE.md).
//
//   ldr::HostThunk<&fn>   guest -> host: a guest-callable thunk (ldr_guest_fn) for the native function fn.
//                         Bound to an import slot, it is entered exactly like a recompiled guest function:
//                         the guest `call` has pushed the return address, arguments are in the guest
//                         registers / guest stack per SysV. It reads them, calls fn (an ordinary AAPCS64
//                         call compiled by clang), writes rax / xmm0, and pops the return address (the
//                         recompiled caller expects callee-pops-return-address, i.e. `ret` semantics).
//   ldr::GuestFn<R(A...)> host -> guest: calls recompiled guest code at a guest VA on the calling guest
//                         thread (ABI_BRIDGE §5): saves the interrupted guest frame, marshals arguments,
//                         aligns the guest stack, pushes the return sentinel, runs the native body found
//                         through the address table, reads the result, restores the frame.
//
// The signature is taken from the C++ type of fn / the GuestFn template argument at compile time, so it can
// never drift from the library (ABI_BRIDGE §3.1: "hand-written signatures are not allowed").
// Supported (SysV classes INTEGER and SSE, one eightbyte each): bool, char/short/int/long/long long (signed
// and unsigned), enums, pointers, lvalue references (passed as pointers), std::nullptr_t, float, double.
// Everything else — struct/union by value, long double (X87), __int128, __m128/__m256, variadic functions —
// is a compile-time error here and needs the R-4 thunk generator (item R-4).
//
// Rules implemented (ABI_BRIDGE §3 item 2-4, §5 items 2-6; pinned by tests/unit/test_bridge_abi.cpp against
// clang -target x86_64-sie-ps5 code):
//   * INTEGER args in rdi, rsi, rdx, rcx, r8, r9; SSE args in xmm0-7; the rest on the guest stack at
//     [rsp + 8 + 8k] in argument order across both classes, one 8-byte slot each (scalars only, so every
//     stack argument is 8 bytes and 8-aligned);
//   * guest->host: arguments are truncated to the declared type (bits above an int/short/char/bool are
//     undefined in SysV); results are widened (sign/zero extension) into rax; float/double results go to the
//     low bytes of xmm0 with the rest of xmm0 zeroed;
//   * host->guest: narrow integer arguments are sign/zero-extended to 64 bits; al = number of vector registers
//     used; DF = 0; the guest stack is lowered past the 128-byte red zone, aligned so that rsp + 8 is a
//     multiple of 16 at entry, the return sentinel is pushed; the result is truncated to the declared type;
//     rip, rsp, the GPR block and the flags of the interrupted frame are restored afterwards.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <tuple>
#include <type_traits>
#include <utility>

#include "guest_state.h"
#include "ldr/loader.h"

namespace ldr {

namespace detail {

template <class T>
using Bare = std::remove_cv_t<std::remove_reference_t<T>>;

template <class T>
constexpr bool kIsRef = std::is_lvalue_reference_v<T>;

template <class T>
constexpr bool kIsInteger = kIsRef<T> || std::is_integral_v<Bare<T>> || std::is_enum_v<Bare<T>> || std::is_pointer_v<Bare<T>> ||
                            std::is_null_pointer_v<Bare<T>>;
template <class T>
constexpr bool kIsSse = !kIsRef<T> && (std::is_same_v<Bare<T>, float> || std::is_same_v<Bare<T>, double>);

template <class T>
constexpr bool supportedArg() {
    if constexpr (std::is_void_v<T>) return false;
    else if constexpr (kIsRef<T>) return true;
    else if constexpr (kIsInteger<T>) return sizeof(Bare<T>) <= 8;
    else return kIsSse<T>;
}
template <class T>
constexpr bool kSupportedArg = supportedArg<T>();

template <class T>
constexpr bool supportedRet() {
    if constexpr (std::is_void_v<T>) return true;
    else return !kIsRef<T> && supportedArg<T>();
}
template <class T>
constexpr bool kSupportedRet = supportedRet<T>();

constexpr int kIntRegs[6] = {RT_GS_RDI, RT_GS_RSI, RT_GS_RDX, RT_GS_RCX, RT_GS_R8, RT_GS_R9};

inline std::uint64_t rd64(std::uint64_t a) { std::uint64_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), 8); return v; }
inline void wr64(std::uint64_t a, std::uint64_t v) { std::memcpy(reinterpret_cast<void*>(a), &v, 8); }

// raw 64-bit register/slot image -> declared type (truncating, as SysV leaves upper bits undefined)
template <class T>
T fromInteger(std::uint64_t raw) {
    if constexpr (kIsRef<T>) {
        return *reinterpret_cast<std::remove_reference_t<T>*>(static_cast<std::uintptr_t>(raw));
    } else {
        using B = Bare<T>;
        if constexpr (std::is_same_v<B, bool>) return static_cast<std::uint8_t>(raw) != 0;
        else if constexpr (std::is_pointer_v<B>) return reinterpret_cast<B>(static_cast<std::uintptr_t>(raw));
        else if constexpr (std::is_null_pointer_v<B>) return nullptr;
        else if constexpr (std::is_enum_v<B>) return static_cast<B>(static_cast<std::underlying_type_t<B>>(raw));
        else return static_cast<B>(raw);
    }
}
// declared type -> 64-bit register image, widened by its own signedness
template <class T>
std::uint64_t toInteger(T v) {
    if constexpr (kIsRef<T>) {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&v));
    } else {
        using B = Bare<T>;
        if constexpr (std::is_same_v<B, bool>) return v ? 1u : 0u;
        else if constexpr (std::is_pointer_v<B>) return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(v));
        else if constexpr (std::is_null_pointer_v<B>) return 0;
        else if constexpr (std::is_enum_v<B>) return toInteger(static_cast<std::underlying_type_t<B>>(v));
        else if constexpr (std::is_signed_v<B>) return static_cast<std::uint64_t>(static_cast<std::int64_t>(v));
        else return static_cast<std::uint64_t>(v);
    }
}

[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// host->guest: the value as passed in a register/slot (an lvalue reference travels as a pointer)
template <class A, class V>
auto passed(V& v) {
    if constexpr (kIsRef<A>) return &v;
    else return static_cast<A>(v);
}

// Argument reader for a guest->host crossing.
struct InReader {
    rt_guest_state* c;
    std::uint64_t stack;  // address of the first stack argument: guest rsp + 8 (past the return address)
    int gp = 0, sse = 0;
    template <class T>
    T next() {
        static_assert(kSupportedArg<T>, "argument type needs the R-4 thunk generator (struct/long double/__int128/vector by value)");
        if constexpr (kIsSse<T>) {
            T v;
            if (sse < 8) std::memcpy(&v, c->ymm[sse++], sizeof v);
            else { std::memcpy(&v, reinterpret_cast<const void*>(stack), sizeof v); stack += 8; }
            return v;
        } else {
            std::uint64_t raw;
            if (gp < 6) raw = c->gpr[kIntRegs[gp++]];
            else { raw = rd64(stack); stack += 8; }
            return fromInteger<T>(raw);
        }
    }
};

template <class R>
void storeResult(rt_guest_state* c, R r) {
    if constexpr (kIsSse<R>) {
        std::memset(c->ymm[0], 0, 16);
        std::memcpy(c->ymm[0], &r, sizeof r);
    } else {
        c->gpr[RT_GS_RAX] = toInteger<R>(r);
    }
}

template <class F>
struct FnTraits;
template <class R, class... A>
struct FnTraits<R (*)(A...)> {
    using Ret = R;
    using Args = std::tuple<A...>;
    static constexpr bool variadic = false;
};
template <class R, class... A>
struct FnTraits<R (*)(A...) noexcept> : FnTraits<R (*)(A...)> {};
template <class R, class... A>
struct FnTraits<R (*)(A..., ...)> {
    static constexpr bool variadic = true;
};
template <class R, class... A>
struct FnTraits<R (*)(A..., ...) noexcept> : FnTraits<R (*)(A..., ...)> {};

extern "C" __attribute__((weak)) const char* ldr_describe_current_exception();

template <auto F, class R, class... A>
void hostThunkImpl(void* vctx, R (*)(A...)) {
    static_assert(kSupportedRet<R>, "return type needs the R-4 thunk generator");
    static_assert((kSupportedArg<A> && ...), "argument type needs the R-4 thunk generator");
    auto* c = static_cast<rt_guest_state*>(vctx);
    const std::uint64_t rsp = c->gpr[RT_GS_RSP];
    c->rip = rd64(rsp);  // guest return address of the import call (CurrentGuestPc, diagnostics)
    InReader in{c, rsp + 8};
    try {
        // braced initialisation evaluates the reads left to right (argument order matters for the stack)
        std::tuple<A...> args{in.template next<A>()...};
        if constexpr (std::is_void_v<R>) std::apply(F, std::move(args));
        else storeResult<R>(c, std::apply(F, std::move(args)));
    } catch (const std::exception& e) {
        fatal("host export threw C++ exception '%s' into guest code (guest return address 0x%llx)", e.what(),
              (unsigned long long)c->rip);
    } catch (...) {
        // Non-std exceptions (e.g. an Objective-C NSException raised by Metal API validation): the launcher's
        // ObjC++ main defines ldr_describe_current_exception to name it (type + reason).
        const char* what = ldr_describe_current_exception ? ldr_describe_current_exception() : nullptr;
        if (what) fatal("host export threw %s into guest code (guest return address 0x%llx)", what, (unsigned long long)c->rip);
        fatal("host export threw a C++ exception into guest code (guest return address 0x%llx)", (unsigned long long)c->rip);
    }
    c->gpr[RT_GS_RSP] = rsp + 8;  // `ret`: pop the guest return address
}

}  // namespace detail

// Guest-callable thunk for a host function (bind with LDR_EXPORT_FUNC in ldr_host_export).
template <auto F>
void HostThunk(void* ctx) {
    using T = detail::FnTraits<decltype(F)>;
    static_assert(!T::variadic, "variadic exports need the R-4 thunk generator (guest va_list construction, ABI_BRIDGE §3.2)");
    detail::hostThunkImpl<F>(ctx, F);
}

// ---- host -> guest ------------------------------------------------------------------------------

// The calling thread's guest state (rt_guest_state), aborting when the thread is not a guest thread:
// ABI_BRIDGE §5 item 1 forbids guest calls from host-only threads (audio callbacks, Metal handlers).
rt_guest_state* RequireState(const char* what);
// Address-table lookup with the fatal miss path (guest VA in the diagnostic).
ldr_guest_fn RequireTarget(std::uint64_t va, const char* what, std::uint64_t* bias = nullptr);
// The return sentinel pushed by every host->guest call (a guest VA in the never-mapped slot window).
std::uint64_t ReturnSentinel();

template <class Sig>
struct GuestFn;

template <class R, class... A>
struct GuestFn<R(A...)> {
    static_assert(detail::kSupportedRet<R>, "return type needs the R-4 thunk generator");
    static_assert((detail::kSupportedArg<A> && ...), "argument type needs the R-4 thunk generator");

    std::uint64_t address = 0;

    R operator()(A... a) const {
        rt_guest_state* c = RequireState("GuestFn call");
        // §5 item 2: save what the interrupted guest frame needs back
        std::uint64_t saved[RT_GS_GPR_COUNT];
        std::memcpy(saved, c->gpr, sizeof saved);
        const std::uint64_t savedRip = c->rip;
        std::uint8_t savedFlags[7] = {c->cf, c->pf, c->af, c->zf, c->sf, c->of, c->df};

        // §5 item 3: classify
        std::uint64_t ints[sizeof...(A) + 1] = {};
        std::uint64_t stack[sizeof...(A) + 1] = {};
        int nInt = 0, nSse = 0, nStack = 0;
        auto put = [&](auto v) {
            using T = decltype(v);
            if constexpr (detail::kIsSse<T>) {
                if (nSse < 8) {
                    std::memset(c->ymm[nSse], 0, 16);
                    std::memcpy(c->ymm[nSse], &v, sizeof v);
                    ++nSse;
                } else {
                    std::uint64_t slot = 0;
                    std::memcpy(&slot, &v, sizeof v);
                    stack[nStack++] = slot;
                }
            } else {
                const std::uint64_t raw = detail::toInteger<T>(v);
                if (nInt < 6) ints[nInt++] = raw;
                else stack[nStack++] = raw;
            }
        };
        (put(detail::passed<A>(a)), ...);
        (void)ints;
        // §5 item 4: below the red zone, room for stack args, rsp + 8 = 0 mod 16 at entry, sentinel pushed
        std::uint64_t rsp = c->gpr[RT_GS_RSP];
        rsp -= 128;
        rsp -= 8 * std::uint64_t(nStack);
        rsp &= ~std::uint64_t(15);
        const std::uint64_t argBase = rsp;
        for (int i = 0; i < nStack; ++i) detail::wr64(argBase + 8 * std::uint64_t(i), stack[i]);
        rsp -= 8;
        detail::wr64(rsp, ReturnSentinel());
        for (int i = 0; i < nInt; ++i) c->gpr[detail::kIntRegs[i]] = ints[i];
        c->gpr[RT_GS_RAX] = std::uint64_t(nSse);  // al = vector registers used (variadic callees)
        c->gpr[RT_GS_RSP] = rsp;
        c->df = 0;
        // §5 item 5. The callee reads its image's load bias from the context (recompc: rb = recomp_ctx_load_bias(c)),
        // so publish the target's and give the interrupted frame its own back afterwards (DESIGN.md §2).
        std::uint64_t bias = 0;
        ldr_guest_fn fn = RequireTarget(address, "GuestFn call", &bias);
        const std::uint64_t savedBias = c->module_load_bias;
        const std::uint8_t savedBiasValid = c->module_load_bias_valid;
        c->module_load_bias = bias;
        c->module_load_bias_valid = 1;
        fn(c);
        c->module_load_bias = savedBias;
        c->module_load_bias_valid = savedBiasValid;
        if (c->module_context_reserved != 0) {  // recomp_rt.h non-local transfer that found no guest frame below here
            detail::fatal("guest function 0x%llx: a non-local transfer (C++ exception resume / longjmp) to pc 0x%llx rsp 0x%llx "
                          "crossed the host boundary (its target frame is outside this guest call)", (unsigned long long)address,
                          (unsigned long long)c->dispatch_pc, (unsigned long long)c->module_context_reserved);
        }
        if (c->gpr[RT_GS_RSP] != argBase) {
            detail::fatal("guest function 0x%llx returned with unbalanced rsp (0x%llx, expected 0x%llx)", (unsigned long long)address,
                          (unsigned long long)c->gpr[RT_GS_RSP], (unsigned long long)argBase);
        }
        // §5 item 6: result truncated to the declared type, then restore
        if constexpr (std::is_void_v<R>) {
            restore(c, saved, savedRip, savedFlags);
        } else if constexpr (detail::kIsSse<R>) {
            R r;
            std::memcpy(&r, c->ymm[0], sizeof r);
            restore(c, saved, savedRip, savedFlags);
            return r;
        } else {
            R r = detail::fromInteger<R>(c->gpr[RT_GS_RAX]);
            restore(c, saved, savedRip, savedFlags);
            return r;
        }
    }

private:
    static void restore(rt_guest_state* c, const std::uint64_t* saved, std::uint64_t rip, const std::uint8_t* f) {
        std::memcpy(c->gpr, saved, sizeof(std::uint64_t) * RT_GS_GPR_COUNT);
        c->rip = rip;
        c->cf = f[0]; c->pf = f[1]; c->af = f[2]; c->zf = f[3]; c->sf = f[4]; c->of = f[5]; c->df = f[6];
    }
};

}  // namespace ldr

// One host export table row for a scalar-signature function: {nid, library, name, FUNC, thunk}.
#define LDR_EXPORT_FUNC_ROW(nid, library, fn) \
    ldr_host_export { nid, library, #fn, LDR_EXPORT_FUNC, 0, &::ldr::HostThunk<&fn>, nullptr }
#define LDR_EXPORT_DATA_ROW(nid, library, obj) \
    ldr_host_export { nid, library, #obj, LDR_EXPORT_DATA, 0, nullptr, (void*)&obj }
