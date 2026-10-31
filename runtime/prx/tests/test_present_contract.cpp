// GX-VIDEOOUT-FLIP contract point (4) on the runtime side (libSceAgcDriver PresentContract): gpuReady exactly once,
// before the call returns, never when the call throws - including for a driver that throws after signalling
// (AnyPS5's Driver::Present: gpuReady, then reportPresents / CheckFailure, gfx note 6296288).
#include <stdexcept>
#include <string>

#include "fake_agc_driver.hpp"
#include "minitest.hpp"
#include "prx/libSceAgcDriver/Execution/include/PresentContract.hpp"

namespace {

struct Ready {
    int calls = 0;
    bool returned = false;  // set by the test after the present call came back
    bool calledAfterReturn = false;
};

void OnReady(void* context) {
    auto& ready = *static_cast<Ready*>(context);
    ++ready.calls;
    if (ready.returned) ready.calledAfterReturn = true;
}

void SetFault(prxtest::PresentFault fault) {
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    log.presentFault = fault;
}

AgcDriver::PresentationWindow Window() {
    AgcDriver::PresentationWindow window{};
    window.width = 1920;
    window.height = 1080;
    return window;
}

template <class F>
std::string Thrown(F f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

}  // namespace

TEST(present_contract_normal_path_signals_once_before_return) {
    SetFault(prxtest::PresentFault::None);
    const auto window = Window();
    AgcDriver::DisplayBuffer buffer{};
    buffer.width = 1920;
    buffer.height = 1080;
    Ready a, b;
    AgcDriver::PresentBufferOnce(window, buffer, &OnReady, &a);
    a.returned = true;
    AgcDriver::PresentClearOnce(window, true, &OnReady, &b);
    b.returned = true;
    CHECK(a.calls == 1 && !a.calledAfterReturn);
    CHECK(b.calls == 1 && !b.calledAfterReturn);
}

TEST(present_contract_driver_throw_after_ready_suppresses_gpu_ready) {
    const auto window = Window();
    AgcDriver::DisplayBuffer buffer{};
    buffer.width = 1920;
    buffer.height = 1080;
    for (auto fault : {prxtest::PresentFault::ThrowAfterReady, prxtest::PresentFault::ThrowBeforeReady}) {
        SetFault(fault);
        Ready a, b;
        CHECK(Thrown([&] { AgcDriver::PresentBufferOnce(window, buffer, &OnReady, &a); }).find("fake driver") != std::string::npos);
        CHECK(Thrown([&] { AgcDriver::PresentClearOnce(window, false, &OnReady, &b); }).find("fake driver") != std::string::npos);
        CHECK(a.calls == 0 && b.calls == 0);  // the call threw: gpuReady must not have run
    }
    SetFault(prxtest::PresentFault::None);
}

TEST(present_contract_driver_signalling_zero_or_twice_is_rejected) {
    const auto window = Window();
    for (auto fault : {prxtest::PresentFault::ReadyTwice, prxtest::PresentFault::NoReady}) {
        SetFault(fault);
        Ready ready;
        const auto what = Thrown([&] { AgcDriver::PresentClearOnce(window, true, &OnReady, &ready); });
        CHECK(what.find("[GX-VIDEOOUT-FLIP]") != std::string::npos);
        CHECK(ready.calls == 0);
    }
    SetFault(prxtest::PresentFault::None);
    CHECK(Thrown([&] { AgcDriver::PresentClearOnce(window, true, nullptr, nullptr); }).find("null gpuReady") != std::string::npos);
}
