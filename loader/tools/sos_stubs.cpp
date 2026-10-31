// sos_stubs.cpp: launcher-side host exports for God of War Sons of Sparta (PPSA28997, Unity IL2CPP) tier-A imports
// that runtime/prx does not implement (build/notes/sos-phase1.md section 5). Built only with -DLDR_SOS_STUBS=ON
// (build/sos-launcher-stubs); registered after the generated table, so they bind exactly where the import was
// MISSING at build time ("missing at build time but a host export is linked now"). APS5_SOS_STUBS=0 registers
// nothing (A/B in one binary). Each stub logs its first call: "[sos-stub] <name> ...".
//
// Semantics are the minimum a title can continue with, not hardware-exact:
//   libSceAgc         sceAgcGetIsTrinityMode -> *result = 0 (not a PS5 Pro; KytyPS5 AgcGetIsTrinityMode(uint8_t*)),
//                     dbOlWdppb4o = AnyPS5 sceAgcUnknownCreateInterpolantMapping (split-f16 interpolant values),
//                     ported onto the runtime's exported ShaderUtils helpers + driver ABI resolution,
//                     -KRzWekV120 = KytyPS5 AgcUnknownKRzWekV120: SET_UCONFIG_REG_INDEX VGT_INDEX_TYPE (0x243)
//                     packet (the Metal CP already decodes it: gfx/metal/cp/src/Pm4.cpp opcode 0x7a/0x243)
//   libSceAgcDriver   SetTFRing / SetHsOffchipParam: recorded, no-op (no tessellation rings on Metal)
//   libScePad         scePadRead = one ScePadData from the existing PadReadState path (returns 1);
//                     motion / tilt / angular-deadband no-op; device class STANDARD; not a remote controller
//   libSceMouse       init/open ok, read = no data (connected false), as KytyPS5
//   libSceRemoteplay  initialised, status 0 (disconnected)
//   libSceAudioOut    port state: primary output, stereo, volume 127; pad-speaker mix level no-op
//   libSceAvPlayer    log callback / available bandwidth: accepted, ignored
//   libSceAudioIn     no capture device: open -> PORT_FULL, everything else INVALID_HANDLE
//   Signin / VrSetup / WebBrowser dialogs: initialise ok; open finishes at once with USER_CANCELED
#include <array>
#include <csignal>
#include <pthread.h>
#include <sys/ucontext.h>
#include <atomic>
#include <strings.h>
#include <utility>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include "guest_state.h"
#include <ctime>

#include "ldr/bridge.hpp"
#include "ldr/loader.h"

#include "SceShaders.hpp"
#include "SceTypes.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"
#include "prx/libSceAgc/Shader/include/ShaderUtils.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"
#include "prx/libkernel/System/include/GuestExceptions.hpp"
#include "prx/libSceVideoOut/include/Buffer.hpp"
#include "prx/libSceVideoOut/include/Output.hpp"

// runtime/prx exports used here (libruntime_prx.a; declared in their own .cpp only)
extern "C" int PadReadState_nid_postfix(int handle, void* out);
extern "C" std::int64_t fstat_nid_disambig1_nid_postfix(int d, void* sb);  // POSIX fstat: 0 / -1 + guest errno
extern "C" int sceNetRecvfrom_nid_postfix(int s, void* buf, std::size_t len, int flags, void* from, std::uint32_t* fromlen);
extern "C" int sceNetSendto_nid_postfix(int s, const void* msg, std::size_t len, int flags, const void* to, std::uint32_t tolen);
extern "C" int* sceNetErrnoLoc_nid_postfix();

namespace {

std::atomic<std::uint64_t> g_seen{0};
void Once(int bit, const char* what) {
    const std::uint64_t m = 1ull << bit;
    if ((g_seen.fetch_or(m) & m) == 0) std::fprintf(stderr, "[sos-stub] %s (first call)\n", what);
}

// ---- libSceAgc -----------------------------------------------------------------------------------
void AgcGetIsTrinityMode(std::uint8_t* result) {
    Once(0, "sceAgcGetIsTrinityMode -> 0");
    if (result != nullptr) *result = 0;
}

constexpr std::uint32_t kInterpolantRegisterCount = 32;
constexpr std::uint32_t kInterpolantF16HiOnly = 2;

std::uint32_t InterpolantValue(std::uint32_t psWord, const ShaderSemantic* gsSemantic) {
    const std::uint32_t value = ((psWord & 0x00300000u) != 0) ? CreateInterpolantF16Value(psWord, gsSemantic)
                                                                : CreateInterpolantNonF16Value(psWord, gsSemantic);
    return gsSemantic == nullptr ? CreateInterpolantDefaultValue(value, psWord)
                                 : CreateInterpolantMappingValue(value, psWord, ShaderSemanticWord(*gsSemantic));
}

// AnyPS5 CreateInterpolantF16HiValue (shbuild/anyps5 libSceAgc/Shader/src/InterpolantMapping.cpp)
std::uint32_t InterpolantF16HiValue(std::uint32_t psWord, const ShaderSemantic* gsSemantic) {
    std::uint32_t value = ((psWord << 4u) & 0x03000000u) | 0x00080000u;
    if (gsSemantic == nullptr || (psWord & ShaderSemanticWord(*gsSemantic) & 0x00200000u) == 0) value |= 0x00000020u;
    value = ApplyInterpolantDefaultValueHi(value, psWord);
    value |= ((psWord >> 30u) & 0x3u) << 8u;
    if (gsSemantic == nullptr) return value;
    value |= (ShaderSemanticWord(*gsSemantic) >> 8u) & 0x1Fu;
    if ((psWord & 0x01400000u) != 0) value |= 0x00000400u;
    return value;
}

std::uint32_t InterpolantValueSplitF16(std::uint32_t psWord, const ShaderSemantic* gsSemantic) {
    return (((psWord >> 20u) & 0x3u) == kInterpolantF16HiOnly) ? InterpolantF16HiValue(psWord, gsSemantic)
                                                                : InterpolantValue(psWord, gsSemantic);
}

// AnyPS5 CreateInterpolantMapping(..., CreateInterpolantValueSplitF16, fillIdentityTail = true). Malformed input
// returns SCE_AGC_ERROR_INVALID_ARGUMENT-like 0x8A6C000A instead of throwing across the guest boundary.
int AgcUnknownCreateInterpolantMapping(ShaderRegister* out, const Shader* gs, const Shader* ps) {
    Once(1, "dbOlWdppb4o (sceAgcUnknownCreateInterpolantMapping, split f16)");
    constexpr int kInvalid = static_cast<int>(0x8A6C000Au);
    if (out == nullptr) return kInvalid;
    if (ps != nullptr && ps->num_input_semantics > kInterpolantRegisterCount) return kInvalid;
    AgcDriver::ShaderPreparationScope transaction;
    ShaderRegister values[kInterpolantRegisterCount] = {};
    if (ps == nullptr || ps->num_input_semantics == 0) {
        FillIdentityInterpolants(values, 0);
        if (ps != nullptr) {
            AgcDriverResolveShaderAbi_nid_postfix(ps, {values, kInterpolantRegisterCount}, {});
            if (gs != nullptr) AgcDriverResolveGraphicsAbi_nid_postfix(gs, ps, 0);
        }
        transaction.Commit();
        std::memcpy(out, values, sizeof values);
        return 0;
    }
    if (ps->input_semantics == nullptr || gs == nullptr || (gs->num_output_semantics != 0 && gs->output_semantics == nullptr))
        return kInvalid;
    for (std::uint32_t i = 0; i < ps->num_input_semantics; ++i) {
        const ShaderSemantic& s = ps->input_semantics[i];
        SetInterpolantRegister(values, i, InterpolantValueSplitF16(ShaderSemanticWord(s), FindOutputSemantic(gs, s.semantic)));
    }
    FillIdentityInterpolants(values, ps->num_input_semantics);
    AgcDriverResolveShaderAbi_nid_postfix(ps, {values, kInterpolantRegisterCount}, {});
    AgcDriverResolveGraphicsAbi_nid_postfix(gs, ps, 0);
    transaction.Commit();
    std::memcpy(out, values, sizeof values);
    return 0;
}

std::uint32_t* AgcUnknownKRzWekV120(CommandBuffer* buf, std::uint32_t arg1, std::uint32_t arg2, std::uint32_t arg3) {
    Once(2, "-KRzWekV120 (SET_UCONFIG_REG_INDEX VGT_INDEX_TYPE)");
    if (buf == nullptr) return nullptr;
    std::uint32_t* cmd = Agc::Command::Allocate(buf, 3, "-KRzWekV120");
    if (cmd == nullptr) return nullptr;
    cmd[0] = 0xc0017a00u;
    cmd[1] = 0x20000243u;
    cmd[2] = 0x400u | (arg1 & 0x3u) | ((arg2 & 0x3u) << 6u) | ((arg3 & 0x1u) << 14u);
    return cmd;
}

// ---- libSceAgcDriver -----------------------------------------------------------------------------
std::atomic<std::uint64_t> g_tfRingBase{0}, g_tfRingSize{0}, g_hsOffchip[3];
int AgcDriverSetTFRing(const void* base, std::uint32_t size) {
    Once(3, "sceAgcDriverSetTFRing (recorded, no-op)");
    g_tfRingBase = reinterpret_cast<std::uintptr_t>(base);
    g_tfRingSize = size;
    return 0;
}
int AgcDriverSetHsOffchipParam(std::uint64_t v0, std::uint64_t v1, std::uint64_t v2) {
    Once(4, "sceAgcDriverSetHsOffchipParam (recorded, no-op)");
    g_hsOffchip[0] = v0;
    g_hsOffchip[1] = v1;
    g_hsOffchip[2] = v2;
    return 0;
}

// ---- libScePad -----------------------------------------------------------------------------------
constexpr int kPadInvalidArg = static_cast<int>(0x80920001u);
constexpr std::size_t kPadDataSize = 120;  // runtime/prx/libScePad/Pad.cpp PadData
constexpr std::size_t kPadConnectedOffset = 0x4c;  // PadData::connected (after touch_data)
constexpr std::size_t kPadUniqueLenOffset = 0x6b;  // PadData::device_unique_data_len

int PadRead(int handle, void* data, int num) {
    Once(5, "scePadRead (one ScePadData via PadReadState)");
    if (data == nullptr || num < 1) return kPadInvalidArg;
    const int rc = PadReadState_nid_postfix(handle, data);
    return rc < 0 ? rc : 1;
}
int PadSetMotionSensorState(int, bool) { Once(6, "scePadSetMotionSensorState (no-op)"); return 0; }
int PadSetTiltCorrectionState(int, bool) { Once(7, "scePadSetTiltCorrectionState (no-op)"); return 0; }
int PadSetAngularVelocityDeadbandState(int, bool) { Once(8, "scePadSetAngularVelocityDeadbandState (no-op)"); return 0; }
int PadDeviceClassGetExtendedInformation(int, void* info) {
    Once(9, "scePadDeviceClassGetExtendedInformation (STANDARD)");
    if (info == nullptr) return kPadInvalidArg;
    std::memset(info, 0, 20);  // {int32 deviceClass = STANDARD(0); u8 reserved[4]; u8 classData[12]}
    return 0;
}
int PadDeviceClassParseData(int, const void* data, void* classData) {
    Once(10, "scePadDeviceClassParseData (STANDARD)");
    if (data == nullptr || classData == nullptr) return kPadInvalidArg;
    auto* out = static_cast<std::uint8_t*>(classData);  // {int32 deviceClass; bool dataValid; u8 reserved[3]; u8 classData[16]}
    std::memset(out, 0, 24);
    const auto* in = static_cast<const std::uint8_t*>(data);
    out[4] = in[kPadConnectedOffset];
    static_assert(kPadUniqueLenOffset < kPadDataSize);
    return 0;
}
int PadIsRemoteController(int, bool* isRemote) {
    Once(11, "scePadIsRemoteController -> false");
    if (isRemote == nullptr) return kPadInvalidArg;
    *isRemote = false;
    return 0;
}

// ---- libSceMouse ---------------------------------------------------------------------------------
constexpr int kMouseInvalidArg = static_cast<int>(0x80DF0001u);
constexpr int kMouseInvalidHandle = static_cast<int>(0x80DF0003u);
int MouseInit() { Once(12, "sceMouseInit"); return 0; }
int MouseOpen(int, std::int32_t type, std::int32_t index, const void*) {
    Once(13, "sceMouseOpen (handle 1, never connected)");
    return (type != 0 || index < 0 || index >= 2) ? kMouseInvalidArg : 1;
}
int MouseClose(std::int32_t handle) { Once(14, "sceMouseClose"); return handle <= 0 ? kMouseInvalidHandle : 0; }
int MouseRead(std::int32_t handle, void* data, std::int32_t num) {
    Once(15, "sceMouseRead (no data)");
    if (handle <= 0) return kMouseInvalidHandle;
    if (data == nullptr || num <= 0 || num > 64) return kMouseInvalidArg;
    std::memset(data, 0, 40 * static_cast<std::size_t>(num));  // SceMouseData, connected = false
    return 0;
}

// ---- libSceRemoteplay ----------------------------------------------------------------------------
int RemoteplayInitialize(void*, std::size_t) { Once(16, "sceRemoteplayInitialize"); return 0; }
int RemoteplayGetConnectionStatus(int, int* status) {
    Once(17, "sceRemoteplayGetConnectionStatus -> disconnected");
    if (status == nullptr) return -1;
    *status = 0;
    return 0;
}

// ---- libSceAudioOut ------------------------------------------------------------------------------
int AudioOutGetPortState(int handle, void* state) {
    Once(18, "sceAudioOutGetPortState (primary, stereo, volume 127)");
    if (state == nullptr || handle <= 0) return static_cast<int>(0x80260004u);  // INVALID_PORT / pointer
    auto* s = static_cast<std::uint8_t*>(state);  // {u16 output; u8 channel; u8 r; i16 volume; u16 reroute; u64 flag; u64 r[2]}
    std::memset(s, 0, 32);
    const std::uint16_t output = 1;
    const std::int16_t volume = 127;
    std::memcpy(s, &output, 2);
    s[2] = 2;
    std::memcpy(s + 4, &volume, 2);
    return 0;
}
int AudioOutSetMixLevelPadSpk(int, std::int32_t) { Once(19, "sceAudioOutSetMixLevelPadSpk (no-op)"); return 0; }

// ---- libSceAvPlayer ------------------------------------------------------------------------------
int AvPlayerSetLogCallback(void*, void*) { Once(20, "sceAvPlayerSetLogCallback (ignored)"); return 0; }
int AvPlayerSetAvailableBandwidth(void*, std::uint32_t, std::uint32_t) { Once(21, "sceAvPlayerSetAvailableBandwidth (ignored)"); return 0; }

// ---- libSceAudioIn (no capture device) -----------------------------------------------------------
constexpr int kAudioInInvalidHandle = static_cast<int>(0x80260101u);
constexpr int kAudioInPortFull = static_cast<int>(0x80260107u);
int AudioInOpen(int, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    Once(22, "sceAudioInOpen -> PORT_FULL (no capture device)");
    return kAudioInPortFull;
}
int AudioInAsyncOpen(int, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    Once(23, "sceAudioInAsyncOpen -> PORT_FULL (no capture device)");
    return kAudioInPortFull;
}
int AudioInClose(int) { Once(24, "sceAudioInClose"); return kAudioInInvalidHandle; }
int AudioInInput(int, void*) { Once(25, "sceAudioInInput"); return kAudioInInvalidHandle; }
int AudioInGetSilentState(int) { Once(26, "sceAudioInGetSilentState"); return kAudioInInvalidHandle; }

// ---- common dialogs: available API, the user always cancels --------------------------------------
// SCE_COMMON_DIALOG_STATUS_NONE 0 / INITIALIZED 1 / RUNNING 2 / FINISHED 3; result 1 = USER_CANCELED.
struct DialogState {
    std::atomic<int> status{0};
};
DialogState g_signin, g_vrsetup, g_web;
int DialogInit(DialogState& d) { d.status = 1; return 0; }
int DialogTerm(DialogState& d) { d.status = 0; return 0; }
int DialogOpen(DialogState& d) { d.status = 3; return 0; }
int DialogResult(void* result) {
    if (result == nullptr) return static_cast<int>(0x80B80004u);  // PARAM_INVALID
    const std::int32_t canceled = 1;
    std::memcpy(result, &canceled, 4);
    return 0;
}
int SigninInitialize() { Once(27, "sceSigninDialogInitialize"); return DialogInit(g_signin); }
int SigninTerminate() { return DialogTerm(g_signin); }
int SigninOpen(const void*) { Once(28, "sceSigninDialogOpen -> canceled"); return DialogOpen(g_signin); }
int SigninUpdateStatus() { return g_signin.status; }
int SigninGetResult(void* r) { return DialogResult(r); }
int VrSetupInitialize() { Once(29, "sceVrSetupDialogInitialize"); return DialogInit(g_vrsetup); }
int VrSetupTerminate() { return DialogTerm(g_vrsetup); }
int VrSetupOpen(const void*) { Once(30, "sceVrSetupDialogOpen -> canceled"); return DialogOpen(g_vrsetup); }
int VrSetupClose() { g_vrsetup.status = 3; return 0; }
int VrSetupUpdateStatus() { return g_vrsetup.status; }
int VrSetupGetResult(void* r) { return DialogResult(r); }
int WebInitialize() { Once(31, "sceWebBrowserDialogInitialize"); return DialogInit(g_web); }
int WebTerminate() { return DialogTerm(g_web); }
int WebOpen(const void*) { Once(32, "sceWebBrowserDialogOpen -> canceled"); return DialogOpen(g_web); }
int WebOpenPredetermined(const void*) { Once(33, "sceWebBrowserDialogOpenForPredeterminedContent -> canceled"); return DialogOpen(g_web); }
int WebClose() { g_web.status = 3; return 0; }
int WebUpdateStatus() { return g_web.status; }
int WebGetResult(void* r) { return DialogResult(r); }
int WebSetCookie(const void*) { return 0; }
int WebResetCookie(const void*) { return 0; }

// ---- tier B / C (second batch, after the first boots) -------------------------------------------
constexpr int kNotSupported = static_cast<int>(0x8002002Du);
#define SOS_STUB(fn, label, value)                                                                           \
    int fn() {                                                                                               \
        static std::atomic_flag once = ATOMIC_FLAG_INIT;                                                     \
        if (!once.test_and_set()) std::fprintf(stderr, "[sos-stub] %s -> %#x (first call)\n", label, (unsigned)(value)); \
        return (value);                                                                                      \
    }
#include "sos_stubs_tierb.inc"

// libScePosix fstat (IL2CPP System.IO): the runtime's POSIX fstat (FreeBSD/PS5 struct stat, guest fd table, errno)
std::int64_t PosixFstat(int d, void* sb) {
    Once(34, "fstat (libScePosix) -> runtime POSIX fstat");
    return fstat_nid_disambig1_nid_postfix(d, sb);
}

// libSceLibcInternalExt: __cxa_thread_atexit backend (libc BKSCW2bCACA forwards to it). thread_local destructors are
// recorded and not run (a leak at thread exit, never a crash); the other three are libc exit-path hooks.
struct ThreadAtexit { std::uint64_t dtor, obj; };
std::mutex g_atexitMutex;
std::size_t g_atexitCount = 0;
int CxaThreadAtexit(std::uint64_t dtor, std::uint64_t obj, std::uint64_t dso) {
    Once(35, "__cxa_thread_atexit (libSceLibcInternalExt qBS714-Jr3g): recorded, not run at thread exit");
    (void)dtor; (void)obj; (void)dso;
    std::lock_guard lk(g_atexitMutex);
    ++g_atexitCount;
    return 0;
}
SOS_STUB(LibcExtExitHookA, "libSceLibcInternalExt OQ-dzhlnM28 (exit path)", 0)
SOS_STUB(LibcExtExitHookB, "libSceLibcInternalExt tB59hFLH3SA (__cxa_finalize path)", 0)
SOS_STUB(LibcBacktraceForGame, "sceLibcInternalBacktraceForGame (no frames)", 0)

// sceKernelGetModuleInfoForUnwind / sceSysmoduleGetModuleInfoForUnwind (libc's unwinder): the loaded module that
// contains addr, its .eh_frame_hdr and .eh_frame (from the hdr's eh_frame_ptr), image range. KytyPS5 layout (304 B).
struct ModuleInfoForUnwind {
    std::uint64_t st_size;
    char name[256];
    std::uint64_t eh_frame_hdr_addr, eh_frame_addr, eh_frame_size, seg0_addr, seg0_size;
};
static_assert(sizeof(ModuleInfoForUnwind) == 304);
int GetModuleInfoForUnwindImpl(std::uint64_t addr, int flags, ModuleInfoForUnwind* info) {
    if (flags >= 3) return static_cast<int>(0x80020016u);  // EINVAL
    if (info == nullptr) return static_cast<int>(0x8002000eu);  // EFAULT
    if (info->st_size < sizeof(ModuleInfoForUnwind)) return static_cast<int>(0x80020016u);
    const int h = ldr_module_for_address(addr);
    ldr_module_info mi{};
    if (h < 0 || ldr_module_info_get(h, &mi) != LDR_OK) return static_cast<int>(0x80020003u);  // ESRCH
    std::memset(info, 0, sizeof *info);
    info->st_size = sizeof *info;
    std::snprintf(info->name, sizeof info->name, "%s", mi.file_name ? mi.file_name : (mi.name ? mi.name : "?"));
    info->seg0_addr = mi.image_start;
    info->seg0_size = mi.image_end - mi.image_start;
    info->eh_frame_hdr_addr = mi.eh_frame_hdr;
    if (mi.eh_frame_hdr != 0) {
        const auto* hdr = reinterpret_cast<const std::uint8_t*>(mi.eh_frame_hdr);
        if (hdr[0] == 1 && hdr[1] == 0x1b) {  // version 1, eh_frame_ptr DW_EH_PE_pcrel|sdata4
            std::int32_t rel;
            std::memcpy(&rel, hdr + 4, 4);
            info->eh_frame_addr = mi.eh_frame_hdr + 4 + static_cast<std::int64_t>(rel);
        } else if (hdr[0] == 1 && hdr[1] == 0x03) {  // udata4 absolute (link address)
            std::uint32_t abs;
            std::memcpy(&abs, hdr + 4, 4);
            info->eh_frame_addr = mi.base + abs;
        }
        if (info->eh_frame_addr != 0)
            info->eh_frame_size = info->eh_frame_addr < mi.eh_frame_hdr ? mi.eh_frame_hdr - info->eh_frame_addr
                                                                        : mi.image_end - info->eh_frame_addr;
    }
    return 0;
}
int KernelGetModuleInfoForUnwind(std::uint64_t addr, int flags, void* info) {
    Once(36, "sceKernelGetModuleInfoForUnwind (loader module table)");
    return GetModuleInfoForUnwindImpl(addr, flags, static_cast<ModuleInfoForUnwind*>(info));
}
int SysmoduleGetModuleInfoForUnwind(std::uint64_t addr, int flags, void* info) {
    Once(37, "sceSysmoduleGetModuleInfoForUnwind (loader module table)");
    return GetModuleInfoForUnwindImpl(addr, flags, static_cast<ModuleInfoForUnwind*>(info));
}

// libkernel_unity sceKernelRaiseException(thread, SIGUSR1): IL2CPP's GC stop-the-world (PS5Util arch_raise_user; the
// handler, installed with sceKernelInstallExceptionHandler(30) through PS5Util arch_init_gc, records the thread's
// registers and ucontext rsp, posts the GC's semaphore, waits on the restart event flag). Delivered here with a host
// signal (SIGUSR2) to the target's host thread; the host handler runs the guest handler on that thread:
//  * the guest state comes from the thread's RecompCtx (exact while it is in host code; while it runs recompiled code
//    the live rsp/registers are host locals), so the reported rsp is made conservative: the GC scans from a point
//    64 KiB + the copy below the context rsp, and that gap holds a copy of the thread's host stack and host registers
//    (recompiled frames spill guest values there), so every value the interrupted code holds is a scanned root;
//  * the handler runs below that on the guest stack with the whole RecompCtx saved and restored around it.
// APS5_SOS_GC_SIGNALS=0 restores the old EINVAL (the GC then scans those threads unsuspended: unsafe).
constexpr int kHostRaiseSignal = SIGUSR2;
std::atomic<std::uint64_t> g_raiseCount{0}, g_raiseDelivered{0};
void HostRaiseHandler(int, siginfo_t*, void* uctx) {
    auto* c = static_cast<rt_guest_state*>(ldr_current_state());
    const std::uint64_t handler = rt::kernel::exceptions::Handler(rt::kernel::exceptions::GuestSIGUSR1);
    std::uint64_t lo = 0, hi = 0;
    if (c == nullptr || handler == 0 || !ldr_current_guest_stack(&lo, &hi) || hi <= lo) return;
    const auto* uc = static_cast<const ucontext_t*>(uctx);
    const std::uint64_t hostSp = uc->uc_mcontext->__ss.__sp;
    const std::uint64_t hostTop = reinterpret_cast<std::uint64_t>(pthread_get_stackaddr_np(pthread_self()));
    std::uint64_t g = c->r[4];
    if (g <= lo || g > hi) g = hi;
    std::uint64_t hostBytes = hostTop > hostSp ? hostTop - hostSp : 0;
    if (hostBytes > (8u << 20)) hostBytes = 0;
    constexpr std::uint64_t kGap = 64 * 1024, kRegs = 33 * 8;
    const std::uint64_t copyEnd = (g - kGap) & ~15ull;
    std::uint64_t copyBase = (copyEnd - hostBytes - kRegs) & ~15ull;
    if (copyBase < lo + 64 * 1024) {  // not enough guest stack below: registers only
        hostBytes = 0;
        copyBase = (copyEnd - kRegs) & ~15ull;
        if (copyBase < lo + 32 * 1024) return;
    }
    if (hostBytes) std::memcpy(reinterpret_cast<void*>(copyBase + kRegs), reinterpret_cast<const void*>(hostSp), hostBytes);
    auto* regs = reinterpret_cast<std::uint64_t*>(copyBase);
    for (int i = 0; i < 29; ++i) regs[i] = uc->uc_mcontext->__ss.__x[i];
    regs[29] = uc->uc_mcontext->__ss.__fp;
    regs[30] = uc->uc_mcontext->__ss.__lr;
    regs[31] = hostSp;
    regs[32] = g;
    // guest ucontext below the scanned range, then the handler's stack below it
    const std::uint64_t ucAddr = (copyBase - 256 - sizeof(rt::kernel::exceptions::GuestUcontext)) & ~63ull;
    auto* gu = reinterpret_cast<rt::kernel::exceptions::GuestUcontext*>(ucAddr);
    std::memset(gu, 0, sizeof *gu);
    rt::kernel::exceptions::ToMcontext(*c, &gu->mcontext);
    gu->mcontext.rsp = copyBase;
    gu->mcontext.len = sizeof(rt::kernel::exceptions::GuestMcontext);
    alignas(64) std::uint8_t saved[sizeof(rt_guest_state)];  // host signal stack: no TLS allocation in a handler
    std::memcpy(saved, c, sizeof(rt_guest_state));
    c->r[4] = (ucAddr - 512) & ~15ull;
    ldr::GuestFn<void(int, std::uint64_t)>{handler}(rt::kernel::exceptions::GuestSIGUSR1, ucAddr);
    std::memcpy(c, saved, sizeof(rt_guest_state));
    ++g_raiseDelivered;
}
int KernelRaiseException(std::uint64_t thread, int signum) {
    static const bool enabled = [] {
        const char* e = std::getenv("APS5_SOS_GC_SIGNALS");
        if (e != nullptr && e[0] == '0') return false;
        struct sigaction action{};
        action.sa_sigaction = HostRaiseHandler;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&action.sa_mask);
        if (sigaction(kHostRaiseSignal, &action, nullptr) != 0) return false;
        std::fprintf(stderr, "[sos-stub] sceKernelRaiseException: guest signal delivery through host SIGUSR2 enabled\n");
        return true;
    }();
    const std::uint64_t n = ++g_raiseCount;
    if (!enabled || signum != rt::kernel::exceptions::GuestSIGUSR1 || thread == 0) {
        if (n <= 8) std::fprintf(stderr, "[sos-stub] sceKernelRaiseException(thread %#llx, signal %d) -> EINVAL\n", (unsigned long long)thread, signum);
        return static_cast<int>(0x80020016u);
    }
    // PthreadPrivate (runtime prx/libkernel/Pthread/include/Pthread.hpp): int64 tid; platform::Thread hostThread
    // {uintptr_t pthread_t, bool}; std::thread::id threadId (a pthread_t on libc++)
    std::uint64_t pt = 0;
    std::memcpy(&pt, reinterpret_cast<const void*>(thread + 8), 8);
    if (pt == 0) std::memcpy(&pt, reinterpret_cast<const void*>(thread + 24), 8);
    if (pt == 0) return static_cast<int>(0x80020003u);  // ESRCH
    const int r = pthread_kill(reinterpret_cast<pthread_t>(pt), kHostRaiseSignal);
    if (n <= 4 || n % 1000 == 0)
        std::fprintf(stderr, "[sos-stub] sceKernelRaiseException #%llu (thread %#llx) -> %s (delivered so far %llu)\n", (unsigned long long)n,
                     (unsigned long long)thread, r == 0 ? "signalled" : "ESRCH", (unsigned long long)g_raiseDelivered.load());
    return r == 0 ? 0 : static_cast<int>(0x80020003u);
}

// libSceNet: send/recv over the runtime's sendto/recvfrom; ntohs; the TCP-style calls fail like an unreachable
// network (the runtime's sceNet sockets are loopback datagram sockets only).
int NetRecv(int s, void* buf, std::size_t len, int flags) { Once(38, "sceNetRecv -> sceNetRecvfrom"); return sceNetRecvfrom_nid_postfix(s, buf, len, flags, nullptr, nullptr); }
int NetSend(int s, const void* buf, std::size_t len, int flags) { Once(39, "sceNetSend -> sceNetSendto"); return sceNetSendto_nid_postfix(s, buf, len, flags, nullptr, 0); }
std::uint16_t NetNtohs(std::uint16_t v) { return static_cast<std::uint16_t>((v >> 8) | (v << 8)); }
int NetFail(int err, int bit, const char* what) {
    Once(bit, what);
    if (int* e = sceNetErrnoLoc_nid_postfix()) *e = err;
    return static_cast<int>(0x80410100u) | err;
}
int NetConnect(int, const void*, std::uint32_t) { return NetFail(61, 40, "sceNetConnect -> ECONNREFUSED"); }
int NetAccept(int, void*, std::uint32_t*) { return NetFail(35, 41, "sceNetAccept -> EWOULDBLOCK"); }
int NetListen(int, int) { return NetFail(45, 42, "sceNetListen -> EOPNOTSUPP"); }
int NetShutdown(int, int) { return NetFail(57, 43, "sceNetShutdown -> ENOTCONN"); }
int NetGetsockopt(int, int, int, void*, std::uint32_t*) { return NetFail(42, 44, "sceNetGetsockopt -> ENOPROTOOPT"); }
int NetSocketAbort(int, int) { Once(45, "sceNetSocketAbort (no-op)"); return 0; }

// libSceRtc RFC 3339 (libSceNpCppWebApi): SceRtcTick = microseconds since 0001-01-01 UTC.
constexpr std::uint64_t kUnixEpochTick = 62135596800ull * 1000000ull;
int RtcFormatRFC3339(char* out, const std::uint64_t* tick, int tzMinutes) {
    Once(46, "sceRtcFormatRFC3339");
    if (out == nullptr || tick == nullptr) return static_cast<int>(0x80b50002u);
    const std::int64_t us = static_cast<std::int64_t>(*tick - kUnixEpochTick) + static_cast<std::int64_t>(tzMinutes) * 60000000ll;
    const std::time_t secs = static_cast<std::time_t>(us / 1000000);
    std::tm tm{};
    gmtime_r(&secs, &tm);
    char tz[8];
    if (tzMinutes == 0) std::snprintf(tz, sizeof tz, "Z");
    else std::snprintf(tz, sizeof tz, "%c%02d:%02d", tzMinutes < 0 ? '-' : '+', std::abs(tzMinutes) / 60, std::abs(tzMinutes) % 60);
    std::snprintf(out, 32, "%04d-%02d-%02dT%02d:%02d:%02d.%02d%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  tm.tm_sec, static_cast<int>((us % 1000000) / 10000), tz);
    return 0;
}
int RtcParseRFC3339(std::uint64_t* tick, const char* in) {
    Once(47, "sceRtcParseRFC3339");
    if (tick == nullptr || in == nullptr) return static_cast<int>(0x80b50002u);
    int Y, M, D, h, m, sec;
    char rest[32] = {};
    if (std::sscanf(in, "%4d-%2d-%2dT%2d:%2d:%2d%31s", &Y, &M, &D, &h, &m, &sec, rest) < 6) return static_cast<int>(0x80b50003u);
    std::tm tm{};
    tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D; tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = sec;
    std::int64_t secs = static_cast<std::int64_t>(timegm(&tm)), frac = 0;
    const char* p = rest;
    if (*p == '.') { std::int64_t scale = 100000; for (++p; *p >= '0' && *p <= '9'; ++p) { frac += (*p - '0') * scale; scale /= 10; } }
    if (*p == '+' || *p == '-') { int th = 0, tmn = 0; std::sscanf(p + 1, "%2d:%2d", &th, &tmn); secs -= (*p == '-' ? -1 : 1) * (th * 3600 + tmn * 60); }
    *tick = kUnixEpochTick + static_cast<std::uint64_t>(secs) * 1000000ull + static_cast<std::uint64_t>(frac);
    return 0;
}

// libScePlayerInvitationDialog (PSN.prx): same common-dialog model, the user cancels.
DialogState g_invite;
int InviteInitialize() { Once(48, "scePlayerInvitationDialogInitialize"); return DialogInit(g_invite); }
int InviteTerminate() { return DialogTerm(g_invite); }
int InviteOpen(const void*) { Once(49, "scePlayerInvitationDialogOpen -> canceled"); return DialogOpen(g_invite); }
int InviteUpdateStatus() { return g_invite.status; }
int InviteGetResult(void* r) { return DialogResult(r); }

// ---- VideoOut trace (which display size Unity asks for; APS5_SOS_VIDEOOUT_TRACE=0 turns it off) ---------------
// Pass-through wrappers around the runtime's VideoOut entry points that log their arguments and results (each
// call kind up to 24 times). They change nothing.
bool VoTrace() {
    static const bool on = [] { const char* e = std::getenv("APS5_SOS_VIDEOOUT_TRACE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool VoBudget(int kind) {
    static std::array<std::atomic<int>, 8> n{};
    return VoTrace() && n[static_cast<std::size_t>(kind)].fetch_add(1) < 24;
}
int VoOpen(int user, int bus, int index, const void* param) {
    const int h = sceVideoOutOpen(user, bus, index, param);
    if (VoBudget(0)) std::fprintf(stderr, "[sos-vo] sceVideoOutOpen(user %d, bus %d, index %d) -> %d\n", user, bus, index, h);
    return h;
}
void VoSetBufferAttribute2(VideoOutBufferAttribute2* a, std::uint64_t fmt, std::uint32_t tiling, std::uint32_t w, std::uint32_t h, std::uint64_t option,
                           std::uint32_t dcc, std::uint64_t clear) {
    sceVideoOutSetBufferAttribute2(a, fmt, tiling, w, h, option, dcc, clear);
    if (VoBudget(1)) std::fprintf(stderr, "[sos-vo] sceVideoOutSetBufferAttribute2(%ux%u fmt 0x%llx tiling %u option 0x%llx dcc 0x%x)\n", w, h,
                                  static_cast<unsigned long long>(fmt), tiling, static_cast<unsigned long long>(option), dcc);
}
int VoRegisterBuffers2(int handle, int set, int start, const VideoOutBuffers* buffers, int num, const VideoOutBufferAttribute2* a, int category, void* option) {
    const int rc = sceVideoOutRegisterBuffers2(handle, set, start, buffers, num, a, category, option);
    if (VoBudget(2)) std::fprintf(stderr, "[sos-vo] sceVideoOutRegisterBuffers2(handle %d set %d start %d num %d %ux%u fmt 0x%llx category %d) -> %d\n", handle,
                                  set, start, num, a ? a->width : 0u, a ? a->height : 0u, static_cast<unsigned long long>(a ? a->pixel_format : 0), category, rc);
    return rc;
}
int VoSubmitChangeBufferAttribute2(int handle, int set, const VideoOutBufferAttribute2* a, void* option) {
    const int rc = sceVideoOutSubmitChangeBufferAttribute2(handle, set, a, option);
    if (VoBudget(3)) std::fprintf(stderr, "[sos-vo] sceVideoOutSubmitChangeBufferAttribute2(handle %d set %d %ux%u fmt 0x%llx) -> %d\n", handle, set,
                                  a ? a->width : 0u, a ? a->height : 0u, static_cast<unsigned long long>(a ? a->pixel_format : 0), rc);
    return rc;
}
int VoGetOutputStatus(int handle, VideoOutOutputStatus* st) {
    const int rc = sceVideoOutGetOutputStatus(handle, st);
    if (VoBudget(4)) std::fprintf(stderr, "[sos-vo] sceVideoOutGetOutputStatus(handle %d) -> %d resolution %u dynamicRange %u refresh %llu\n", handle, rc,
                                  st ? st->resolution : 0u, st ? st->dynamicRange : 0u, static_cast<unsigned long long>(st ? st->refreshRate : 0));
    return rc;
}
int VoIsOutputSupported(int handle, std::uint64_t mode, const VideoOutOutputOptions* o, void* rp, std::uint64_t r) {
    const int rc = sceVideoOutIsOutputSupported(handle, mode, o, rp, r);
    if (VoBudget(5)) std::fprintf(stderr, "[sos-vo] sceVideoOutIsOutputSupported(handle %d mode 0x%llx) -> %d\n", handle, static_cast<unsigned long long>(mode), rc);
    return rc;
}
int VoConfigureOutput(int handle, std::uint64_t mode, const VideoOutOutputOptions* o, void* rp, std::uint64_t r) {
    const int rc = sceVideoOutConfigureOutput(handle, mode, o, rp, r);
    if (VoBudget(6)) std::fprintf(stderr, "[sos-vo] sceVideoOutConfigureOutput(handle %d mode 0x%llx) -> %d\n", handle, static_cast<unsigned long long>(mode), rc);
    return rc;
}

const ldr_host_export kVoTrace[] = {
    LDR_EXPORT_FUNC_ROW("Up36PTk687E", "libSceVideoOut", VoOpen),
    LDR_EXPORT_FUNC_ROW("PjS5uASwcV8", "libSceVideoOut", VoSetBufferAttribute2),
    LDR_EXPORT_FUNC_ROW("rKBUtgRrtbk", "libSceVideoOut", VoRegisterBuffers2),
    LDR_EXPORT_FUNC_ROW("HuViW4HnrOw", "libSceVideoOut", VoSubmitChangeBufferAttribute2),
    LDR_EXPORT_FUNC_ROW("utPrVdxio-8", "libSceVideoOut", VoGetOutputStatus),
    LDR_EXPORT_FUNC_ROW("Nv8c-Kb+DUM", "libSceVideoOut", VoIsOutputSupported),
    LDR_EXPORT_FUNC_ROW("w0hLuNarQxY", "libSceVideoOut", VoConfigureOutput),
};

const ldr_host_export kStubs[] = {
    LDR_EXPORT_FUNC_ROW("BfBDZGbti7A", "libSceAgc", AgcGetIsTrinityMode),
    LDR_EXPORT_FUNC_ROW("dbOlWdppb4o", "libSceAgc", AgcUnknownCreateInterpolantMapping),
    LDR_EXPORT_FUNC_ROW("-KRzWekV120", "libSceAgc", AgcUnknownKRzWekV120),
    LDR_EXPORT_FUNC_ROW("XlNp7jzGiPo", "libSceAgcDriver", AgcDriverSetTFRing),
    LDR_EXPORT_FUNC_ROW("MM4IZSEYytQ", "libSceAgcDriver", AgcDriverSetHsOffchipParam),
    LDR_EXPORT_FUNC_ROW("q1cHNfGycLI", "libScePad", PadRead),
    LDR_EXPORT_FUNC_ROW("clVvL4ZDntw", "libScePad", PadSetMotionSensorState),
    LDR_EXPORT_FUNC_ROW("vDLMoJLde8I", "libScePad", PadSetTiltCorrectionState),
    LDR_EXPORT_FUNC_ROW("r44mAxdSG+U", "libScePad", PadSetAngularVelocityDeadbandState),
    LDR_EXPORT_FUNC_ROW("AcslpN1jHR8", "libScePad", PadDeviceClassGetExtendedInformation),
    LDR_EXPORT_FUNC_ROW("IHPqcbc0zCA", "libScePad", PadDeviceClassParseData),
    LDR_EXPORT_FUNC_ROW("fCWdlnmB1Ks", "libScePad", PadIsRemoteController),
    LDR_EXPORT_FUNC_ROW("Qs0wWulgl7U", "libSceMouse", MouseInit),
    LDR_EXPORT_FUNC_ROW("RaqxZIf6DvE", "libSceMouse", MouseOpen),
    LDR_EXPORT_FUNC_ROW("cAnT0Rw-IwU", "libSceMouse", MouseClose),
    LDR_EXPORT_FUNC_ROW("x8qnXqh-tiM", "libSceMouse", MouseRead),
    LDR_EXPORT_FUNC_ROW("k1SwgkMSOM8", "libSceRemoteplay", RemoteplayInitialize),
    LDR_EXPORT_FUNC_ROW("g3PNjYKWqnQ", "libSceRemoteplay", RemoteplayGetConnectionStatus),
    LDR_EXPORT_FUNC_ROW("GrQ9s4IrNaQ", "libSceAudioOut", AudioOutGetPortState),
    LDR_EXPORT_FUNC_ROW("wVwPU50pS1c", "libSceAudioOut", AudioOutSetMixLevelPadSpk),
    LDR_EXPORT_FUNC_ROW("eBTreZ84JFY", "libSceAvPlayer", AvPlayerSetLogCallback),
    LDR_EXPORT_FUNC_ROW("N6Oy-EjduiY", "libSceAvPlayer", AvPlayerSetAvailableBandwidth),
    LDR_EXPORT_FUNC_ROW("5NE8Sjc7VC8", "libSceAudioIn", AudioInOpen),
    LDR_EXPORT_FUNC_ROW("3YQ1qY5ePUk", "libSceAudioIn", AudioInAsyncOpen),
    LDR_EXPORT_FUNC_ROW("Jh6WbHhnI68", "libSceAudioIn", AudioInClose),
    LDR_EXPORT_FUNC_ROW("LozEOU8+anM", "libSceAudioIn", AudioInInput),
    LDR_EXPORT_FUNC_ROW("BohEAQ7DlUE", "libSceAudioIn", AudioInGetSilentState),
    LDR_EXPORT_FUNC_ROW("mlYGfmqE3fQ", "libSceSigninDialog", SigninInitialize),
    LDR_EXPORT_FUNC_ROW("LXlmS6PvJdU", "libSceSigninDialog", SigninTerminate),
    LDR_EXPORT_FUNC_ROW("JlpJVoRWv7U", "libSceSigninDialog", SigninOpen),
    LDR_EXPORT_FUNC_ROW("Bw31liTFT3A", "libSceSigninDialog", SigninUpdateStatus),
    LDR_EXPORT_FUNC_ROW("nqG7rqnYw1U", "libSceSigninDialog", SigninGetResult),
    LDR_EXPORT_FUNC_ROW("sTFqbfXJGG4", "libSceVrSetupDialog", VrSetupInitialize),
    LDR_EXPORT_FUNC_ROW("zdgiIPRqET4", "libSceVrSetupDialog", VrSetupTerminate),
    LDR_EXPORT_FUNC_ROW("loE6cNuCUtk", "libSceVrSetupDialog", VrSetupOpen),
    LDR_EXPORT_FUNC_ROW("ZeYpKhsLfG0", "libSceVrSetupDialog", VrSetupClose),
    LDR_EXPORT_FUNC_ROW("KHfpjj9Pucg", "libSceVrSetupDialog", VrSetupUpdateStatus),
    LDR_EXPORT_FUNC_ROW("-umGRHNUiZU", "libSceVrSetupDialog", VrSetupGetResult),
    LDR_EXPORT_FUNC_ROW("jqb7HntFQFc", "libSceWebBrowserDialog", WebInitialize),
    LDR_EXPORT_FUNC_ROW("ocHtyBwHfys", "libSceWebBrowserDialog", WebTerminate),
    LDR_EXPORT_FUNC_ROW("FraP7debcdg", "libSceWebBrowserDialog", WebOpen),
    LDR_EXPORT_FUNC_ROW("O7dIZQrwVFY", "libSceWebBrowserDialog", WebOpenPredetermined),
    LDR_EXPORT_FUNC_ROW("PSK+Eik919Q", "libSceWebBrowserDialog", WebClose),
    LDR_EXPORT_FUNC_ROW("h1dR-t5ISgg", "libSceWebBrowserDialog", WebUpdateStatus),
    LDR_EXPORT_FUNC_ROW("vCaW0fgVQmc", "libSceWebBrowserDialog", WebGetResult),
    LDR_EXPORT_FUNC_ROW("TZnDVkP91Rg", "libSceWebBrowserDialog", WebSetCookie),
    LDR_EXPORT_FUNC_ROW("Cya+jvTtPqg", "libSceWebBrowserDialog", WebResetCookie),
    // second batch
    LDR_EXPORT_FUNC_ROW("mqQMh1zPPT8", "libScePosix", PosixFstat),
    LDR_EXPORT_FUNC_ROW("qBS714-Jr3g", "libSceLibcInternalExt", CxaThreadAtexit),
    LDR_EXPORT_FUNC_ROW("OQ-dzhlnM28", "libSceLibcInternalExt", LibcExtExitHookA),
    LDR_EXPORT_FUNC_ROW("tB59hFLH3SA", "libSceLibcInternalExt", LibcExtExitHookB),
    LDR_EXPORT_FUNC_ROW("EHsF2i9FXPM", "libSceLibcInternalExt", LibcBacktraceForGame),
    LDR_EXPORT_FUNC_ROW("RpQJJVKTiFM", "libkernel", KernelGetModuleInfoForUnwind),
    LDR_EXPORT_FUNC_ROW("4fU5yvOkVG4", "libSceSysmodule", SysmoduleGetModuleInfoForUnwind),
    LDR_EXPORT_FUNC_ROW("il03nluKfMk", "libkernel_unity", KernelRaiseException),
    LDR_EXPORT_FUNC_ROW("9wO9XrMsNhc", "libSceNet", NetRecv),
    LDR_EXPORT_FUNC_ROW("beRjXBn-z+o", "libSceNet", NetSend),
    LDR_EXPORT_FUNC_ROW("Rbvt+5Y2iEw", "libSceNet", NetNtohs),
    LDR_EXPORT_FUNC_ROW("OXXX4mUk3uk", "libSceNet", NetConnect),
    LDR_EXPORT_FUNC_ROW("PIWqhn9oSxc", "libSceNet", NetAccept),
    LDR_EXPORT_FUNC_ROW("kOj1HiAGE54", "libSceNet", NetListen),
    LDR_EXPORT_FUNC_ROW("TSM6whtekok", "libSceNet", NetShutdown),
    LDR_EXPORT_FUNC_ROW("xphrZusl78E", "libSceNet", NetGetsockopt),
    LDR_EXPORT_FUNC_ROW("zJGf8xjFnQE", "libSceNet", NetSocketAbort),
    LDR_EXPORT_FUNC_ROW("WJ3rqFwymew", "libSceRtc", RtcFormatRFC3339),
    LDR_EXPORT_FUNC_ROW("99bMGglFW3I", "libSceRtc", RtcParseRFC3339),
    LDR_EXPORT_FUNC_ROW("JDwx3Bl4bB4", "libScePlayerInvitationDialog", InviteInitialize),
    LDR_EXPORT_FUNC_ROW("gDm5a6GSE94", "libScePlayerInvitationDialog", InviteTerminate),
    LDR_EXPORT_FUNC_ROW("rKPTlHwGa4k", "libScePlayerInvitationDialog", InviteOpen),
    LDR_EXPORT_FUNC_ROW("kFhuwHrIUqs", "libScePlayerInvitationDialog", InviteUpdateStatus),
    LDR_EXPORT_FUNC_ROW("AhqlQ8cngrk", "libScePlayerInvitationDialog", InviteGetResult),
    SOS_TIERB_ROWS
};

// ---- __cxa_throw logger (diagnostic): guest C++ throws are not resumable yet (build/notes/sos-phase1.md section 13).
// Wraps libc.prx's __cxa_throw (export vkuuLfhnSZI) through the loader's address-table override (cross-module calls
// from IL2CPP/eboot go through import slots, so they see it) and prints what is thrown: the C++ type and, for an
// IL2CPP Il2CppExceptionWrapper, the managed exception's namespace.class and message.
ldr_guest_fn g_cxaThrowOrig = nullptr;
std::atomic<unsigned> g_throws{0};
bool Plausible(std::uint64_t p) { return p > 0x10000 && p < 0x800000000000ull && (p & 7) == 0; }
std::string Il2cppString(std::uint64_t str) {
    std::string out;
    if (!Plausible(str)) return out;
    std::int32_t len;
    std::memcpy(&len, reinterpret_cast<const void*>(str + 0x10), 4);
    if (len < 0 || len > 4096) return out;
    const auto* ch = reinterpret_cast<const std::uint16_t*>(str + 0x14);
    for (std::int32_t i = 0; i < len && i < 300; ++i) out += ch[i] < 0x80 ? static_cast<char>(ch[i]) : '?';
    return out;
}
void CxaThrowLogger(void* ctx) {
    auto* c = static_cast<rt_guest_state*>(ctx);
    const unsigned n = ++g_throws;
    if (n <= 64 || n % 100 == 0) {
        const std::uint64_t thrown = c->r[7], tinfo = c->r[6];
        const char* tname = "?";
        if (Plausible(tinfo)) {
            std::uint64_t np;
            std::memcpy(&np, reinterpret_cast<const void*>(tinfo + 8), 8);
            if (np > 0x10000 && np < 0x800000000000ull) tname = reinterpret_cast<const char*>(np);
        }
        std::string managed;
        if (Plausible(thrown) && std::strstr(tname, "Il2CppExceptionWrapper") != nullptr) {
            std::uint64_t ex, klass, name = 0, ns = 0;
            std::memcpy(&ex, reinterpret_cast<const void*>(thrown), 8);
            if (Plausible(ex)) {
                std::memcpy(&klass, reinterpret_cast<const void*>(ex), 8);
                if (Plausible(klass)) {
                    std::memcpy(&name, reinterpret_cast<const void*>(klass + 0x10), 8);
                    std::memcpy(&ns, reinterpret_cast<const void*>(klass + 0x18), 8);
                }
                std::uint64_t msg;
                std::memcpy(&msg, reinterpret_cast<const void*>(ex + 0x18), 8);
                managed = std::string(ns > 0x10000 ? reinterpret_cast<const char*>(ns) : "?") + "." +
                          (name > 0x10000 ? reinterpret_cast<const char*>(name) : "?") + ": " + Il2cppString(msg);
            }
        }
        std::fprintf(stderr, "[sos-throw] #%u __cxa_throw type %s%s%s (guest return 0x%llx)\n", n, tname, managed.empty() ? "" : " managed ",
                     managed.c_str(), static_cast<unsigned long long>(*reinterpret_cast<const std::uint64_t*>(c->r[4])));
    }
    g_cxaThrowOrig(ctx);
}

// ---- FMOD call logger (diagnostic): which Studio/core calls the game makes and what they return ----------------
// Installed on libfmod/libfmodstudio exports (by name) through the loader's address-table override when the plugin
// is loaded (ldr_set_dynlib_observer). Managed code reaches them through DllImport function pointers (indirect calls),
// libfmodstudio reaches libfmod through import slots: both resolve through the table and see the wrappers.
struct FmodHook {
    const char* module;
    const char* name;
    int strArg;  // index of a C-string argument to print (-1 none)
    ldr_guest_fn orig;
    std::atomic<unsigned> calls;
};
FmodHook g_fmod[] = {
    {"libfmodstudio.prx", "FMOD_Studio_System_Create", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_Initialize", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_LoadBankFile", 1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_LoadBankMemory", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_LoadBankCustom", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_GetBus", 1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_GetEvent", 1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_GetBankList", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_GetBankCount", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_SetAdvancedSettings", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_Bank_GetLoadingState", -1, nullptr, {0}},
    {"libfmodstudio.prx", "FMOD_Studio_System_GetCoreSystem", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_Create", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_SetOutput", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_Init", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_SetSoftwareFormat", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_SetDSPBufferSize", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_SetFileSystem", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_GetNumDrivers", -1, nullptr, {0}},
    {"libfmod.prx", "FMOD_Debug_Initialize", 3, nullptr, {0}},
    {"libfmod.prx", "FMOD_System_CreateSound", 1, nullptr, {0}},
};
constexpr int kFmodHooks = sizeof g_fmod / sizeof g_fmod[0];
std::string GuestCString(std::uint64_t p) {
    if (p <= 0x10000 || p >= 0x800000000000ull) return "?";
    std::string out;
    for (int i = 0; i < 240; ++i) {
        const char ch = reinterpret_cast<const char*>(p)[i];
        if (!ch) break;
        out += (ch >= 0x20 && ch < 0x7f) ? ch : '?';
    }
    return out;
}
template <int I>
void FmodHookFn(void* ctx) {
    auto* c = static_cast<rt_guest_state*>(ctx);
    FmodHook& h = g_fmod[I];
    const std::uint64_t a[5] = {c->r[7], c->r[6], c->r[2], c->r[1], c->r[8]};
    const unsigned n = ++h.calls;
    const bool show = n <= 40 || n % 500 == 0;
    std::string str = h.strArg >= 0 ? " \"" + GuestCString(a[h.strArg]) + "\"" : "";
    h.orig(ctx);
    if (show)
        std::fprintf(stderr, "[sos-fmod] #%u %s(%#llx, %#llx, %#llx, %#llx, %#llx)%s -> %d\n", n, h.name, (unsigned long long)a[0],
                     (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4], str.c_str(),
                     static_cast<int>(c->r[0]));
}
template <int... I>
constexpr std::array<ldr_guest_fn, sizeof...(I)> MakeFmodFns(std::integer_sequence<int, I...>) { return {&FmodHookFn<I>...}; }
const auto kFmodFns = MakeFmodFns(std::make_integer_sequence<int, kFmodHooks>{});

void OnDynlib(int handle, const char* path) {
    const char* base = path ? std::strrchr(path, '/') : nullptr;
    base = base ? base + 1 : path;
    if (base == nullptr) return;
    for (int i = 0; i < kFmodHooks; ++i) {
        FmodHook& h = g_fmod[i];
        if (h.orig != nullptr || strcasecmp(base, h.module) != 0) continue;
        std::uint64_t va = 0;
        if (ldr_module_symbol(handle, h.name, &va) != LDR_OK || va == 0) {
            std::fprintf(stderr, "[sos-fmod] %s: no export %s\n", h.module, h.name);
            continue;
        }
        if (ldr_override_install(va, kFmodFns[i], &h.orig) != LDR_OK) {
            std::fprintf(stderr, "[sos-fmod] %s: override at %#llx failed: %s\n", h.name, (unsigned long long)va, ldr_last_error());
            h.orig = nullptr;
        }
    }
}

// ---- Output resolution (APS5_SOS_OUTPUT_RES=1080|2160, default 1080) ----------------------------------------
// The game asks Unity for a 3840x2160 display (Screen.SetResolution -> the PS5 GfxDevice's virtual
// SetDisplayResolution, eboot 0x154d790, vtable 0x1e06450 slot 2: rdi this, esi width, edx height). Our VideoOut
// already reports SCE_VIDEO_OUT_OUTPUT_RESOLUTION_HD (1), but with boot.config platform-ps5-initialization-flags=0
// Unity's HD cap (flag bit 2) is off, so it accepts 3840 (it caps at 3840, or 7680 if mode 0xd000000a were
// supported) and every camera target follows the display size. The clamp keeps the display at the requested
// output; widths below 1920 are refused by Unity itself ("min 1920"), so 720 is treated as 1080.
ldr_guest_fn g_setDisplayResOrig = nullptr;
std::uint32_t g_outW = 1920, g_outH = 1080;
std::atomic<unsigned> g_setDisplayResCalls{0};
void SetDisplayResolutionClamp(void* ctx) {
    auto* c = static_cast<rt_guest_state*>(ctx);
    const auto w = static_cast<std::uint32_t>(c->r[6]), h = static_cast<std::uint32_t>(c->r[2]);
    const unsigned n = ++g_setDisplayResCalls;
    const bool clamp = w > g_outW || h > g_outH;
    if (n <= 16) {
        std::uint64_t ret = 0;
        if (c->r[4] > 0x10000) std::memcpy(&ret, reinterpret_cast<const void*>(c->r[4]), sizeof ret);
        std::fprintf(stderr, "[sos-res] display resolution request %ux%u (mode %d, guest return 0x%llx)%s%ux%u\n", w, h, static_cast<int>(c->r[1]),
                     static_cast<unsigned long long>(ret), clamp ? " -> clamped to " : " kept ", clamp ? g_outW : w, clamp ? g_outH : h);
    }
    if (clamp) {
        c->r[6] = g_outW;  // esi / edx: 32-bit writes zero-extend
        c->r[2] = g_outH;
    }
    g_setDisplayResOrig(ctx);
}
void InstallOutputResolution(int executable) {
    unsigned want = 1080;
    if (const char* e = std::getenv("APS5_SOS_OUTPUT_RES"); e != nullptr && *e != '\0') want = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
    if (want == 2160) {
        std::fprintf(stderr, "[sos-res] APS5_SOS_OUTPUT_RES=2160: the game's display resolution is not clamped\n");
        return;
    }
    if (want != 1080) std::fprintf(stderr, "[sos-res] APS5_SOS_OUTPUT_RES=%u: Unity refuses display widths below 1920, using 1080\n", want);
    g_outW = 1920;
    g_outH = 1080;
    ldr_module_info mi{};
    if (ldr_module_info_get(executable, &mi) != LDR_OK) return;
    const std::uint64_t va = mi.base + 0x154d790;
    // `call IsOutputSupported; cmp eax,1; mov ebx,0x1e00; mov ecx,0xf00` at +0x91 identifies this build (01.008.001).
    static constexpr std::uint8_t kSig[] = {0x83, 0xf8, 0x01, 0xbb, 0x00, 0x1e, 0x00, 0x00, 0xb9, 0x00, 0x0f, 0x00, 0x00};
    if (mi.base + 0x154d821 + sizeof kSig > mi.base + 0x1a2a3cc ||
        std::memcmp(reinterpret_cast<const void*>(mi.base + 0x154d821), kSig, sizeof kSig) != 0) {
        std::fprintf(stderr, "[sos-res] eboot code at 0x154d790 does not match 01.008.001: display resolution not clamped\n");
        return;
    }
    const int rc = ldr_override_install(va, &SetDisplayResolutionClamp, &g_setDisplayResOrig);
    std::fprintf(stderr, "[sos-res] display resolution clamp %ux%u at 0x%llx: %s\n", g_outW, g_outH, static_cast<unsigned long long>(va),
                 rc == LDR_OK ? "installed" : ldr_last_error());
}

// ---- Render scale (APS5_SOS_RENDER_SCALE, default 0.5) ------------------------------------------------------
// Unity's Screen.SetResolution (icall Screen::SetResolution_Injected 0x4a5d70) tail-jumps to the ScreenManager's
// RequestResolution (vtable 0x1e064c8 slot 2 = eboot 0xa037c0: stores width +8, height +0xc, mode +0x10, refresh
// +0x14; UpdateResolution applies it at the end of the frame). The screen size sizes Unity's scene targets (the HDR
// camera target, depth, post chain); the 1920x1080 VideoOut buffers stay as they are and Unity's final blit scales
// into them. The wrapper scales every request by the factor (1 = off).
ldr_guest_fn g_requestResOrig = nullptr;
double g_renderScale = 0.5;
std::atomic<unsigned> g_requestResCalls{0};
void RequestResolutionScaled(void* ctx) {
    auto* c = static_cast<rt_guest_state*>(ctx);
    const auto w = static_cast<std::uint32_t>(c->r[6]), h = static_cast<std::uint32_t>(c->r[2]);
    std::uint32_t nw = w, nh = h;
    if (g_renderScale != 1.0 && w >= 64 && h >= 64) {
        nw = static_cast<std::uint32_t>(w * g_renderScale + 0.5) & ~1u;
        nh = static_cast<std::uint32_t>(h * g_renderScale + 0.5) & ~1u;
    }
    const unsigned n = ++g_requestResCalls;
    if (n <= 16 || (n & (n - 1)) == 0) {
        std::uint64_t ret = 0;
        if (c->r[4] > 0x10000) std::memcpy(&ret, reinterpret_cast<const void*>(c->r[4]), sizeof ret);
        std::fprintf(stderr, "[sos-scale] Screen.SetResolution #%u %ux%u mode %d (guest return 0x%llx) -> %ux%u (scale %.3f)\n", n, w, h, static_cast<int>(c->r[1]),
                     static_cast<unsigned long long>(ret), nw, nh, g_renderScale);
    }
    c->r[6] = nw;
    c->r[2] = nh;
    g_requestResOrig(ctx);
}
void InstallRenderScale(int executable) {
    if (const char* e = std::getenv("APS5_SOS_RENDER_SCALE"); e != nullptr && *e != '\0') g_renderScale = std::strtod(e, nullptr);
    if (!(g_renderScale > 0.05 && g_renderScale <= 1.0)) {
        std::fprintf(stderr, "[sos-scale] APS5_SOS_RENDER_SCALE=%g out of (0.05, 1]: using 1 (off)\n", g_renderScale);
        g_renderScale = 1.0;
    }
    ldr_module_info mi{};
    if (ldr_module_info_get(executable, &mi) != LDR_OK) return;
    static constexpr std::uint8_t kSig[] = {0x89, 0x77, 0x08, 0x89, 0x57, 0x0c, 0x4c, 0x89, 0x47, 0x14, 0x89, 0x4f, 0x10, 0xc3};
    const std::uint64_t va = mi.base + 0xa037c0;
    if (std::memcmp(reinterpret_cast<const void*>(va), kSig, sizeof kSig) != 0) {
        std::fprintf(stderr, "[sos-scale] eboot code at 0xa037c0 does not match 01.008.001: render scale not installed\n");
        return;
    }
    const int rc = ldr_override_install(va, &RequestResolutionScaled, &g_requestResOrig);
    std::fprintf(stderr, "[sos-scale] render scale %.3f on Screen.SetResolution (ScreenManager::RequestResolution 0x%llx): %s\n", g_renderScale,
                 static_cast<unsigned long long>(va), rc == LDR_OK ? "installed" : ldr_last_error());
}

}  // namespace

namespace shtsm {

// After the executable and its dependencies are loaded, before any guest code runs.
void SosAfterLoad(int executable) {
    if (const char* e = std::getenv("APS5_SOS_STUBS"); e != nullptr && e[0] == '0') return;
    const int libc = ldr_module_by_name("libc.prx");
    ldr_module_info mi{};
    if (libc < 0 || ldr_module_info_get(libc, &mi) != LDR_OK) return;
    std::uint64_t va = 0;
    if (ldr_module_symbol(libc, "vkuuLfhnSZI", &va) != LDR_OK || va == 0) va = mi.base + 0x18cc0;
    ldr_set_dynlib_observer(&OnDynlib);
    const int rc = ldr_override_install(va, &CxaThrowLogger, &g_cxaThrowOrig);
    std::fprintf(stderr, "[sos-stub] __cxa_throw logger at 0x%llx: %s\n", static_cast<unsigned long long>(va), rc == LDR_OK ? "installed" : ldr_last_error());
    InstallOutputResolution(executable);
    InstallRenderScale(executable);
}

// Registers the SoS stub exports (after the generated table). Returns the number registered, or a negative
// LDR_* error from ldr_register_host_exports.
int SosStubsRegister() {
    if (const char* e = std::getenv("APS5_SOS_STUBS"); e != nullptr && e[0] == '0') {
        std::fprintf(stderr, "[sos-stub] APS5_SOS_STUBS=0: no SoS stub exports registered\n");
        return 0;
    }
    const std::size_t n = sizeof kStubs / sizeof kStubs[0];
    const int rc = ldr_register_host_exports(kStubs, n);
    if (rc != LDR_OK) return rc;
    if (VoTrace()) {
        const int vo = ldr_replace_host_exports(kVoTrace, sizeof kVoTrace / sizeof kVoTrace[0]);
        std::fprintf(stderr, "[sos-vo] VideoOut trace wrappers: %s (APS5_SOS_VIDEOOUT_TRACE=0 disables)\n", vo == LDR_OK ? "installed" : ldr_last_error());
    }
    std::fprintf(stderr, "[sos-stub] %zu SoS tier-A stub exports registered (build/notes/sos-phase1.md)\n", n);
    return static_cast<int>(n);
}

}  // namespace shtsm
