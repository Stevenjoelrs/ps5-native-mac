// RHI-level native encode of depth-only draws (RHI-P2 shadow, RHI-P3 native). See internal design notes (not included).
//
// The title's RHI command hooks hand a record of every indexed draw of a depth-only RHI render pass (RhiShadowAbi.h, RHI
// thread). On the CP thread:
//  * Pm4Draw (VulkanDevice::Draw, after its own encode): matches the record to the PM4 draw. It learns, per RHI PSO, a
//    binding recipe: which RHI uniform buffer / SRV V# feeds each VS guest-buffer element, and which push-constant dwords
//    are constant or RHI-sourced. It also learns, per RHI pass + PSO + state epoch, the fixed-function state and the
//    render-target continuation plan. Every learn draw also checks the recipe's prediction against what the PM4 path bound
//    (self-validation).
//    - APS5_RHI_SHADOW=2: P2, re-encodes into a scratch depth target with the PM4 binding copied.
//    - APS5_RHI_NATIVE=verify: the same, but with the binding the recipe builds from the RHI record, plus depth compares.
//  * NativeDraw (APS5_RHI_NATIVE=1, from the PM4 packet loop before any translation): when the record, a validated recipe
//    and a pass context exist, the draw is encoded natively into the REAL depth target at its stream position (same
//    encoder policy, labels recorded by the caller first) and the PM4 translation is skipped. P3d: contexts are keyed by
//    values stable across frames (RHI pass signature, PSO + strides, fixed-function state values), so a context learned
//    in one frame serves the next; the pass instance must have been opened by a PM4 draw into the same attachments.
// Off by default: with none of the variables set nothing here runs.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_DEVICE_RHISHADOW_HPP
#define ANYPS5_GFX_METAL_DEVICE_RHISHADOW_HPP

#include "DrawDispatch.hpp"
#include "DrawState.hpp"
#include "EncoderPolicy.hpp"
#include "HostTargets.hpp"
#include "RenderTargets.hpp"
#include <Metal/Metal.hpp>
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace ShaderRecompiler {
struct RecompileResult;
}
namespace AgcDriver::Graphics {
struct CompiledShader;
}

namespace AgcDriver::Metal {
class MetalRuntime;
struct ShaderReflection;
namespace RhiShadow {

bool On();        // any observer mode: APS5_RHI_SHADOW>=2 or APS5_RHI_NATIVE set
bool NativeOn();  // APS5_RHI_NATIVE=1: native draws replace the PM4 translation
bool BaseOn();    // P3e: draws with a bound pixel stage (colour passes, masked depth) too; APS5_RHI_NATIVE_BASE=0 turns it off

struct ArgSet {
    MTL::Buffer* buffer;
    std::uint64_t offset;
    std::uint32_t index;  // vertex-stage buffer index
    std::uint64_t bytes;  // argument buffer layout bytes
};
struct VertexBuffer {
    std::uint64_t guestAddress, guestEnd;  // zero-copy binding (else copy = true)
    std::uint32_t slot;
    bool copy;
};

// What the PM4 draw used (filled by VulkanDevice::Draw after its encode; every pointer valid for the call only).
struct Pm4DrawView {
    MetalRuntime* runtime = nullptr;
    const DrawPlan* plan = nullptr;
    const DrawCommandPlan* command = nullptr;
    MTL::RenderPipelineState* pipeline = nullptr;  // pipelines[0] (plan->passes.size() == 1 only)
    MTL::Texture* depth = nullptr;                 // provisioned depth attachment ([8])
    MTL::Texture* stencil = nullptr;               // [9]
    std::uint64_t depthHandle = 0;                 // provisioned.handles[8] (texture ResourceUse id)
    bool anyColor = false;                         // any colour attachment provisioned
    bool depthClear = false, stencilClear = false; // DepthLoad of this draw (a pass that starts cleared)
    float clearDepth = 1.0f;
    std::uint8_t clearStencil = 0;
    bool meshPath = false, hostIndices = false, fragmentBindings = false, vsTextures = false;
    std::vector<ArgSet> vsSets;
    MTL::Buffer* sizeTable = nullptr;
    std::uint64_t sizeTableOffset = 0, sizeTableBytes = 0;
    const std::byte* push = nullptr;
    std::size_t pushBytes = 0;
    bool vsPush = false, fsPush = false;
    std::vector<VertexBuffer> vertexBuffers;
    const std::vector<ResourceUse>* uses = nullptr;  // vertex-stage resource uses (windows referenced by the argument data)
    std::uint32_t indexCount = 0;                      // encoded index count
    // ---- P3 learning inputs ----
    std::span<const Graphics::CompiledShader> shaders;   // the draw's stages (AssemblePushConstants)
    const ShaderRecompiler::RecompileResult* vsProgram = nullptr;
    std::uint32_t vsPushOffset = 0;
    const ShaderReflection* vsReflection = nullptr;
    const ShaderReflection* fsReflection = nullptr;
    const RenderTargetPlan* targetPlan = nullptr;
    std::array<std::uint64_t, 10> handles{};
    std::array<MTL::Texture*, 10> textures{};
    const std::array<std::optional<HostTargetSurface>, 10>* surfaces = nullptr;  // ProvisionTargets inputs (re-provision)
    std::array<bool, 10> storesTo{};
    // ---- P3e: the pixel stage (colour passes, masked depth) ----
    const ShaderRecompiler::RecompileResult* fsProgram = nullptr;  // the PS program the PM4 path bound (descriptor words)
    std::uint32_t fsPushOffset = 0;
    bool fsStores = false;                        // the PS stored images (write-back) or bound a fault buffer
    std::vector<ArgSet> fsSets;                   // the PM4 PS argument buffers (verify re-encode)
    MTL::Buffer* fsSizeTable = nullptr;
    std::uint64_t fsSizeTableOffset = 0, fsSizeTableBytes = 0;
    std::vector<MTL::Texture*> fsTextures;        // the views the PS argument buffers reference (verify residency)
    std::vector<std::uint64_t> fsTextureHandles;  // their cache handles (GX-FEEDBACK: an attachment sampled = a copy on PM4)
    const std::vector<ResourceUse>* fsUses = nullptr;
    // ---- P3f: the mesh path (NGG; the mesh stage is the "VS" above: vsProgram / vsSets / vsReflection) ----
    // The PM4 draw's own parameters (DrawCommandPlan carries no index range on the mesh path) and its mesh plan.
    std::uint64_t drawIndexAddress = 0;
    std::uint32_t drawIndexCount = 0, drawInstances = 0;
    bool drawIndexed = false, drawIndirect = false;
    bool meshSingleChunk = false;  // one direct grid: no staged MeshArguments block, MeshDrawPush words 4/5 zero
    std::uint32_t meshInputPrimitive = 0, meshPrimitivesPerGroup = 0, meshGroups = 0, meshInstances = 0;
    std::array<std::uint32_t, 3> meshWorkgroup{};
    // P3i: back to the defaults with the vectors' storage kept (VulkanDevice::Draw fills one thread-local view per PM4
    // draw: P3h built a fresh one, five vector allocations per draw)
    void Reset() {
        auto a = std::move(vsSets);
        auto b = std::move(vertexBuffers);
        auto c = std::move(fsSets);
        auto d = std::move(fsTextures);
        auto e = std::move(fsTextureHandles);
        *this = Pm4DrawView{};
        a.clear(), b.clear(), c.clear(), d.clear(), e.clear();
        vsSets = std::move(a);
        vertexBuffers = std::move(b);
        fsSets = std::move(c);
        fsTextures = std::move(d);
        fsTextureHandles = std::move(e);
    }
};

void Pm4Draw(const Pm4DrawView& view);

// ---- P3 in-band native draw ----
struct NativeDrawInput {
    std::uint64_t indexAddress = 0;
    std::uint32_t indexCount = 0, instanceCount = 0;
    bool indexed = false, indirect = false;
};
struct NativeHooks {
    std::function<void(std::uint64_t begin, std::uint64_t end, bool write)> noteAccess;  // device access tracker
    // device per-draw duties at the encoder: the occlusion visibility mode of the open bracket (or none) and its
    // counted-draw note, as Draw does; true when the draw counts into a query
    std::function<bool()> beforeEncode;
    std::function<bool()> counting;  // inside an occlusion counting bracket (a draw without stores is then not retired)
    // inside a counting bracket with an occlusion diagnostic on (APS5_OCCLUSION_TRACE / ALWAYS_PASS / CULL_NONE /
    // DEPTH_CLAMP change or trace counted draws on the PM4 path): the native draw falls back
    std::function<bool()> pm4OnlyCounting;
    // ProvisionTargets for a later batch: fills handles / textures, false when it cannot
    std::function<bool(const RenderTargetPlan&, const std::array<std::optional<HostTargetSurface>, 10>&, const std::array<bool, 10>&,
                       std::array<std::uint64_t, 10>&, std::array<MTL::Texture*, 10>&)> provision;
    // P3e: the device's own stage bind (BindStage: bind cache, BindShaderResources: texture-cache Prepare, DCC key
    // state, sampler min-LOD, BDA scan) for the pixel stage, over a program whose descriptor words the recipe rebuilt.
    // False when it threw (the native draw falls back).
    struct StageBinding {
        struct Set {
            MTL::Buffer* buffer = nullptr;
            std::uint64_t offset = 0;
            std::uint32_t index = 0;
        };
        std::vector<Set> sets;
        std::optional<Set> sizeTable;
        std::vector<ResourceUse> uses;
        struct Access {
            std::uint64_t begin, end;
            bool write;
        };
        std::vector<Access> accesses;
        std::vector<std::uint64_t> textureHandles;
        bool stores = false;  // stored images / fault buffer: not a native draw
    };
    std::function<bool(const ShaderRecompiler::RecompileResult&, const ShaderReflection&, std::vector<std::byte>& push, std::uint32_t pushOffset, StageBinding& out)> bindFragment;
};
inline constexpr int PacketShRegisters = 512;  // SH register offsets 0..511 (relative to 0x2c00) a packet hands over
enum class NativeResult : int { NotCandidate = 0, Fallback = 1, Drawn = 2 };
// CP thread, no lock, every draw packet: does the title's RHI have a record of this draw (cheap peek)?
bool Recorded(const NativeDrawInput& in);
// P3e: the context registers (offsets from 0xa000) the fixed-function state is decoded from; the packet loop reads them
// for a recorded draw and hands them over with the SH registers (RhiNativeKeys.hpp kFfRegs).
std::span<const std::uint16_t> FixedFunctionRegisters();
// CP thread, for a recorded draw: the packet's SH registers (PacketShRegisters dwords) and the fixed-function context
// registers (FixedFunctionRegisters() order), before Probe / NativeDraw or the PM4 path.
void SetPacketUserData(const NativeDrawInput& in, const std::uint32_t* sh, const bool* present, const std::uint32_t* ff, const bool* ffPresent);
// GX-RHI-PGM-PICK: the further context registers the pixel-skip decision reads (SPI_SHADER_Z_FORMAT, DB_SHADER_CONTROL),
// in ProgramRegisters() order, handed over right after SetPacketUserData (without them the program signature cannot
// tell a skipped pixel stage, and picks among program variants of such keys need a PM4 draw per state)
std::span<const std::uint16_t> ProgramRegisters();
void SetPacketProgramRegisters(const std::uint32_t* v, const bool* present);
// CP thread, no lock, after SetPacketUserData: Fallback (PM4 path) or Drawn = worth trying NativeDraw.
NativeResult Probe(const NativeDrawInput& in);
// CP thread, caller holds the GPU mutex and has recorded the packet's labels. Drawn: nothing else must run for the packet.
NativeResult NativeDraw(MetalRuntime& r, const NativeDrawInput& in, const NativeHooks& hooks);
// The PM4 path's CP time for a draw NativeDraw answered Fallback (driver packet loop, whole draw()).
void NotePm4ClassNs(std::uint64_t ns);  // (P3e: split by the class of the packet's record: depth-only / pixel-stage)
void NoteNativeNs(std::uint64_t ns);  // the packet loop's whole time for a Drawn draw (lock, labels, NativeDraw)

}  // namespace RhiShadow
}  // namespace AgcDriver::Metal

#endif
