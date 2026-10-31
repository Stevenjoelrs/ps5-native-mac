// Test-only AGC driver: the driver entry points libSceVideoOut and libSceAgcDriver link against (item GX-VIDEOOUT-FLIP), recording what
// VideoOut hands over. The real definitions are gfx/metal's driver; this file is linked only into prx_tests.
// Flip packets are executed at submission as AnyPS5's packet worker does: Reserve, then GpuReady(nullptr).
#include "fake_agc_driver.hpp"

#include <atomic>
#include <cstring>
#include <map>
#include <stdexcept>

#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"

namespace prxtest {

FakeDriverLog& FakeDriver() {
    static FakeDriverLog log;
    return log;
}

namespace {
std::mutex outputsMutex;
std::map<std::uint32_t, std::shared_ptr<AgcDriver::IVideoOutput>> outputs;

FakeWindow Copy(const AgcDriver::PresentationWindow& window) {
    FakeWindow copy{};
    copy.context = window.context;
    copy.extensions = window.extensions.size();
    copy.createSurfaceNull = window.createSurface == nullptr;
    copy.timingNull = window.timing == nullptr;
    copy.width = window.width;
    copy.height = window.height;
    if (window.getDrawableSize != nullptr) window.getDrawableSize(window.context, &copy.drawableWidth, &copy.drawableHeight);
    return copy;
}
}  // namespace

// The normal path is AnyPS5's (gpuReady once, then return); the faults model a driver that breaks contract (4),
// e.g. AnyPS5's Driver::Present throwing from CheckFailure after it already called gpuReady.
void SignalReady(void (*gpuReady)(void*), void* context) {
    PresentFault fault;
    {
        auto& log = FakeDriver();
        std::lock_guard lock(log.mutex);
        fault = log.presentFault;
    }
    switch (fault) {
        case PresentFault::None: gpuReady(context); return;
        case PresentFault::ThrowBeforeReady: throw std::runtime_error("fake driver: present failed before GPU completion");
        case PresentFault::ThrowAfterReady: gpuReady(context); throw std::runtime_error("fake driver: failure reported after GPU completion");
        case PresentFault::ReadyTwice: gpuReady(context); gpuReady(context); return;
        case PresentFault::NoReady: return;
    }
}

}  // namespace prxtest

using prxtest::FakeDriver;

extern "C" void AgcDriverRegisterVideoOutput_nid_postfix(std::uint32_t handle, const std::shared_ptr<AgcDriver::IVideoOutput>& output) {
    std::lock_guard lock(prxtest::outputsMutex);
    if (!prxtest::outputs.emplace(handle, output).second) throw std::runtime_error("fake driver: output registered twice");
}

extern "C" void AgcDriverUnregisterVideoOutput_nid_postfix(std::uint32_t handle, const std::shared_ptr<AgcDriver::IVideoOutput>& output) {
    std::lock_guard lock(prxtest::outputsMutex);
    const auto it = prxtest::outputs.find(handle);
    if (it == prxtest::outputs.end() || it->second != output) throw std::runtime_error("fake driver: unregister mismatch");
    prxtest::outputs.erase(it);
}

extern "C" void AgcDriverAttachWindow_nid_postfix(const AgcDriver::PresentationWindow& window) {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    log.attached.push_back(prxtest::Copy(window));
}

extern "C" void AgcDriverPresentClear_nid_postfix(const AgcDriver::PresentationWindow& window, bool opaque, void (*gpuReady)(void*), void* context) {
    auto& log = FakeDriver();
    {
        std::lock_guard lock(log.mutex);
        log.presents.push_back({prxtest::Copy(window), false, opaque, 0, 0, 0});
    }
    prxtest::SignalReady(gpuReady, context);
}

extern "C" void AgcDriverPresentBuffer_nid_postfix(const AgcDriver::PresentationWindow& window, const AgcDriver::DisplayBuffer& buffer, void (*gpuReady)(void*), void* context) {
    auto& log = FakeDriver();
    {
        std::lock_guard lock(log.mutex);
        log.presents.push_back({prxtest::Copy(window), true, true, buffer.address, buffer.width, buffer.height});
    }
    prxtest::SignalReady(gpuReady, context);
}

extern "C" void AgcDriverReleaseWindow_nid_postfix(void*) { throw std::runtime_error("fake driver: VideoOut does not release windows"); }
extern "C" void AgcDriverReportFailure_nid_postfix(std::exception_ptr) {}

extern "C" void AgcDriverWaitIdle_nid_postfix() {}
extern "C" void AgcDriverRaiseWorkerThreadPriority_nid_postfix(const char*) {}
extern "C" void AgcDriverShutdown_nid_postfix() {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.shutdowns;
    if (log.onShutdown) log.onShutdown();
}

extern "C" std::size_t AgcDriverDisplayBufferSize_nid_postfix(const AgcDriver::DisplayBuffer& buffer) {
    return static_cast<std::size_t>(buffer.width) * buffer.height * 4;
}

extern "C" void AgcDriverCheckGuestMemory_nid_postfix(const void* pointer, std::size_t bytes, std::size_t alignment, bool) {
    if (pointer == nullptr || bytes == 0 || reinterpret_cast<std::uintptr_t>(pointer) % alignment != 0) throw std::runtime_error("fake driver: bad guest memory");
}

extern "C" void AgcDriverStoreGuestLabel_nid_postfix(std::uint64_t* pointer, std::uint64_t value) {
    std::atomic_ref<std::uint64_t>(*pointer).store(value, std::memory_order_release);
}

// AgcDriver::Submit (the driver's packet processor, gfx side): every submission is recorded; a flip packet on the
// graphics ring is executed as AnyPS5's packet worker does (Reserve, then GpuReady(nullptr)); any other packet is
// only recorded (the fake has no GPU). An unknown flip handle throws, as AnyPS5 Driver::Submit does.
void AgcDriver::Submit(const Packet* packet, std::uint32_t queue) {
    if (packet == nullptr || packet->addr == nullptr || packet->dw_num == 0) throw std::runtime_error("fake driver: empty submission");
    auto& log = FakeDriver();
    {
        std::lock_guard lock(log.mutex);
        log.submissions.push_back({queue, std::vector<std::uint32_t>(packet->addr, packet->addr + packet->dw_num)});
    }
    if (queue != 0 || packet->dw_num != AgcDriver::FlipPacketWords || packet->addr[0] != AgcDriver::FlipPacketHeader) return;
    const std::uint32_t* words = packet->addr;
    std::shared_ptr<AgcDriver::IVideoOutput> output;
    {
        std::lock_guard lock(prxtest::outputsMutex);
        const auto it = prxtest::outputs.find(words[1]);
        if (it == prxtest::outputs.end()) throw std::runtime_error("fake driver: flip for an unregistered video output");
        output = it->second;
    }
    output->WaitForFlipRoom();
    const AgcDriver::FlipInfo info{words[1], static_cast<std::int32_t>(words[2]), words[3], static_cast<std::int64_t>(static_cast<std::uint64_t>(words[4]) | (static_cast<std::uint64_t>(words[5]) << 32))};
    output->Reserve(info)->GpuReady(nullptr);  // contract: VideoOut ignores the timing argument
}

// Shader hooks libSceAgc calls (CreateShader, Fuse*, PrimState, InterpolantMapping): the driver learns shaders and
// resolves their ABI inside a preparation transaction. The fake records the calls.
namespace AgcDriver::DriverDetail {
class ShaderPreparationTransaction {
public:
    bool committed = false;
};
}  // namespace AgcDriver::DriverDetail

extern "C" void AgcDriverRegisterShader_nid_postfix(const Shader* shader) {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    log.registeredShaders.push_back(shader);
}

extern "C" void AgcDriverResolveShaderAbi_nid_postfix(const Shader*, std::span<const ShaderRegister>, std::span<const ShaderRegister>) {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.abiResolutions;
}

extern "C" void AgcDriverResolveGraphicsStagesAbi_nid_postfix(std::span<const Shader* const>, std::span<const ShaderRegister>, std::span<const ShaderRegister>) {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.abiResolutions;
}

extern "C" void AgcDriverResolveGraphicsAbi_nid_postfix(const Shader*, const Shader*, std::uint32_t) {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.abiResolutions;
}

extern "C" AgcDriver::DriverDetail::ShaderPreparationTransaction* AgcDriverBeginShaderPreparation_nid_postfix() {
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.preparationsBegun;
    return new AgcDriver::DriverDetail::ShaderPreparationTransaction();
}

extern "C" void AgcDriverCommitShaderPreparation_nid_postfix(AgcDriver::DriverDetail::ShaderPreparationTransaction* transaction) {
    transaction->committed = true;
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.preparationsCommitted;
}

extern "C" void AgcDriverEndShaderPreparation_nid_postfix(AgcDriver::DriverDetail::ShaderPreparationTransaction* transaction) noexcept {
    delete transaction;
    auto& log = FakeDriver();
    std::lock_guard lock(log.mutex);
    ++log.preparationsEnded;
}
