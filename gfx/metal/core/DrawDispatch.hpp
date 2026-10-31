// Draw dispatch (GX-DRAW-DISPATCH): the API-neutral half of a direct draw on Metal - which Metal draw call
// a guest DRAW_INDEX_AUTO / DRAW_INDEX_2 / DRAW_INDEX_OFFSET_2 becomes, how its index buffer reaches the
// GPU, and which primitives are refused. AnyPS5 behaviour: Pm4.cpp ResolveDraw (rev 7181fe9) resolves the
// three packets into Pm4::DrawParameters (DRAW_INDEX_OFFSET_2's offset already folded into indexAddress,
// GE_INDX_OFFSET as firstVertex), Graphics/src/Draw.cpp prepareDrawInputs/recordDrawCommands records
// vkCmdDraw(count, instances, firstVertex, firstInstance) or vkCmdDrawIndexed(count, instances, 0,
// vertexOffset = firstVertex, firstInstance). This core turns the same parameters plus the draw's DrawPlan
// (core/DrawState) into a Metal call: drawPrimitives(type, vertexStart, vertexCount, instanceCount,
// baseInstance) or drawIndexedPrimitives(type, indexCount, indexType, buffer, offset, instanceCount,
// baseVertex, baseInstance).
// SPDX-License-Identifier: GPL-2.0-only
//
// Index buffers (METAL_DESIGN §6.1): Metal reads 16- and 32-bit indices only, from a 4-byte aligned offset
// (macOS rule; checked conservatively here), and restarts strips at the all-ones index unconditionally.
// 16/32-bit indices whose guest address meets the alignment and need no rewrite are read in place (zero
// copy over the guest window). Everything else is a host index buffer the device stages: 8-bit indices
// widened to 16 bits (the all-ones value 0xff becomes 0xffff only when restart is enabled, so a widened
// buffer never restarts where the guest does not), fans rewritten to lists, strips drawn without restart
// that hold the all-ones index rewritten to lists, lists drawn with restart compacted (AMD drops the
// incomplete primitive), unaligned buffers copied. A non-indexed fan becomes an indexed list over
// 0..count-1 with the draw's first vertex as base vertex.
// Refusals (NotImplemented naming the tracker item, the fail-loudly rule): rect lists GX-RECTLIST, quads
// GX-QUADS, patch lists GX-TESS, geometry/adjacency GX-GS, mesh (NGG) draws GX-DRAW-MESH, indirect draws
// GX-DRAW-INDIRECT (the device expands them with ExpandIndirectDraw first; APS5_NO_DRAW_INDIRECT=1 lets the
// refusal through). Guest requests AnyPS5 refuses too (draw modifiers, bad index sizes) are
// MetalBackendError.
#ifndef ANYPS5_GFX_METAL_CORE_DRAWDISPATCH_HPP
#define ANYPS5_GFX_METAL_CORE_DRAWDISPATCH_HPP

#include "ApiValues.hpp"
#include "DrawState.hpp"
#include "FixedFunction.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

// VGT_PRIMITIVE_TYPE (DI_PT_*) -> the VkPrimitiveTopology AnyPS5's DecodeState gives the draw (State.cpp
// rev 7181fe9: 1-6 native, 7/17 rect list, 9 patch), with Metal's refusals for what it cannot draw: rect
// lists (7, 0x11) GX-RECTLIST, quad lists/strips (0x13, 0x14) GX-QUADS, patches (9) GX-TESS, adjacency
// (0x0a-0x0d) GX-GS. Line loops (0x12), polygons (0x15) and other values are refused as AnyPS5 refuses them
// (MetalBackendError "unsupported primitive type").
std::uint32_t GuestPrimitiveTopology(std::uint32_t primitiveType);

// Pm4::DrawParameters of a direct draw, copied by the device.
struct DrawCallInput {
    bool indexed = false;
    std::uint64_t indexAddress = 0;  // indexed: the first index (DRAW_INDEX_OFFSET_2 offset included)
    std::uint32_t count = 0;         // index count, or vertex count of an auto draw
    std::uint32_t indexSize = 0;     // 1, 2 or 4 (0 for auto draws)
    std::uint32_t instanceCount = 0;
    std::uint32_t firstVertex = 0;   // auto: start vertex; indexed: base vertex (GE_INDX_OFFSET)
    std::uint32_t firstInstance = 0;
    std::uint32_t flags = 0;         // draw modifier bits AnyPS5 checks (indexed: 0; auto: only 0x20)
    bool indirect = false;
};

enum class IndexRewrite : std::uint8_t {
    None,        // in place (guest bytes, zero copy) or not indexed
    Copy,        // guest bytes copied unchanged (offset not 4-byte aligned)
    Widen8,      // 8-bit indices widened to 16 bits
    FanToList,   // triangle fan -> list (32-bit output)
    StripToList, // strip with restart disabled holding the all-ones index -> list (32-bit output)
    CompactList, // list with restart enabled: incomplete primitives before restart indices dropped (32-bit)
};

struct DrawCommandPlan {
    bool nothing = false;                 // zero count or instances: nothing recorded (AnyPS5 inputs.nothing)
    Mtl::PrimitiveType primitive = Mtl::PrimitiveTypeTriangle;
    bool indexedCall = false;             // drawIndexedPrimitives (else drawPrimitives)
    // drawPrimitives
    std::uint32_t vertexStart = 0, vertexCount = 0;
    // drawIndexedPrimitives
    std::int64_t baseVertex = 0;
    std::uint32_t instanceCount = 0, baseInstance = 0;
    // Guest index range the draw reads ([indexAddress, indexAddress + indexBytes)); 0 for auto draws.
    std::uint64_t indexAddress = 0, indexBytes = 0;
    std::uint32_t guestIndexSize = 0, guestIndexCount = 0;
    bool restart = false;                 // restart semantics of the guest draw (indexed + enabled)
    // In place: index type of the guest buffer. Host: decided by TranslateIndices.
    bool inPlace = false;
    Mtl::IndexType inPlaceType = Mtl::IndexTypeUInt16;
    // Host indices: which rewrite. ScanForAllOnes (`scanAllOnes`) reads the guest indices first and
    // rewrites (StripToList) only when the all-ones index is present; otherwise the draw stays in place
    // (or Copy when unaligned).
    IndexRewrite rewrite = IndexRewrite::None;
    bool scanAllOnes = false;
    bool generatedFan = false;            // non-indexed fan: indices 0..count-1 generated, not read
    std::uint32_t listVertices = 0;       // CompactList: 1, 2 or 3 vertices per primitive
    bool triangles = false;               // StripToList: triangle (else line) strip
    std::uint32_t patchCount = 0;
    std::uint32_t patchControlPoints = 0;
};

// Metal's index-buffer offset alignment (bytes) for in-place reads.
inline constexpr std::uint64_t IndexBufferOffsetAlignment = 4;

// `draw`: the DrawPlan of the same draw (topology, restart work); `restartEnabled`: Graphics::State
// primitiveRestart; `meshPath`: the draw runs through the NGG/mesh path (refused). Throws as described in
// the header comment.
DrawCommandPlan PlanDrawCommand(const DrawCallInput& call, const DrawPlan& draw, bool restartEnabled, bool meshPath);

// Host index buffer of a draw. `bytes` are tightly packed `type` indices, `count` of them.
struct HostIndices {
    std::vector<std::byte> bytes;
    Mtl::IndexType type = Mtl::IndexTypeUInt16;
    std::uint32_t count = 0;
};
// Executes the plan's rewrite over the guest index bytes (`guest` = plan.indexBytes bytes read after their
// writers; empty for a generated fan). For a plan with scanAllOnes the result is the StripToList rewrite
// when the all-ones index is present, else nullopt (draw the guest bytes as planned: in place, or a Copy
// when the plan was not in place). Returns nullopt for a plan that needs no host indices.
std::optional<HostIndices> TranslateIndices(const DrawCommandPlan& plan, std::span<const std::byte> guest);

// 8-bit -> 16-bit indices; 0xff becomes 0xffff when `restart` (the restart value of an 8-bit buffer), else
// 0x00ff.
std::vector<std::uint16_t> WidenIndices8(std::span<const std::uint8_t> indices, bool restart);

// The highest index a draw fetches (AnyPS5 HighestDrawIndex, extended to 8-bit): restart values skipped when
// `skipRestart`. nullopt when every index is a restart value (or there are none).
std::optional<std::uint32_t> HighestIndex(std::span<const std::byte> indices, std::uint32_t indexSize, bool skipRestart);

// GX-DRAW-INDIRECT: a classic-path (vertex + fragment) indirect draw - DRAW_INDIRECT 0x24, DRAW_INDEX_INDIRECT
// 0x25 and their multi forms 0x2c / 0x38 - expanded on the CPU into one direct draw per record, after the GPU
// writers of the records retired. AnyPS5 behaviour: the driver's ClassifyIndirectDraw (Driver/Draw/
// IndirectDraw.cpp) decides each dimension's rule for the device's GPU path, and Graphics/src/Draw.cpp
// recordDrawCommands draws the records with them: an InPlace dimension takes the record's value (the SGPR the CP
// patches is the one the fetch add folded into the draw), a Constant one the driver's constant (the CP writes
// no SGPR the vertex program reads: the folded user word, plus GE_INDX_OFFSET for an auto draw). Indexed
// records are clamped to INDEX_BUFFER_SIZE as the CP clamps them (first index past it: nothing drawn).
struct IndirectDrawInput {
    bool indexed = false;
    std::uint32_t recordBytes = 16;  // 16 {count, instances, firstVertex, firstInstance}; indexed 20 (+ vertexOffset)
    std::uint32_t stride = 16;       // bytes between records (multi forms), >= recordBytes
    std::uint32_t count = 1;         // the packet's record count (count-indirect: the maximum)
    bool vertexInPlace = false;      // Rule::InPlace (else vertexConstant)
    bool instanceInPlace = false;    // Rule::InPlace (else instanceConstant)
    std::uint32_t vertexConstant = 0;
    std::uint32_t instanceConstant = 0;
    std::uint64_t indexAddress = 0;  // indexed: INDEX_BASE
    std::uint32_t indexCount = 0;    // indexed: INDEX_BUFFER_SIZE (indices)
    std::uint32_t indexSize = 0;     // indexed: 1, 2 or 4
    std::uint32_t flags = 0;         // the packet's draw initiator bits, passed on to every record's draw
};
// One record (Pm4::DrawArguments): `first` is the first vertex (auto) or the first index (indexed);
// vertexOffset exists in the indexed layout only.
struct IndirectRecord {
    std::uint32_t count = 0, instances = 0, first = 0, vertexOffset = 0, firstInstance = 0;
};
// Records drawn: the packet's count, or min(count dword, count) for a count-indirect draw (`countWord`).
std::uint32_t IndirectRecordCount(const IndirectDrawInput& in, std::optional<std::uint32_t> countWord);
// Bytes of the first `records` records: (records - 1) * stride + recordBytes, 0 for none.
std::uint64_t IndirectRangeBytes(const IndirectDrawInput& in, std::uint32_t records);
// Record `record` of `range` (the IndirectRangeBytes bytes read after their writers).
IndirectRecord ReadIndirectRecord(const IndirectDrawInput& in, std::span<const std::byte> range, std::uint32_t record);
// The direct draw of one record with the rules applied (indirect = false), nullopt when it draws nothing.
std::optional<DrawCallInput> ExpandIndirectRecord(const IndirectDrawInput& in, const IndirectRecord& record);
// Every record's direct draw, in record order (records drawing nothing left out).
std::vector<DrawCallInput> ExpandIndirectDraw(const IndirectDrawInput& in, std::span<const std::byte> range, std::uint32_t records);

// GX-DRAW-MESH: group planning of an NGG/mesh draw (AnyPS5 Graphics/Draw.cpp MeshArgumentRulesFor +
// ResolveMeshArguments, ported line for line). `inputPrimitive` is the MeshConfiguration's DI_PT code (1 points,
// 2 lines, 5 fan, 6 strip, else triangles), `primitivesPerGroup` its group size.
struct MeshPlanConfig {
    std::uint32_t inputPrimitive = 4;
    std::uint32_t primitivesPerGroup = 1;
    std::uint32_t InputSize() const { return inputPrimitive == 1 ? 1u : inputPrimitive == 2 ? 2u : 3u; }
    std::uint32_t Step() const { return inputPrimitive == 5 || inputPrimitive == 6 ? 1u : InputSize(); }
};
// One indirect record's fields as the mesh path uses them (a direct draw: {indexCount, instanceCount, 0}).
struct MeshRecord {
    std::uint32_t count = 0;
    std::uint32_t instances = 0;
    std::uint32_t first = 0;
};
// The 20-byte block the recompiled mesh shader reads through MeshDrawPush words 4/5 (AnyPS5 MeshArguments).
struct MeshDrawArgs {
    std::uint32_t groups = 0;
    std::uint32_t instances = 0;
    std::uint32_t layers = 0;
    std::uint32_t indexCount = 0;  // effective index count (clamped to the index buffer)
    std::uint32_t firstIndex = 0;
    bool operator==(const MeshDrawArgs&) const = default;
};
static_assert(sizeof(MeshDrawArgs) == 20);
// `maxGroups` != 0: more groups than that draw nothing (AnyPS5's device limit; the Metal device passes 0 and
// splits with PlanMeshChunk instead).
MeshDrawArgs PlanMeshDraw(const MeshPlanConfig& mesh, std::uint32_t indexCount, const MeshRecord& record, std::uint32_t maxGroups = 0);

// Chunk `chunk` of a draw whose `whole` plan exceeds the mesh grid limit, `groupsPerChunk` groups per chunk
// (>= 1): its own block {groups, instances, layers, remaining indices, first + consumed indices}.
std::uint32_t MeshChunkCount(const MeshDrawArgs& whole, std::uint32_t groupsPerChunk);
MeshDrawArgs PlanMeshChunk(const MeshPlanConfig& mesh, const MeshDrawArgs& whole, std::uint32_t groupsPerChunk, std::uint32_t chunk);

}

#endif
