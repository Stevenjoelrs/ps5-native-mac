// libSceVideoOut port (item P-27) against a fake display host and the fake AGC driver (fake_agc_driver.cpp).
// VideoOutDriver is a process singleton with presenter/vblank threads, so the end-to-end cases run in a forked
// child; the child reports failures as exit status 1 with a message on stderr.
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "SceTypes.hpp"
#include "fake_agc_driver.hpp"
#include "guest_fs.hpp"
#include "minitest.hpp"
#include "prx/libSceVideoOut/include/Buffer.hpp"
#include "prx/libSceVideoOut/include/DisplayHost.hpp"
#include "prx/libSceVideoOut/include/Output.hpp"
#include "prx/libc/include/Shutdown.hpp"

namespace {

using rt::display::HostEvent;

class FakeHost final : public rt::display::Host {
public:
    int layer = 0;  // its address is the "CAMetalLayer*"
    std::mutex mutex;
    std::deque<HostEvent> events;
    std::atomic<int> ensures{0}, destroys{0}, icons{0};
    std::atomic<std::uint32_t> lastSourceWidth{0};
    std::string title;
    bool created = false;

    void Ensure(std::uint32_t w, std::uint32_t h) override {
        std::lock_guard lock(mutex);
        created = true;
        lastSourceWidth = w;
        (void)h;
        ++ensures;
    }
    void Destroy() noexcept override {
        std::lock_guard lock(mutex);
        created = false;
        ++destroys;
    }
    void* Context() const override { return const_cast<int*>(&layer); }
    void DrawableSize(std::uint32_t* w, std::uint32_t* h) const override { *w = 2560; *h = 1440; }
    void WindowSize(std::uint32_t* w, std::uint32_t* h) const override { *w = 1280; *h = 720; }
    int RefreshRate() const override { return 120; }
    void SetTitle(const char* utf8) override {
        std::lock_guard lock(mutex);
        title = utf8;
    }
    void SetIcon(std::span<const std::uint8_t>) override { ++icons; }
    bool PollEvent(HostEvent* event) override {
        std::lock_guard lock(mutex);
        if (events.empty()) return false;
        *event = events.front();
        events.pop_front();
        return true;
    }
    void Push(HostEvent event) {
        std::lock_guard lock(mutex);
        events.push_back(event);
    }
    std::string Title() {
        std::lock_guard lock(mutex);
        return title;
    }
};

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "videoout child: expectation failed: %s\n", what);
    std::fflush(stderr);
    _exit(1);
}

template <class F>
bool WaitFor(F condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

int g_pipe = -1;
std::atomic<int> g_keys{0};
std::atomic<int> g_resized{0};
void Listener(const HostEvent& event, void*) {
    if (event.kind == HostEvent::Kind::KeyDown && event.key == 0x04) ++g_keys;  // HID 'a'
    if (event.kind == HostEvent::Kind::Resized) ++g_resized;
}

template <class F>
int RunChild(F fn, std::string* notes) {
    prxtest::EnsureGuestFs();
    int fds[2];
    if (pipe(fds) != 0) std::abort();
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        g_pipe = fds[1];
        fn();
        _exit(98);
    }
    close(fds[1]);
    char buffer[64];
    for (;;) {
        const auto n = read(fds[0], buffer, sizeof(buffer));
        if (n <= 0) break;
        notes->append(buffer, static_cast<std::size_t>(n));
    }
    close(fds[0]);
    int raw = 0;
    waitpid(pid, &raw, 0);
    return WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
}

}  // namespace

TEST(videoout_display_host_registry_and_input_fanout) {
    auto host = std::make_shared<FakeHost>();
    rt::display::SetHost(host);
    std::uint32_t w = 0, h = 0;
    rt::display::HostDrawableSize(host->Context(), &w, &h);
    CHECK(w == 2560 && h == 1440);
    bool threw = false;
    int other = 0;
    try { rt::display::HostDrawableSize(&other, &w, &h); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // a context that is not the registered window
    const int id = rt::display::AddInputListener(&Listener, nullptr);
    HostEvent key;
    key.kind = HostEvent::Kind::KeyDown;
    key.key = 0x04;
    rt::display::DispatchInput(key);
    rt::display::RemoveInputListener(id);
    rt::display::DispatchInput(key);
    CHECK(g_keys.load() == 1);
    g_keys = 0;
}

TEST(videoout_flip_presents_through_the_driver_contract) {
    std::string notes;
    const int status = RunChild([] {
        auto host = std::make_shared<FakeHost>();
        rt::display::SetHost(host);
        rt::display::AddInputListener(&Listener, nullptr);
        prxtest::FakeDriver().onShutdown = [] { if (write(g_pipe, "D", 1) != 1) _exit(3); };

        const int handle = sceVideoOutOpen(255, 0, 0, nullptr);
        Expect(handle == 1, "open returns handle 1");
        {
            auto& log = prxtest::FakeDriver();
            std::lock_guard lock(log.mutex);
            Expect(log.attached.size() == 1, "AttachWindow once at open");
            const auto& a = log.attached[0];
            Expect(a.context == host->Context(), "attach context is the host layer");
            Expect(a.extensions == 0 && a.createSurfaceNull && a.timingNull, "no Vulkan extensions/surface, no timing");
            Expect(a.width == 1920 && a.height == 1080, "attach extent is the default scanout");
            Expect(a.drawableWidth == 2560 && a.drawableHeight == 1440, "getDrawableSize reaches the host");
        }
        Expect(host->ensures.load() >= 1 && host->lastSourceWidth.load() == 1920, "window ensured at open");

        VideoOutBufferAttribute2 attribute{};
        sceVideoOutSetBufferAttribute2(&attribute, 0x8000000022000000ull, 0, 1280, 720, 0, 0, 0);
        void* pixels = std::aligned_alloc(65536, 57 * 65536)  /* >= 1280*720*4, a multiple of the alignment */;
        void* pixels2 = std::aligned_alloc(65536, 57 * 65536)  /* >= 1280*720*4, a multiple of the alignment */;
        VideoOutBuffers buffers[2] = {{pixels, nullptr, {}}, {pixels2, nullptr, {}}};
        Expect(sceVideoOutRegisterBuffers2(handle, 0, 0, buffers, 2, &attribute, 0, nullptr) == 0, "register two buffers");

        Expect(sceVideoOutSubmitFlip(handle, 1, 1, 42) == 0, "submit flip of buffer 1");
        VideoOutFlipStatus flip{};
        Expect(WaitFor([&] { sceVideoOutGetFlipStatus(handle, &flip); return flip.count == 1; }), "flip completes");
        Expect(flip.flipArg == 42 && flip.currentBuffer == 1 && flip.flipPendingNum == 0, "flip status after the flip");
        {
            auto& log = prxtest::FakeDriver();
            std::lock_guard lock(log.mutex);
            Expect(log.presents.size() == 1, "one present");
            const auto& p = log.presents[0];
            Expect(p.buffer && p.address == reinterpret_cast<std::uintptr_t>(pixels2) && p.width == 1280 && p.height == 720, "PresentBuffer with the registered buffer");
            Expect(p.window.context == host->Context() && p.window.width == 1280 && p.window.height == 720 && p.window.timingNull && p.window.createSurfaceNull, "present window fields");
        }
        Expect(host->Title().find("| FPS: ") != std::string::npos, "title carries the frame counter");

        Expect(sceVideoOutSubmitFlip(handle, -1, 1, 7) == 0, "blank flip");
        Expect(WaitFor([&] { sceVideoOutGetFlipStatus(handle, &flip); return flip.count == 2; }), "blank flip completes");
        {
            auto& log = prxtest::FakeDriver();
            std::lock_guard lock(log.mutex);
            Expect(log.presents.size() == 2 && !log.presents[1].buffer && !log.presents[1].opaque, "blank = PresentClear, not opaque");
        }
        Expect(sceVideoOutWaitVblank(handle) == 0, "vblank wait");

        HostEvent resized;
        resized.kind = HostEvent::Kind::Resized;
        host->Push(resized);
        HostEvent key;
        key.kind = HostEvent::Kind::KeyDown;
        key.key = 0x04;
        host->Push(key);
        Expect(WaitFor([] { return g_keys.load() == 1; }), "key event reaches input listeners from the presenter");
        Expect(g_resized.load() == 0, "Resized is not an input event");

        HostEvent quit;
        quit.kind = HostEvent::Kind::Quit;
        host->Push(quit);
        // Quit -> LibcRequestExit(0): the presenter stops, the driver shuts down, the process exits 0. This thread
        // parks in the VideoOut call (ProcessShutdown -> LibcAwaitExit).
        for (;;) sceVideoOutWaitVblank(handle);
    }, &notes);
    CHECK(status == 0);
    CHECK(notes == "D");  // AgcDriverShutdown ran before exit
}

TEST(videoout_invalid_open_argument_fails_loudly) {
    std::string notes;
    const int status = RunChild([] {
        sceVideoOutOpen(255, 7, 0, nullptr);  // unknown bus type: AnyPS5 throws out of the export (P-10)
        _exit(0);
    }, &notes);
    CHECK(status == 128 + SIGABRT);
}
