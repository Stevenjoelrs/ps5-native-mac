// Test-only AGC driver for libSceVideoOut (see fake_agc_driver.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace prxtest {

struct FakeWindow {
    void* context;
    std::size_t extensions;
    bool createSurfaceNull;
    bool timingNull;
    std::uint32_t width, height;
    std::uint32_t drawableWidth, drawableHeight;  // getDrawableSize(context) at the call
};

struct FakePresent {
    FakeWindow window;
    bool buffer;  // PresentBuffer (true) or PresentClear
    bool opaque;
    std::uint64_t address;
    std::uint32_t width, height;
};

struct FakeSubmission {
    std::uint32_t queue;
    std::vector<std::uint32_t> words;
};

// How the fake's Present* misbehaves (contract (4) tests); None = AnyPS5's normal path.
enum class PresentFault { None, ThrowBeforeReady, ThrowAfterReady, ReadyTwice, NoReady };

struct FakeDriverLog {
    std::mutex mutex;
    std::vector<FakeWindow> attached;
    std::vector<FakePresent> presents;
    std::vector<FakeSubmission> submissions;  // every AgcDriver::Submit, in order
    std::vector<const void*> registeredShaders;  // AgcDriverRegisterShader, in order
    int abiResolutions = 0;                      // AgcDriverResolve*Abi calls
    int preparationsBegun = 0, preparationsCommitted = 0, preparationsEnded = 0;
    PresentFault presentFault = PresentFault::None;
    int shutdowns = 0;
    std::function<void()> onShutdown;
};

FakeDriverLog& FakeDriver();

}  // namespace prxtest
