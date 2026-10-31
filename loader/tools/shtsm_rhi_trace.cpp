// shtsm RHI trace (RHI-P0): trace-only wrappers around the title's AgcRHI command thunks, zero behaviour change.
//
// Mechanism: the loader's host override table (ldr_override_install, loader/src/rt/Runtime.cpp). The RHI thread runs
// FRHICommandListBase::Execute (f_1b82a90), which calls every queued command through `call [[cmd]+0]`, i.e.
// recomp_call_indirect -> recomp_lookup_hook (recompHook) -> lookupLocked, and lookupLocked returns the override for
// the thunk's entry VA. Each wrapper counts and then calls the module's own entry with the unchanged guest state.
// Context methods called through the FAgcCommandContext vtable (the RHI bypass path, and the compute context's
// Dispatch) are indirect too and are wrapped the same way; the devirtualised exec -> context edges inside a command
// thunk are direct C calls and are not (and need not be) touched. Nothing is installed unless APS5_RHI_TRACE is set.
//
// Addresses are eboot link addresses (internal design notes (not included), rhi-recon/tab_ctx.md); every hook is verified
// against the mapped guest code / relocated vtable before it is installed, so a different eboot installs nothing.
#include "shtsm_rhi_trace.hpp"

#include <mach/mach.h>
#include <mach/mach_vm.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <time.h>
#include <utility>
#include <vector>

#include "../../gfx/metal/device/RhiShadowAbi.h"
#include "guest_state.h"
#include "ldr/loader.h"

namespace shtsm {
namespace {

enum Kind : int {
    kDrawIndexed, kDraw, kDrawIndirect, kDrawIndexedIndirect, kSetPso, kBeginPass, kEndPass, kSetTexture, kSetUniformBuffer,
    kSetShaderParam, kSetSrv, kBeginQuery, kEndQuery, kDispatch, kBeginFrame, kEndFrame, kEndViewport, kState, kKinds
};
const char* const kKindName[kKinds] = {"DrawIndexed", "Draw", "DrawIndirect", "DrawIndexedIndirect", "SetPSO", "BeginRP", "EndRP",
                                       "SetTex", "SetUB", "SetParam", "SetSRV", "BeginQuery", "EndQuery", "Dispatch", "BeginFrame", "EndFrame",
                                       "EndViewport", "SetState"};

enum Via : int { kCmd = 0, kCtx = 1 };
// How a hook is verified against the mapped image before installing.
enum Check : int {
    kThunkJmp,   // 55 48 89 e5 5d e9 rel32 -> expect (push rbp; mov rbp,rsp; pop rbp; jmp exec)
    kCallAt9,    // 55 48 89 e5 53 50 48 89 fb e8 rel32 -> expect (BeginRenderPass ExecuteAndDestruct)
    kPrologue,   // 55 48 89 e5 and slot 0 of vtable `vt` is this entry (command class with no thunk)
    kVtSlot      // slot `slot` of vtable `vt` (relocated guest data) is this entry
};

struct Hook {
    uint64_t link;       // entry link address
    Kind kind;
    Via via;
    Check check;
    uint64_t expect;     // kThunkJmp / kCallAt9: exec fn link address
    uint64_t vt;         // kPrologue / kVtSlot: vtable link address
    int slot;
    const char* label;
};

// clang-format off
const Hook kHooks[] = {
    // FRHICommand* ExecuteAndDestruct thunks (vtable slot 0 of each command class; rdi = cmd, rsi = cmd list)
    {0x1be8ad0, kDrawIndexed,       kCmd, kThunkJmp, 0x113de30, 0, 0, "cmd DrawIndexedPrimitive"},
    {0x0b83380, kDraw,              kCmd, kThunkJmp, 0x113de10, 0, 0, "cmd DrawPrimitive"},
    {0x0b83c80, kDrawIndirect,      kCmd, kThunkJmp, 0x113e7d0, 0, 0, "cmd DrawPrimitiveIndirect"},
    {0x262ae10, kDrawIndexedIndirect, kCmd, kThunkJmp, 0x113e820, 0, 0, "cmd DrawIndexedPrimitiveIndirect"},
    {0x1b99280, kSetPso,            kCmd, kThunkJmp, 0x113e3b0, 0, 0, "cmd SetGraphicsPipelineState"},
    {0x0e6bf20, kBeginPass,         kCmd, kCallAt9,  0x113e2d0, 0, 0, "cmd BeginRenderPass"},
    {0x0e6bf80, kEndPass,           kCmd, kThunkJmp, 0x113e2f0, 0, 0, "cmd EndRenderPass"},
    {0x0b800c0, kSetTexture,        kCmd, kThunkJmp, 0x113dc50, 0, 0, "cmd SetShaderTexture"},
    {0x0b80140, kSetUniformBuffer,  kCmd, kThunkJmp, 0x113dc00, 0, 0, "cmd SetShaderUniformBuffer"},
    {0x114e390, kSetUniformBuffer,  kCmd, kPrologue, 0, 0x74b09f8, 0, "cmd SetShaderUniformBuffer (Agc refcounted #0)"},
    {0x114e400, kSetUniformBuffer,  kCmd, kPrologue, 0, 0x74b0a18, 0, "cmd SetShaderUniformBuffer (Agc refcounted #1)"},
    {0x114e470, kSetUniformBuffer,  kCmd, kPrologue, 0, 0x74b0a38, 0, "cmd SetShaderUniformBuffer (Agc refcounted #2)"},
    {0x114e4e0, kSetUniformBuffer,  kCmd, kPrologue, 0, 0x74b0a58, 0, "cmd SetShaderUniformBuffer (Agc refcounted #3)"},
    {0x114e550, kSetUniformBuffer,  kCmd, kPrologue, 0, 0x74b0a78, 0, "cmd SetShaderUniformBuffer (Agc refcounted #4)"},
    {0x0b800a0, kSetShaderParam,    kCmd, kThunkJmp, 0x113dbb0, 0, 0, "cmd SetShaderParameter"},
    {0x0b800e0, kSetSrv,            kCmd, kThunkJmp, 0x113dca0, 0, 0, "cmd SetShaderResourceViewParameter"},
    {0x2afadc0, kBeginQuery,        kCmd, kThunkJmp, 0x113f360, 0, 0, "cmd BeginRenderQuery"},
    {0x1be50f0, kEndQuery,          kCmd, kThunkJmp, 0x113f3c0, 0, 0, "cmd EndRenderQuery"},
    {0x0b7b370, kDispatch,          kCmd, kThunkJmp, 0x113e710, 0, 0, "cmd DispatchComputeShader"},
    {0x1b9b080, kBeginFrame,        kCmd, kThunkJmp, 0x113ff80, 0, 0, "cmd BeginFrame"},
    {0x1b9b0a0, kEndFrame,          kCmd, kThunkJmp, 0x113ffb0, 0, 0, "cmd EndFrame"},
    {0x1b9b060, kEndViewport,       kCmd, kThunkJmp, 0x1140000, 0, 0, "cmd EndDrawingViewport"},
    // fixed-function state commands (RHI-P3d: their payload values form the state hash a native draw context is keyed by)
    {0x0b83360, kState,             kCmd, kThunkJmp, 0x113dfe0, 0, 0, "cmd SetViewport"},
    {0x251c640, kState,             kCmd, kThunkJmp, 0x113e1d0, 0, 0, "cmd SetScissorRect"},
    {0x1be3640, kState,             kCmd, kThunkJmp, 0x113dad0, 0, 0, "cmd SetStencilRef"},
    {0x1b9b240, kState,             kCmd, kThunkJmp, 0x113e870, 0, 0, "cmd SetDepthBounds"},
    // FAgcCommandContext vtable 0x74b06c8 slots, reached indirectly only on the bypass path (rdi = context)
    {0x113cf70, kDrawIndexed,       kCtx, kVtSlot, 0, 0x74b06c8, 71, "ctx RHIDrawIndexedPrimitive"},
    {0x113cc20, kDraw,              kCtx, kVtSlot, 0, 0x74b06c8, 68, "ctx RHIDrawPrimitive"},
    {0x113e3e0, kSetPso,            kCtx, kVtSlot, 0, 0x74b06c8, 59, "ctx RHISetGraphicsPipelineState"},
    {0x113c070, kBeginPass,         kCtx, kVtSlot, 0, 0x74b06c8, 77, "ctx RHIBeginRenderPass"},
    {0x113ca10, kEndPass,           kCtx, kVtSlot, 0, 0x74b06c8, 78, "ctx RHIEndRenderPass"},
    {0x1137720, kSetTexture,        kCtx, kVtSlot, 0, 0x74b06c8, 60, "ctx RHISetShaderTexture"},
    {0x1137b80, kSetUniformBuffer,  kCtx, kVtSlot, 0, 0x74b06c8, 64, "ctx RHISetShaderUniformBuffer"},
    {0x1137ad0, kSetSrv,            kCtx, kVtSlot, 0, 0x74b06c8, 63, "ctx RHISetShaderResourceViewParameter"},
    {0x113f390, kBeginQuery,        kCtx, kVtSlot, 0, 0x74b06c8, 39, "ctx RHIBeginRenderQuery"},
    {0x113f3e0, kEndQuery,          kCtx, kVtSlot, 0, 0x74b06c8, 40, "ctx RHIEndRenderQuery"},
    {0x1133430, kDispatch,          kCtx, kVtSlot, 0, 0x74b06c8, 4,  "ctx RHIDispatchComputeShader"},
    {0x11316e0, kDispatch,          kCtx, kVtSlot, 0, 0x74b0558, 4,  "compute ctx RHIDispatchComputeShader"},
    {0x1136ce0, kBeginFrame,        kCtx, kVtSlot, 0, 0x74b06c8, 47, "ctx RHIBeginFrame"},
    {0x1136e90, kEndFrame,          kCtx, kVtSlot, 0, 0x74b06c8, 48, "ctx RHIEndFrame"},
    {0x1140030, kEndViewport,       kCtx, kVtSlot, 0, 0x74b06c8, 46, "ctx RHIEndDrawingViewport"},
};
// clang-format on
constexpr int kNumHooks = sizeof kHooks / sizeof kHooks[0];

ldr_guest_fn g_orig[kNumHooks];
uint64_t g_bias = 0;
int g_level = 0;
bool g_shadow = false;  // APS5_RHI_SHADOW=1: P2 shadow capture of depth-only draws (records + cost; no encode)
int g_shadowLevel = 0;  // APS5_RHI_SHADOW=2: also hand each record to the Metal backend's native shadow encode
bool g_base = false;    // RHI-P3e: records of colour passes too (APS5_RHI_NATIVE set and APS5_RHI_NATIVE_BASE not 0)

inline uint64_t rd64(uint64_t a) { uint64_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), 8); return v; }
inline uint32_t rd32(uint64_t a) { uint32_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), 4); return v; }
inline int32_t rds32(uint64_t a) { int32_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), 4); return v; }

// Fault-free read for pointers whose layout is only M/L-confidence (level 2 detail dump only).
bool safeRd64(uint64_t a, uint64_t* out) {
    if (a < 0x10000) return false;
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), a, 8, reinterpret_cast<mach_vm_address_t>(out), &got) == KERN_SUCCESS && got == 8;
}
bool safeRd32(uint64_t a, uint32_t* out) {
    if (a < 0x10000) return false;
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), a, 4, reinterpret_cast<mach_vm_address_t>(out), &got) == KERN_SUCCESS && got == 4;
}

inline uint64_t mix(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 27; x *= 0x94d049bb133111ebull; x ^= x >> 31;
    return x;
}

// ---- statistics (trace mode only; one mutex: the RHI thread is the only heavy producer) --------------------------
struct PassRec {
    uint32_t draws;
    uint8_t colors;
    bool depth;
    bool depthClear;  // FRHIRenderPassInfo depth action (info+0xd0) load bits [7:6] == EClear
};

constexpr int kHist = 9;  // draws per pass: 0, 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64-127, 128+
const char* const kHistName[kHist] = {"0", "1", "2-3", "4-7", "8-15", "16-31", "32-63", "64-127", "128+"};
int histBucket(uint32_t n) {
    if (n == 0) return 0;
    int b = 1;
    while (b < kHist - 1 && n >= (2u << (b - 1))) ++b;
    return b;
}

struct Stats {
    std::mutex mu;
    // window totals
    uint64_t total[kKinds][2] = {};
    uint64_t frames = 0;
    uint64_t sumF[kKinds] = {}, maxF[kKinds] = {};
    uint64_t passesSum = 0, passesMax = 0, depthOnlySum = 0, depthDrawsSum = 0;
    uint64_t hist[kHist] = {};
    uint64_t psoSum = 0, psoMax = 0, pairSum = 0, pairMax = 0;
    std::unordered_set<uint64_t> psoWindow, pairWindow;
    // current frame
    uint64_t fcnt[kKinds] = {};
    std::vector<PassRec> fpasses;
    std::unordered_set<uint64_t> psoFrame, pairFrame;
    // last completed frame (for the per-pass line)
    std::vector<PassRec> lastPasses;
    uint64_t lastPso = 0, lastPair = 0;
    std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
    uint64_t events = 0;
    uint64_t totalFrames = 0;
} g_st;

// RHI-P3d: the fixed-function state the four state commands set, by VALUE (P3c counted the commands, so every
// SetStencilRef / SetViewport made a new epoch and the native draw's pass context was never found again: "no-ctx").
// Payloads as the exec functions read them (rhi-p0-p2.md section 9): SetViewport f_113dfe0 6 floats at cmd+0x10;
// SetScissorRect f_113e1d0 enable byte at +0x10 and 4 dwords at +0x14 (read only when enabled); SetStencilRef f_113dad0
// the byte at +0x10; SetDepthBounds f_113e870 2 floats at +0x10. Each part carries a set-in-this-pass bit (cleared at
// BeginRenderPass): when the AgcRHI resets a state at pass begin, "not set since begin" is then a function of the pass
// targets (in passSig), whatever value an earlier pass left; when it does not reset, the bit only splits keys.
struct FfState {
    uint32_t viewport[6] = {};
    uint32_t scissor[5] = {};  // [0] enable, [1..4] rect
    uint32_t stencilRef = 0;
    uint32_t depthBounds[2] = {};
    uint32_t setInPass = 0;    // bit 0 viewport, 1 scissor, 2 stencil ref, 3 depth bounds
    uint32_t everSet = 0;      // same bits: a value was set on this thread at all
};
uint64_t ffHash(const FfState& f) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto add = [&h](uint32_t v) { h = (h ^ v) * 0x100000001b3ull; h ^= h >> 29; };
    for (uint32_t v : f.viewport) add(v);
    for (uint32_t v : f.scissor) add(v);
    add(f.stencilRef);
    add(f.depthBounds[0]);
    add(f.depthBounds[1]);
    add(f.setInPass | f.everSet << 8);
    return mix(h);
}

struct ThreadState {
    int depth = 0;        // nesting of wrappers on this thread (a ctx call inside a cmd thunk is not counted twice)
    bool passOpen = false;
    PassRec pass{};
    uint64_t lastPso = 0;
    // shadow: SRV objects last bound per (stage 0 = VS, 1 = PS) and slot (SetShaderResourceViewParameter)
    uint64_t srv[2][32] = {};
    // APS5_RHI_SHADOW=2: the last record of the open pass is held back so that it can be flagged passLast at EndRenderPass
    Aps5RhiDraw held{};
    bool hasHeld = false;
    uint64_t passSeq = 0;
    uint64_t passSig = 0;     // RHI-P3d: identity of the open pass that is stable across frames (render-pass info fields)
    uint64_t stateEpoch = 0;  // RHI-P3d: hash of the fixed-function state values (FfState), see ffHash
    FfState ff;
    int queryDepth = 0;       // open Begin/EndRenderQuery brackets
};
std::atomic<uint64_t> g_passSeq{0};
thread_local ThreadState t_ts;

// level-2 detail dump: draw records of depth-only passes for a few frames after a warm-up
std::atomic<int> g_dumpFrames{0};
std::atomic<uint64_t> g_dumpStartFrame{0};

// ---- P2 shadow capture ---------------------------------------------------------------------------------------------
// Everything a native Metal encode of one depth-only draw needs, read from the RHI objects at the command thunk:
// layouts are the ones the AgcRHI code itself uses (rhi-p0-p2.md section 3).
struct NativeStream { uint64_t va; uint32_t stride, records; };
struct NativeDraw {
    uint64_t pso, vsCode, psCode;  // code = Agc::Shader::code ([[shader+0x30]+0]+0x10): the PM4 ShaderRegistry key
    uint32_t prim, nStreams, nUbs, nSrvs;
    NativeStream streams[8];
    uint64_t ubVa[8], ubCpu[8];
    uint32_t ubBytes[8];
    uint64_t srvVa[8];
    uint64_t ibVa;
    uint32_t ib32, indexed;
    int32_t baseVertex;
    uint32_t firstInstance, numVertices, startIndex, numPrims, numInstances;
    uint64_t pipeKey;
};
struct PsoStatic {  // per RHI PSO, resolved once (fault-free reads: M-confidence chain)
    uint64_t vs, ps, vsCode, psCode, vsAgc, vsIsa70;
    uint8_t vsSha[20];
    uint8_t vsFreq;
    bool ok;
};
struct ShadowStats {
    uint64_t draws = 0, complete = 0, buildNs = 0, buildMaxNs = 0, streams = 0, ubs = 0, srvs = 0, noVsCode = 0, isaMismatch = 0;
    std::unordered_set<uint64_t> keys, codePairs;
};
ShadowStats g_sh;
std::unordered_map<uint64_t, PsoStatic> g_psoStatic;
std::unordered_set<uint64_t> g_keysPrinted;

uint64_t vsharpBase(uint64_t vsharp) { return uint64_t(rd32(vsharp)) | (uint64_t(rd32(vsharp + 4) & 0xffffu) << 32); }

const PsoStatic& psoStatic(uint64_t pso) {
    auto it = g_psoStatic.find(pso);
    if (it != g_psoStatic.end() && it->second.vs == rd64(pso + 0x18) && it->second.ps == rd64(pso + 0x20)) return it->second;
    PsoStatic p{};
    p.vs = rd64(pso + 0x18);
    p.ps = rd64(pso + 0x20);
    // [shader+0x30] is the Agc::Shader* itself (struct Shader: code +0x10, type byte +0x5a, which RHISetShaderUniformBuffer
    // f_1137b80 reads as `movzx esi, byte [[rsi+0x30]+0x5a]`); the P0 chain dereferenced it once too often (boot rhi-p0:
    // noVsCode on every draw). `isa70` now carries the Agc::Shader* for the log line.
    auto codeOf = [](uint64_t shader, uint64_t* agcOut, uint64_t* isa70) {
        uint64_t agc = 0, code = 0;
        if (!shader || !safeRd64(shader + 0x30, &agc) || !safeRd64(agc + 0x10, &code)) return uint64_t(0);
        if (agcOut) *agcOut = agc;
        if (isa70) *isa70 = agc;
        return code;
    };
    p.vsCode = codeOf(p.vs, &p.vsAgc, &p.vsIsa70);
    p.psCode = codeOf(p.ps, nullptr, nullptr);
    if (p.vs) {
        mach_vm_size_t got = 0;
        mach_vm_read_overwrite(mach_task_self(), p.vs + 0x14, 20, reinterpret_cast<mach_vm_address_t>(p.vsSha), &got);
        uint32_t f = 0;
        safeRd32(p.vs + 0x28, &f);
        p.vsFreq = uint8_t(f);
    }
    p.ok = p.vsCode != 0;
    return g_psoStatic.insert_or_assign(pso, p).first->second;
}

// Called under g_st.mu for a draw command inside a depth-only pass. rdi = cmd, rsi = cmd list.
extern "C" void aps5_rhi_shadow_submit(const Aps5RhiDraw*) __attribute__((weak_import));

void shadowCapture(uint64_t cmd, uint64_t cmdList, Kind k, ThreadState& ts) {
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NativeDraw d{};
    const uint64_t ctx = rd64(cmdList + 0x20);
    d.pso = rd64(ctx + 0xdf8);
    d.prim = rd32(ctx + 0xe00);
    const PsoStatic* ps = d.pso ? &psoStatic(d.pso) : nullptr;
    if (ps) { d.vsCode = ps->vsCode; d.psCode = ps->psCode; }
    // vertex streams: V#s the RHI keeps at ctx+0x650 (16 B each), count = PSO+0x58 (RHISetStreamSource f_1136fc0)
    const uint32_t ns = d.pso ? std::min<uint32_t>(rd32(d.pso + 0x58), 8) : 0;
    bool streamsOk = true;
    for (uint32_t i = 0; i < ns; ++i) {
        const uint64_t v = ctx + 0x650 + 16ull * i;
        d.streams[i] = NativeStream{vsharpBase(v), (rd32(v + 4) >> 16) & 0x3fffu, rd32(v + 8)};
        if (!d.streams[i].va) streamsOk = false;
    }
    d.nStreams = ns;
    // VS uniform buffers: TRefCountPtr table ctx+0x780 (stage 0, 20 slots); UB: V# +0x24, CPU copy +0x48, layout +0x18
    for (uint32_t i = 0; i < 20 && d.nUbs < 8; ++i) {
        const uint64_t ub = rd64(ctx + 0x780 + 8ull * i);
        if (!ub) continue;
        d.ubVa[d.nUbs] = vsharpBase(ub + 0x24);
        d.ubCpu[d.nUbs] = rd64(ub + 0x48);
        d.ubBytes[d.nUbs] = rd32(ub + 0x24 + 8);  // V# num_records (stride 0/1: bytes)
        ++d.nUbs;
    }
    // VS SRVs (buffer views: descriptor at view+0x48, kind at view+0x30; RHISetShaderResourceViewParameter f_1137ad0)
    for (uint32_t i = 0; i < 32 && d.nSrvs < 8; ++i)
        if (const uint64_t v = ts.srv[0][i]) d.srvVa[d.nSrvs++] = vsharpBase(v + 0x48);
    if (k == kDrawIndexed) {
        const uint64_t ib = rd64(cmd + 0x10);
        d.indexed = 1;
        d.ibVa = ib ? rd64(ib + 0x40) : 0;
        d.ib32 = ib ? (rd32(ib + 0x5c) & 0xff) : 0;
        d.baseVertex = rds32(cmd + 0x18);
        d.firstInstance = rd32(cmd + 0x1c);
        d.numVertices = rd32(cmd + 0x20);
        d.startIndex = rd32(cmd + 0x24);
        d.numPrims = rd32(cmd + 0x28);
        d.numInstances = rd32(cmd + 0x2c);
    } else {
        d.baseVertex = int32_t(rd32(cmd + 0x10));
        d.numPrims = rd32(cmd + 0x14);
        d.numInstances = rd32(cmd + 0x18);
    }
    uint64_t key = mix(d.vsCode) ^ mix(d.psCode + 1) ^ mix(uint64_t(d.prim) << 8 | d.ib32 | uint64_t(ns) << 16);
    for (uint32_t i = 0; i < ns; ++i) key = mix(key ^ d.streams[i].stride);
    d.pipeKey = key;
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    if (g_shadowLevel >= 2 && aps5_rhi_shadow_submit != nullptr && d.indexed && d.ibVa) {
        // index count as RHIDrawIndexedPrimitive f_113cf70 computes it from ctx+0xe00: list 3/prim, line list 2, strip n+2
        uint32_t perPrim = 1, extra = 0;
        if (d.prim == 0 || d.prim == 5) perPrim = 3;
        else if (d.prim == 2) perPrim = 2;
        else if (d.prim == 1) extra = 2;
        Aps5RhiDraw a{};
        a.abi = APS5_RHI_SHADOW_ABI;
        a.indexed = 1;
        a.vsCode = d.vsCode;
        a.psCode = d.psCode;
        a.index32 = d.ib32 ? 1 : 0;
        a.indexAddress = d.ibVa + uint64_t(d.startIndex) * (a.index32 ? 4 : 2);
        a.indexCount = perPrim * d.numPrims + extra;
        a.baseVertex = d.baseVertex;
        a.firstInstance = d.firstInstance;
        a.numInstances = d.numInstances ? d.numInstances : 1;
        a.prim = d.prim;
        a.nStreams = ns;
        a.depthClear = ts.pass.depthClear ? 1 : 0;
        a.passFirst = ts.pass.draws == 1 ? 1 : 0;  // the caller counted this draw already
        a.passSeq = ts.passSeq;
        for (uint32_t i = 0; i < ns; ++i) a.streams[i] = Aps5RhiStream{d.streams[i].va, d.streams[i].stride, d.streams[i].records};
        // v2 (P3): the VS binding sources. UBs: the context's TRefCountPtr table (ctx+0x780, stage 0), V# at UB+0x24;
        // SRVs: the views bound by SetShaderResourceViewParameter (descriptor at view+0x48).
        a.pso = d.pso;
        a.stateEpoch = ts.stateEpoch;
        a.passSig = ts.passSig;
        a.inQuery = ts.queryDepth > 0 ? 1 : 0;
        // P3g: RHISetShaderUniformBuffer f_1137b80 indexes the UB tables by the shader's UE frequency (shader+0x28: jump
        // table 0..4 -> table index 0..4, ctx+0x780 + index * 0xa0): SF_Vertex 0, SF_Mesh 1, SF_Pixel 3. A mesh PSO's
        // vertex-stage UBs are in table 1.
        const uint64_t vsTable = ctx + 0x780 + 0xa0ull * (ps != nullptr && ps->vsFreq == 1 ? 1 : 0);
        for (uint32_t i = 0; i < APS5_RHI_MAX_UBS; ++i) {
            const uint64_t ub = rd64(vsTable + 8ull * i);
            if (!ub) continue;
            a.ubMask |= 1u << i;
            std::memcpy(a.ub[i], reinterpret_cast<const void*>(ub + 0x24), 16);
        }
        for (uint32_t j = 0; j < APS5_RHI_MAX_SRVS; ++j) {
            const uint64_t v = ts.srv[0][j];
            if (!v) continue;
            a.srvMask |= 1u << j;
            std::memcpy(a.srv[j], reinterpret_cast<const void*>(v + 0x48), 16);
        }
        // v4 (P3e): the pixel stage's sources: the SF_Pixel UB table and the PS SRVs.
        // P3g: the PS table is index 3 (ctx+0x780 + 3 * 0xa0: f_1137b80 maps frequency 3 to table 3). P3e read index 1,
        // the SF_Mesh table, so a PS uniform buffer was never a source: ~300 PS recipes per gameplay run were "not
        // capable" on "guest-buffers b63 eN dword 0 varies with no memory, RHI, user-data source" (per-draw UB
        // addresses). Captured for every draw with a PS (masked depth-only draws bind PS UBs too), not only colour passes.
        a.colorTargets = ts.pass.colors;
        if (ts.pass.colors > 0 || d.psCode != 0) {
            for (uint32_t i = 0; i < APS5_RHI_MAX_UBS; ++i) {
                const uint64_t ub = rd64(ctx + 0x780 + 0xa0ull * 3 + 8ull * i);
                if (!ub) continue;
                a.psUbMask |= 1u << i;
                std::memcpy(a.psUb[i], reinterpret_cast<const void*>(ub + 0x24), 16);
            }
            for (uint32_t j = 0; j < APS5_RHI_MAX_SRVS; ++j) {
                const uint64_t v = ts.srv[1][j];
                if (!v) continue;
                a.psSrvMask |= 1u << j;
                std::memcpy(a.psSrv[j], reinterpret_cast<const void*>(v + 0x48), 16);
            }
        }
        a.frame = g_st.totalFrames;
        a.captureNs = dt;
        if (ts.hasHeld) aps5_rhi_shadow_submit(&ts.held);
        ts.held = a;
        ts.hasHeld = true;
    }
    ShadowStats& s = g_sh;
    ++s.draws;
    s.buildNs += dt;
    s.buildMaxNs = std::max(s.buildMaxNs, dt);
    s.streams += ns;
    s.ubs += d.nUbs;
    s.srvs += d.nSrvs;
    if (!d.vsCode) ++s.noVsCode;
    if (ps && ps->vsCode && (ps->vsCode & 0xff)) ++s.isaMismatch;  // code must be 256-byte aligned (SPI_SHADER_PGM_LO)
    const bool complete = d.vsCode && ns > 0 && streamsOk && (!d.indexed || d.ibVa);
    if (complete) ++s.complete;
    s.keys.insert(key);
    s.codePairs.insert(mix(d.vsCode) ^ d.psCode);
    if (g_keysPrinted.size() < 64 && g_keysPrinted.insert(key).second) {
        char sha[41] = {};
        if (ps) for (int i = 0; i < 20; ++i) std::snprintf(sha + 2 * i, 3, "%02x", ps->vsSha[i]);
        char st[160] = {};
        int n = 0;
        for (uint32_t i = 0; i < ns && n < 140; ++i) n += std::snprintf(st + n, sizeof st - n, "%s%u", i ? "," : "", d.streams[i].stride);
        std::fprintf(stderr,
                     "[rhi-shadow] new key %016" PRIx64 ": pso=0x%" PRIx64 " vsCode=0x%" PRIx64 " psCode=0x%" PRIx64 " vsAgc=0x%" PRIx64
                     " vsFreq=%u vsSha1=%s prim=%u ib32=%u streams=%u strides=[%s] ubs=%u srvs=%u complete=%d\n",
                     key, d.pso, d.vsCode, d.psCode, ps ? ps->vsIsa70 : 0, ps ? ps->vsFreq : 0, sha, d.prim, d.ib32, ns, st, d.nUbs, d.nSrvs,
                     int(complete));
    }
    if (g_level >= 2 && g_dumpFrames.load() > 0) {
        std::fprintf(stderr,
                     "[rhi-shadow-draw] f%" PRIu64 " key=%016" PRIx64 " s0=0x%" PRIx64 "/%u/%u ib=0x%" PRIx64 " ub0=0x%" PRIx64 "(cpu 0x%" PRIx64
                     " %uB) srv0=0x%" PRIx64 " base=%d first=%u nverts=%u start=%u nprims=%u ninst=%u\n",
                     g_st.totalFrames, key, d.streams[0].va, d.streams[0].stride, d.streams[0].records, d.ibVa, d.ubVa[0], d.ubCpu[0],
                     d.ubBytes[0], d.srvVa[0], d.baseVertex, d.firstInstance, d.numVertices, d.startIndex, d.numPrims, d.numInstances);
    }
}

void printShadowLocked(double frames) {
    ShadowStats& s = g_sh;
    const double D = s.draws ? double(s.draws) : 1.0;
    std::fprintf(stderr,
                 "[rhi-shadow] depth-only draws=%" PRIu64 " (%.1f/frame) complete=%.1f%% build avg=%.0f ns max=%" PRIu64
                 " ns per draw; streams/draw=%.2f vsUBs/draw=%.2f vsSRVs/draw=%.2f; noVsCode=%" PRIu64 " codeUnaligned=%" PRIu64
                 "; pipe keys=%zu vs/ps code pairs=%zu (window); pm4 reference ~70 us/draw\n",
                 s.draws, double(s.draws) / (frames > 0 ? frames : 1.0), 100.0 * double(s.complete) / D, double(s.buildNs) / D, s.buildMaxNs,
                 double(s.streams) / D, double(s.ubs) / D, double(s.srvs) / D, s.noVsCode, s.isaMismatch, s.keys.size(), s.codePairs.size());
    s = ShadowStats{};
}


void printWindowLocked(double secs) {
    Stats& s = g_st;
    const double F = s.frames ? double(s.frames) : 1.0;
    char line[4096];
    std::fprintf(stderr, "[rhi-trace] window %.1fs: frames=%" PRIu64 " (%.2f fps) total-frames=%" PRIu64 " (frame = EndFrame command)\n", secs,
                 s.frames, double(s.frames) / secs, s.totalFrames);
    int n = std::snprintf(line, sizeof line, "[rhi-trace] cmds/frame avg(max):");
    for (int k = 0; k < kKinds; ++k) {
        if (!s.total[k][kCmd] && !s.total[k][kCtx]) continue;
        n += std::snprintf(line + n, sizeof line - n, " %s=%.1f(%" PRIu64 ")", kKindName[k], double(s.sumF[k]) / F, s.maxF[k]);
        if (n > (int)sizeof line - 64) break;
    }
    std::fprintf(stderr, "%s\n", line);
    n = std::snprintf(line, sizeof line, "[rhi-trace] window totals cmd/ctx-indirect:");
    for (int k = 0; k < kKinds; ++k) {
        if (!s.total[k][kCmd] && !s.total[k][kCtx]) continue;
        n += std::snprintf(line + n, sizeof line - n, " %s=%" PRIu64 "/%" PRIu64, kKindName[k], s.total[k][kCmd], s.total[k][kCtx]);
        if (n > (int)sizeof line - 64) break;
    }
    std::fprintf(stderr, "%s\n", line);
    n = std::snprintf(line, sizeof line,
                      "[rhi-trace] passes/frame avg=%.1f max=%" PRIu64 " depth-only/frame=%.1f (draws in depth-only passes/frame=%.1f) draws/pass hist:",
                      double(s.passesSum) / F, s.passesMax, double(s.depthOnlySum) / F, double(s.depthDrawsSum) / F);
    for (int b = 0; b < kHist; ++b) n += std::snprintf(line + n, sizeof line - n, " [%s]=%" PRIu64, kHistName[b], s.hist[b]);
    std::fprintf(stderr, "%s\n", line);
    std::fprintf(stderr,
                 "[rhi-trace] unique PSOs/frame avg=%.1f max=%" PRIu64 " (window %zu); unique VS+PS pairs/frame avg=%.1f max=%" PRIu64 " (window %zu)\n",
                 double(s.psoSum) / F, s.psoMax, s.psoWindow.size(), double(s.pairSum) / F, s.pairMax, s.pairWindow.size());
    // last completed frame's pass sequence: <colorRTs>[D]:<draws>, consecutive repeats folded as xN
    n = std::snprintf(line, sizeof line, "[rhi-trace] last frame %zu passes (psos=%" PRIu64 " pairs=%" PRIu64 "):", s.lastPasses.size(), s.lastPso,
                      s.lastPair);
    for (size_t i = 0; i < s.lastPasses.size();) {
        size_t j = i;
        const PassRec& p = s.lastPasses[i];
        while (j < s.lastPasses.size() && s.lastPasses[j].draws == p.draws && s.lastPasses[j].colors == p.colors && s.lastPasses[j].depth == p.depth) ++j;
        n += std::snprintf(line + n, sizeof line - n, " %uc%s:%u", p.colors, p.depth ? "D" : "", p.draws);
        if (j - i > 1) n += std::snprintf(line + n, sizeof line - n, "x%zu", j - i);
        i = j;
        if (n > (int)sizeof line - 48) { std::snprintf(line + n, sizeof line - n, " ..."); break; }
    }
    std::fprintf(stderr, "%s\n", line);
    if (g_shadow) printShadowLocked(double(s.frames));
    std::fflush(stderr);
}

void resetWindowLocked() {
    Stats& s = g_st;
    std::memset(s.total, 0, sizeof s.total);
    s.frames = 0;
    std::memset(s.sumF, 0, sizeof s.sumF);
    std::memset(s.maxF, 0, sizeof s.maxF);
    s.passesSum = s.passesMax = s.depthOnlySum = s.depthDrawsSum = 0;
    std::memset(s.hist, 0, sizeof s.hist);
    s.psoSum = s.psoMax = s.pairSum = s.pairMax = 0;
    s.psoWindow.clear();
    s.pairWindow.clear();
    s.windowStart = std::chrono::steady_clock::now();
}

void maybePrintLocked() {
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - g_st.windowStart).count();
    if (secs < 10.0) return;
    printWindowLocked(secs);
    resetWindowLocked();
}

void endFrameLocked() {
    Stats& s = g_st;
    ++s.frames;
    ++s.totalFrames;
    for (int k = 0; k < kKinds; ++k) {
        s.sumF[k] += s.fcnt[k];
        s.maxF[k] = std::max<uint64_t>(s.maxF[k], s.fcnt[k]);
        s.fcnt[k] = 0;
    }
    const uint64_t np = s.fpasses.size();
    s.passesSum += np;
    s.passesMax = std::max(s.passesMax, np);
    for (const PassRec& p : s.fpasses)
        if (p.depth && p.colors == 0) { ++s.depthOnlySum; s.depthDrawsSum += p.draws; }
    s.psoSum += s.psoFrame.size();
    s.psoMax = std::max<uint64_t>(s.psoMax, s.psoFrame.size());
    s.pairSum += s.pairFrame.size();
    s.pairMax = std::max<uint64_t>(s.pairMax, s.pairFrame.size());
    s.lastPso = s.psoFrame.size();
    s.lastPair = s.pairFrame.size();
    s.psoFrame.clear();
    s.pairFrame.clear();
    s.lastPasses.swap(s.fpasses);
    s.fpasses.clear();
    if (g_level >= 2) {
        if (s.totalFrames == g_dumpStartFrame.load()) g_dumpFrames.store(3);
        else if (g_dumpFrames.load() > 0) g_dumpFrames.fetch_sub(1);
    }
    maybePrintLocked();
}

void notePsoLocked(uint64_t pso) {
    if (pso < 0x10000) return;
    Stats& s = g_st;
    s.psoFrame.insert(pso);
    s.psoWindow.insert(pso);
    // PSO (0x80, ctor f_11402c0): VS/PS refs at +0x18/+0x20 (in-object reads)
    const uint64_t pair = mix(rd64(pso + 0x18)) ^ rd64(pso + 0x20);
    s.pairFrame.insert(pair);
    s.pairWindow.insert(pair);
}

// level 2: one line per draw inside depth-only passes for 3 frames (P2 design input: PSO -> VS hash / ISA, IB)
void dumpDraw(uint64_t ctx, uint64_t cmd, Kind k) {
    uint64_t pso = 0, vs = 0, ps = 0, sub = 0, isa = 0, ib = 0, ibva = 0;
    uint32_t hash = 0, ibn = 0, ib32 = 0;
    safeRd64(ctx + 0xdf8, &pso);
    if (pso) { safeRd64(pso + 0x18, &vs); safeRd64(pso + 0x20, &ps); }
    if (vs) { safeRd32(vs + 0x14, &hash); safeRd64(vs + 0x30, &sub); }
    if (sub) safeRd64(sub + 0x70, &isa);
    if (k == kDrawIndexed) {
        ib = rd64(cmd + 0x10);
        if (ib) { safeRd64(ib + 0x40, &ibva); safeRd32(ib + 0x58, &ibn); safeRd32(ib + 0x5c, &ib32); }
        std::fprintf(stderr,
                     "[rhi-draw] f%" PRIu64 " pass%zu %s pso=0x%" PRIx64 " vs=0x%" PRIx64 " vshash=0x%08x vsisa=0x%" PRIx64 " ps=0x%" PRIx64
                     " ib=0x%" PRIx64 " ibva=0x%" PRIx64 " ibn=%u ib32=0x%x base=%d first=%u nverts=%u start=%u nprims=%u ninst=%u\n",
                     g_st.totalFrames, g_st.fpasses.size(), kKindName[k], pso, vs, hash, isa, ps, ib, ibva, ibn, ib32, rds32(cmd + 0x18),
                     rd32(cmd + 0x1c), rd32(cmd + 0x20), rd32(cmd + 0x24), rd32(cmd + 0x28), rd32(cmd + 0x2c));
    } else {
        std::fprintf(stderr,
                     "[rhi-draw] f%" PRIu64 " pass%zu %s pso=0x%" PRIx64 " vs=0x%" PRIx64 " vshash=0x%08x vsisa=0x%" PRIx64 " ps=0x%" PRIx64
                     " base=%u nprims=%u ninst=%u\n",
                     g_st.totalFrames, g_st.fpasses.size(), kKindName[k], pso, vs, hash, isa, ps, rd32(cmd + 0x10), rd32(cmd + 0x14),
                     rd32(cmd + 0x18));
    }
}

void onEnter(int i, rt_guest_state* c) {
    const Hook& h = kHooks[i];
    ThreadState& ts = t_ts;
    if (h.via == kCtx && ts.depth > 0) return;  // reached from inside a wrapped command thunk: already counted
    const uint64_t rdi = c->gpr[RT_GS_RDI], rsi = c->gpr[RT_GS_RSI];
    std::lock_guard lk(g_st.mu);
    Stats& s = g_st;
    ++s.total[h.kind][h.via];
    ++s.fcnt[h.kind];
    switch (h.kind) {
        case kDrawIndexed:
        case kDraw:
        case kDrawIndirect:
        case kDrawIndexedIndirect:
            if (ts.passOpen) {
                ++ts.pass.draws;
                // records: depth-only passes, and (RHI-P3e, unless APS5_RHI_NATIVE_BASE=0) colour passes
                if (g_shadow && h.via == kCmd && ((ts.pass.depth && ts.pass.colors == 0) || (g_base && ts.pass.colors > 0)) && (h.kind == kDrawIndexed || h.kind == kDraw))
                    shadowCapture(rdi, rsi, h.kind, ts);
                if (g_level >= 2 && h.via == kCmd && ts.pass.depth && ts.pass.colors == 0 && g_dumpFrames.load() > 0 &&
                    (h.kind == kDrawIndexed || h.kind == kDraw))
                    dumpDraw(rd64(rsi + 0x20), rdi, h.kind);
            }
            break;
        case kSetPso: {
            // cmd: FGraphicsPipelineState* at cmd+0x10, its RHI PSO at +0x18 (f_1b7a630); ctx: rsi = RHI PSO
            uint64_t pso = 0;
            if (h.via == kCmd) {
                const uint64_t gps = rd64(rdi + 0x10);
                if (gps) pso = rd64(gps + 0x18);
            } else {
                pso = rsi;
            }
            ts.lastPso = pso;
            notePsoLocked(pso);
            break;
        }
        case kBeginPass: {
            // FRHIRenderPassInfo (cmd+0x10 | ctx: rsi): 8 color entries of 0x18 (RT ptr at +0), depth RT at +0xc0
            const uint64_t info = h.via == kCmd ? rdi + 0x10 : rsi;
            if (ts.passOpen) s.fpasses.push_back(ts.pass);  // unbalanced Begin: close the previous one
            ts.passOpen = true;
            ts.pass = PassRec{0, 0, false, false};
            ts.passSeq = ++g_passSeq;
            if (ts.hasHeld) { ts.held.passLast = 1; aps5_rhi_shadow_submit(&ts.held); ts.hasHeld = false; }
            ts.passSig = 0;
            if (info >= 0x10000) {
                // FColorEntry (0x18): RenderTarget +0, ResolveTarget +8, ArraySlice +0x10, MipIndex +0x14, Action +0x15;
                // FDepthStencilEntry at +0xc0: target +0xc0, resolve +0xc8, Action +0xd0, ExclusiveDepthStencil +0xd1.
                uint64_t sig = 0x9e3779b97f4a7c15ull;
                for (int r = 0; r < 8; ++r) {
                    const uint64_t e = info + 0x18 * r;
                    const uint64_t rt = rd64(e);
                    if (rt) ++ts.pass.colors;
                    sig = mix(sig ^ rt) ^ mix(rd64(e + 8) + 1);
                    sig = mix(sig ^ (uint64_t(rd32(e + 0x10)) << 16 | *reinterpret_cast<const uint8_t*>(e + 0x14) << 8 | *reinterpret_cast<const uint8_t*>(e + 0x15)));
                }
                ts.pass.depth = rd64(info + 0xc0) != 0;
                ts.pass.depthClear = (*reinterpret_cast<const uint8_t*>(info + 0xd0) & 0xc0) == 0x80;
                sig = mix(sig ^ rd64(info + 0xc0)) ^ mix(rd64(info + 0xc8) + 2);
                sig = mix(sig ^ (uint64_t(*reinterpret_cast<const uint8_t*>(info + 0xd0)) << 8 | *reinterpret_cast<const uint8_t*>(info + 0xd1)));
                ts.passSig = sig;
            }
            ts.ff.setInPass = 0;
            ts.stateEpoch = ffHash(ts.ff);
            break;
        }
        case kSetSrv:
            // cmd: shader +0x10, slot +0x18, view +0x20; ctx: rsi shader, edx slot, rcx view. Frequency byte shader+0x28.
            if (g_shadow) {
                const uint64_t sh = h.via == kCmd ? rd64(rdi + 0x10) : rsi;
                const uint32_t slot = h.via == kCmd ? rd32(rdi + 0x18) : uint32_t(c->gpr[RT_GS_RDX]);
                const uint64_t view = h.via == kCmd ? rd64(rdi + 0x20) : c->gpr[RT_GS_RCX];
                const uint8_t freq = sh ? *reinterpret_cast<const uint8_t*>(sh + 0x28) : 0xff;
                const int stage = freq == 0 || freq == 1 ? 0 : freq == 3 ? 1 : -1;  // (P3g: a mesh PSO's SRVs are its vertex stage's)
                if (stage >= 0 && slot < 32) ts.srv[stage][slot] = view;
            }
            break;
        case kState:
            if (h.via == kCmd) {
                FfState& f = ts.ff;
                uint32_t bit = 0;
                switch (h.link) {
                    case 0x0b83360:  // SetViewport
                        for (int i = 0; i < 6; ++i) f.viewport[i] = rd32(rdi + 0x10 + 4 * i);
                        bit = 1;
                        break;
                    case 0x251c640: {  // SetScissorRect
                        const uint8_t en = *reinterpret_cast<const uint8_t*>(rdi + 0x10);
                        f.scissor[0] = en;
                        for (int i = 0; i < 4; ++i) f.scissor[1 + i] = en ? rd32(rdi + 0x14 + 4 * i) : 0;
                        bit = 2;
                        break;
                    }
                    case 0x1be3640:  // SetStencilRef
                        f.stencilRef = *reinterpret_cast<const uint8_t*>(rdi + 0x10);
                        bit = 4;
                        break;
                    case 0x1b9b240:  // SetDepthBounds
                        f.depthBounds[0] = rd32(rdi + 0x10);
                        f.depthBounds[1] = rd32(rdi + 0x14);
                        bit = 8;
                        break;
                    default:
                        break;
                }
                f.setInPass |= bit;
                f.everSet |= bit;
                ts.stateEpoch = ffHash(f);
            }
            break;
        case kBeginQuery:
            ++ts.queryDepth;
            break;
        case kEndQuery:
            if (ts.queryDepth > 0) --ts.queryDepth;
            break;
        case kEndPass:
            if (ts.hasHeld) {  // only set at shadow level 2 (aps5_rhi_shadow_submit present)
                ts.held.passLast = 1;
                aps5_rhi_shadow_submit(&ts.held);
                ts.hasHeld = false;
            }
            if (ts.passOpen) {
                s.hist[histBucket(ts.pass.draws)]++;
                s.fpasses.push_back(ts.pass);
                ts.passOpen = false;
            }
            break;
        case kEndFrame:
            endFrameLocked();
            break;
        default:
            break;
    }
    if ((++s.events & 4095) == 0) maybePrintLocked();  // keep printing when no EndFrame arrives
}

template <int I>
void Wrap(void* ctx) {
    ThreadState& ts = t_ts;
    onEnter(I, static_cast<rt_guest_state*>(ctx));
    ++ts.depth;
    g_orig[I](ctx);
    --ts.depth;
}

template <int... I>
constexpr std::array<ldr_guest_fn, sizeof...(I)> makeWrappers(std::integer_sequence<int, I...>) {
    return {&Wrap<I>...};
}

bool verify(const Hook& h, uint64_t va, std::string* why) {
    char buf[256];
    const uint8_t* p = reinterpret_cast<const uint8_t*>(va);
    auto vtSlot = [&](uint64_t vt, int slot) { return rd64(g_bias + vt + 8ull * unsigned(slot)); };
    switch (h.check) {
        case kThunkJmp: {
            static const uint8_t pre[] = {0x55, 0x48, 0x89, 0xe5, 0x5d, 0xe9};
            if (std::memcmp(p, pre, sizeof pre) != 0) { *why = "not a push/mov/pop/jmp thunk"; return false; }
            const uint64_t tgt = va + 10 + int64_t(rds32(va + 6));
            if (tgt != g_bias + h.expect) {
                std::snprintf(buf, sizeof buf, "thunk jumps to 0x%" PRIx64 ", expected 0x%" PRIx64, tgt - g_bias, h.expect);
                *why = buf;
                return false;
            }
            return true;
        }
        case kCallAt9: {
            static const uint8_t pre[] = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0xe8};
            if (std::memcmp(p, pre, sizeof pre) != 0) { *why = "unexpected ExecuteAndDestruct prologue"; return false; }
            const uint64_t tgt = va + 14 + int64_t(rds32(va + 10));
            if (tgt != g_bias + h.expect) {
                std::snprintf(buf, sizeof buf, "calls 0x%" PRIx64 ", expected 0x%" PRIx64, tgt - g_bias, h.expect);
                *why = buf;
                return false;
            }
            return true;
        }
        case kPrologue:
        case kVtSlot: {
            static const uint8_t pre[] = {0x55, 0x48, 0x89, 0xe5};
            if (std::memcmp(p, pre, sizeof pre) != 0) { *why = "no push rbp; mov rbp,rsp prologue"; return false; }
            const uint64_t got = vtSlot(h.vt, h.check == kPrologue ? 0 : h.slot);
            if (got != va) {
                std::snprintf(buf, sizeof buf, "vtable 0x%" PRIx64 "[%d] = 0x%" PRIx64 ", not this entry", h.vt, h.slot, got - g_bias);
                *why = buf;
                return false;
            }
            return true;
        }
    }
    return false;
}

}  // namespace

int RhiTraceInstall(int exeHandle) {
    const char* env = std::getenv("APS5_RHI_TRACE");
    const char* shadow = std::getenv("APS5_RHI_SHADOW");
    g_shadow = shadow && *shadow && std::strcmp(shadow, "0") != 0;
    g_shadowLevel = g_shadow ? std::max(1, std::atoi(shadow)) : 0;
    // RHI-P3: APS5_RHI_NATIVE (1 = native depth-only draws, verify = shadow-compare) needs the level-2 records
    if (const char* native = std::getenv("APS5_RHI_NATIVE"); native && *native && std::strcmp(native, "0") != 0) {
        g_shadow = true;
        g_shadowLevel = std::max(g_shadowLevel, 2);
        const char* base = std::getenv("APS5_RHI_NATIVE_BASE");
        g_base = base == nullptr || std::strcmp(base, "0") != 0;  // P3e kill switch: APS5_RHI_NATIVE_BASE=0
    }
    const bool trace = env && *env && std::strcmp(env, "0") != 0;
    if (!trace && !g_shadow) return 0;
    g_level = trace && std::atoi(env) > 0 ? std::atoi(env) : 1;
    ldr_module_info mi{};
    if (ldr_module_info_get(exeHandle, &mi) != LDR_OK) {
        std::fprintf(stderr, "[rhi-trace] module info for handle %d failed: %s; no hooks\n", exeHandle, ldr_last_error());
        return 0;
    }
    g_bias = mi.base;
    if (const char* d = std::getenv("APS5_RHI_TRACE_DUMP_FRAME")) g_dumpStartFrame.store(std::strtoull(d, nullptr, 0));
    else g_dumpStartFrame.store(60);
    static const auto wrappers = makeWrappers(std::make_integer_sequence<int, kNumHooks>{});
    int ok = 0;
    for (int i = 0; i < kNumHooks; ++i) {
        const Hook& h = kHooks[i];
        const uint64_t va = g_bias + h.link;
        std::string why;
        if (va < mi.image_start || va >= mi.image_end) why = "outside the executable image";
        else if (!verify(h, va, &why)) {
        } else if (ldr_override_install(va, wrappers[i], &g_orig[i]) != LDR_OK) why = ldr_last_error();
        else if (ldr_lookup(va) != wrappers[i]) why = "installed but the address table does not resolve to the wrapper";
        else { ++ok; continue; }
        std::fprintf(stderr, "[rhi-trace] skip %s @0x%" PRIx64 ": %s\n", h.label, h.link, why.c_str());
    }
    std::fprintf(stderr, "[rhi-trace] installed %d/%d hooks (level %d%s, %s bias 0x%" PRIx64 "); stats every 10 s\n", ok, kNumHooks, g_level, g_shadow ? ", shadow capture" : "",
                 mi.file_name ? mi.file_name : "?", g_bias);
    return ok;
}

}  // namespace shtsm
