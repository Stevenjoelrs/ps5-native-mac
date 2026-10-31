// GX-EARLY-RETIRE: the driver half of the early no-effect draw retirement (EarlyRetireDraw.hpp).
//
// The program lookup mirrors, without changing it, AnyPS5 DecodeGraphicsPrograms (Draw/DrawDecode.cpp) for the vertex
// path: the vertex program at SPI_SHADER_PGM_LO/HI 0xc8/0xc9 (binary type 2), the pixel program at 0x008/0x009 (type
// 1), the null pixel program for a null address or a skipped pixel stage. If that drifts, the keys stop matching what
// the full path compiled only in the conservative direction for an unknown key (not retired); a program found under
// another key than the one the full path compiled would be a wrong key, which is why the vertex program with a
// user-data tail continuation (its compiled code depends on user data) is never keyed.
// SPDX-License-Identifier: GPL-2.0-only
#include "EarlyRetireDraw.hpp"

#include "MetalEarlyRetire.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>
#include <span>

namespace AgcDriver::DriverDetail::EarlyRetireDraw {

namespace {

namespace ER = Metal::EarlyRetire;

bool flag(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

struct Counters {
    std::atomic<std::uint64_t> draws{0};          // draw packets evaluated
    std::atomic<std::uint64_t> retired{0};        // retired early
    std::atomic<std::uint64_t> notDirect{0};      // indirect draw packets (never retired early)
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(ER::RegisterVerdict::Count)> registers{};
    std::atomic<std::uint64_t> decodeRefused{0};  // DecodeState or a program lookup threw
    std::atomic<std::uint64_t> targets{0};        // the attachments may be stored (TargetsQuiet)
    std::atomic<std::uint64_t> tail{0};           // vertex program with a user-data tail continuation
    std::atomic<std::uint64_t> unknownPrograms{0};
    std::atomic<std::uint64_t> storingPrograms{0};
    std::atomic<std::uint64_t> learned{0};        // observations learned
    std::atomic<std::uint64_t> missed{0};         // the late rule retired an evaluated draw the early rule kept
    std::atomic<std::uint64_t> agree{0}, disagree{0}, unreached{0}, ambiguous{0};  // APS5_VERIFY_EARLY_RETIRE
    std::atomic<std::int64_t> lastReport{0};
};
Counters& counters() {
    static Counters c;
    return c;
}

ER::ProgramStoreCache& cache() {
    static ER::ProgramStoreCache programs;
    return programs;
}

std::optional<std::uint32_t> value(const Registers& bank, std::uint32_t offset) {
    const auto found = bank.find(offset);
    if (found == bank.end()) return std::nullopt;
    return found->second;
}

ER::DrawRegisters gather(const QueueState& queue) {
    const auto& cx = queue.context;
    ER::DrawRegisters r;
    r.renderControl = value(cx, 0x000);
    r.depthView = value(cx, 0x002);
    r.zInfo = value(cx, 0x010);
    r.stencilInfo = value(cx, 0x011);
    r.targetMask = value(cx, 0x08e);
    r.shaderMask = value(cx, 0x08f);
    r.stencilRefMask = value(cx, 0x10c);
    r.stencilRefMaskBack = value(cx, 0x10d);
    r.depthControl = value(cx, 0x200);
    r.colorControl = value(cx, 0x202);
    r.shaderStages = value(cx, 0x2d5);
    r.streamoutConfig = value(cx, 0x2e5);
    r.streamoutBufferConfig = value(cx, 0x2e6);
    r.primitiveType = value(queue.userConfig, 0x242);
    for (std::uint32_t slot = 0; slot < 8; ++slot) r.colorInfo[slot] = value(cx, 0x31c + slot * 0xfu);
    return r;
}

// DecodeGraphicsPrograms' programAddress: SPI_SHADER_PGM_LO << 8 | HI[7:0] << 40 (absent words read as 0).
std::optional<std::uint64_t> programAddress(const QueueState& queue, std::uint32_t base) {
    const auto low = value(queue.shader, base).value_or(0u);
    const auto high = value(queue.shader, base + 1).value_or(0u);
    if ((high & ~0xffu) != 0) return std::nullopt;  // the full path refuses it
    return (static_cast<std::uint64_t>(low) << 8u) | (static_cast<std::uint64_t>(high) << 40u);
}

// The key of the program the full path compiles for `address`, from the same registry snapshot.
std::optional<ER::ProgramKey> programKey(const ShaderRegistry& registry, std::uint64_t address, std::uint8_t type, bool& tail) {
    const auto snapshot = ProgramSnapshot(registry, address, {type});
    if (snapshot == nullptr || address < snapshot->codeAddress || (address - snapshot->codeAddress) % sizeof(std::uint32_t) != 0) return std::nullopt;
    if (!snapshot->header.empty() && snapshot->type != type) return std::nullopt;
    if (snapshot->header.empty() && snapshot->userDataTailRegister) {
        tail = true;
        return std::nullopt;
    }
    const auto offset = static_cast<std::size_t>((address - snapshot->codeAddress) / sizeof(std::uint32_t));
    if (offset >= snapshot->code.size()) return std::nullopt;
    return ER::ProgramKey{address, ER::CodeHash(std::span<const std::uint32_t>(snapshot->code).subspan(offset))};
}

}  // namespace

bool Enabled() {
    static const bool on = !flag("APS5_NO_EARLY_RETIRE") && ER::LateRuleEnabled() && std::getenv("APS5_DUMP_DRAW_SHADERS") == nullptr && std::getenv("APS5_DUMP_DRAW_SLOT1") == nullptr;
    return on;
}

bool VerifyMode() {
    static const bool on = flag("APS5_VERIFY_EARLY_RETIRE");
    return on;
}

Decision Evaluate(const QueueState& queue, const Submission& submission, std::uint32_t opcode) {
    auto& c = counters();
    c.draws.fetch_add(1, std::memory_order_relaxed);
    Decision decision;
    // Direct draws only (DRAW_INDEX_2, DRAW_INDEX_AUTO, DRAW_INDEX_OFFSET_2): an indirect draw's records are read
    // after their GPU writers and may be several draws; the full path decides those.
    if (opcode != 0x27 && opcode != 0x2d && opcode != 0x35) {
        c.notDirect.fetch_add(1, std::memory_order_relaxed);
        return decision;
    }
    const auto verdict = ER::ClassifyRegisters(gather(queue));
    c.registers[static_cast<std::size_t>(verdict)].fetch_add(1, std::memory_order_relaxed);
    if (verdict != ER::RegisterVerdict::Candidate || submission.shaders == nullptr) return decision;
    try {
        const auto& registry = *submission.shaders;
        // Driver::decodeDraw's state: the exact colour, depth and stencil bindings the device would plan.
        const auto state = Graphics::DecodeState(queue, VertexWorkgroupRequired(queue, registry));
        if (ER::TargetsQuiet(state) != nullptr) {
            c.targets.fetch_add(1, std::memory_order_relaxed);
            return decision;
        }
        bool tail = false;
        const auto vertexAddress = programAddress(queue, 0xc8);
        if (!vertexAddress || *vertexAddress == 0) return decision;
        const auto vertex = programKey(registry, *vertexAddress, 2, tail);
        if (!vertex) {
            if (tail) c.tail.fetch_add(1, std::memory_order_relaxed);
            return decision;
        }
        const auto pixelAddress = programAddress(queue, 0x008);
        if (!pixelAddress) return decision;
        std::optional<ER::ProgramKey> fragment;
        if (*pixelAddress == 0 || Graphics::PixelProgramSkipped(queue)) fragment = ER::ProgramKey{NullPixelProgramAddress(), 0};
        else fragment = programKey(registry, *pixelAddress, 1, tail);
        if (!fragment) return decision;
        decision.vertex = *vertex;
        decision.fragment = *fragment;
    } catch (const std::exception&) {
        c.decodeRefused.fetch_add(1, std::memory_order_relaxed);
        return decision;
    }
    decision.evaluated = true;
    const auto vertexStores = cache().Lookup(decision.vertex);
    const auto fragmentStores = cache().Lookup(decision.fragment);
    decision.retire = vertexStores == ER::StoreKnowledge::NoStores && fragmentStores == ER::StoreKnowledge::NoStores;
    if (!decision.retire) {
        if (vertexStores == ER::StoreKnowledge::MayStore || fragmentStores == ER::StoreKnowledge::MayStore) c.storingPrograms.fetch_add(1, std::memory_order_relaxed);
        else c.unknownPrograms.fetch_add(1, std::memory_order_relaxed);
    }
    return decision;
}

void Observe(const Decision& decision, const ER::LateObservation& late, std::uint64_t submissionSerial, std::size_t cursor) noexcept {
    if (!decision.evaluated) return;
    auto& c = counters();
    if (ER::Learnable(late)) {
        cache().Learn(decision.vertex, late.vertexWrites);
        cache().Learn(decision.fragment, late.fragmentWrites);
        c.learned.fetch_add(1, std::memory_order_relaxed);
        if (late.retired && !decision.retire) c.missed.fetch_add(1, std::memory_order_relaxed);
    }
    if (!decision.retire) return;  // only the early "retire" decisions are verified
    const auto outcome = ER::Verify(late);
    const char* what = nullptr;
    switch (outcome) {
        case ER::VerifyOutcome::Agree: c.agree.fetch_add(1, std::memory_order_relaxed); return;
        case ER::VerifyOutcome::Disagree:
            what = "VERIFY MISMATCH: GX-NOEFFECT-DRAW drew it";
            if (c.disagree.fetch_add(1, std::memory_order_relaxed) >= 32) return;
            break;
        case ER::VerifyOutcome::Unreached:
            what = "verify: the full path left before GX-NOEFFECT-DRAW (dropped, refused or nothing to draw)";
            if (c.unreached.fetch_add(1, std::memory_order_relaxed) >= 8) return;
            break;
        case ER::VerifyOutcome::Ambiguous:
            what = "verify: GX-NOEFFECT-DRAW ran more than once for one packet";
            if (c.ambiguous.fetch_add(1, std::memory_order_relaxed) >= 8) return;
            break;
    }
    std::fprintf(stderr, "[early-retire] %s: submission %llu offset %zu vs 0x%llx/%016llx ps 0x%llx/%016llx late: evaluations %u vertexWrites %d fragmentWrites %d attachmentStores %d\n", what,
                 static_cast<unsigned long long>(submissionSerial), cursor, static_cast<unsigned long long>(decision.vertex.address), static_cast<unsigned long long>(decision.vertex.codeHash),
                 static_cast<unsigned long long>(decision.fragment.address), static_cast<unsigned long long>(decision.fragment.codeHash), late.evaluations, late.vertexWrites ? 1 : 0,
                 late.fragmentWrites ? 1 : 0, late.evaluations != 0 && !late.retired && !late.vertexWrites && !late.fragmentWrites ? 1 : 0);
}

void CountRetired() { counters().retired.fetch_add(1, std::memory_order_relaxed); }

void Report() {
    // GX-TELEMETRY-FREE: called for every draw packet; the 10 s check reads the clock on every 64th call only.
    static thread_local std::uint32_t calls = 0;
    if ((++calls & 63u) != 0) return;
    auto& c = counters();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto previous = c.lastReport.load(std::memory_order_relaxed);
    if (previous == 0) {
        c.lastReport.compare_exchange_strong(previous, now);
        return;
    }
    if (now - previous < 10 || !c.lastReport.compare_exchange_strong(previous, now)) return;
    const auto n = [](const std::atomic<std::uint64_t>& v) { return static_cast<unsigned long long>(v.load(std::memory_order_relaxed)); };
    const auto reg = [&](ER::RegisterVerdict v) { return n(c.registers[static_cast<std::size_t>(v)]); };
    std::fprintf(stderr, "[early-retire] %llu draws%s (of %llu evaluated; registers: candidate %llu, colour %llu, depth %llu, stencil %llu, other %llu; attachments %llu, refused %llu, tail %llu; programs unknown %llu, storing %llu, known %zu, learned %llu, late-only %llu)\n",
                 n(c.retired), VerifyMode() ? " (verify: not retired)" : "", n(c.draws), reg(ER::RegisterVerdict::Candidate), reg(ER::RegisterVerdict::ColorWrites), reg(ER::RegisterVerdict::DepthWrites),
                 reg(ER::RegisterVerdict::StencilWrites),
                 reg(ER::RegisterVerdict::Unknown) + reg(ER::RegisterVerdict::ColorMetadataPass) + reg(ER::RegisterVerdict::DepthMaintenance) + reg(ER::RegisterVerdict::Streamout) + reg(ER::RegisterVerdict::StagePath) + n(c.notDirect),
                 n(c.targets), n(c.decodeRefused), n(c.tail), n(c.unknownPrograms), n(c.storingPrograms), cache().Size(), n(c.learned), n(c.missed));
    if (VerifyMode())
        std::fprintf(stderr, "[early-retire] verify: agree %llu, MISMATCH %llu, unreached %llu, ambiguous %llu\n", n(c.agree), n(c.disagree), n(c.unreached), n(c.ambiguous));
}

}
