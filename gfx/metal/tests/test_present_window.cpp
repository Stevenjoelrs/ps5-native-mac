// item GX-VIDEOOUT-FLIP / GX-PRESENT-WINDOW: the window libSceVideoOut passes the Metal driver.
// SPDX-License-Identifier: GPL-2.0-only
#include "Common.hpp"
#include "PresentWindow.hpp"
#include "TestMain.hpp"
#include <cstring>
#include <memory>
#include <string>

using namespace AgcDriver;
using namespace AgcDriver::Metal;

namespace {
int fakeLayer;
std::uint32_t drawableW = 2880, drawableH = 1800;
void* fakeContextSeen = nullptr;
void FakeDrawableSize(void* context, std::uint32_t* w, std::uint32_t* h) {
    fakeContextSeen = context;
    *w = drawableW;
    *h = drawableH;
}
void* FakeCreateSurface(void*, void*) { return nullptr; }

// What VideoOut passes (contract (2)): rt::display::Host::Context(), no extensions, no createSurface,
// HostDrawableSize, the 1920x1080 scanout extent, timing nullptr.
PresentationWindow VideoOutWindow() {
    PresentationWindow w{};
    w.context = &fakeLayer;
    w.getDrawableSize = &FakeDrawableSize;
    w.width = 1920;
    w.height = 1080;
    return w;
}

std::string ErrorOf(const PresentationWindow& w, bool main = false) {
    try {
        (void)AdoptPresentationWindow(w, main);
    } catch (const MetalBackendError& e) {
        return e.what();
    }
    return {};
}
}

TEST(present_window_accepts_videoout_values_with_null_timing) {
    const auto adopted = AdoptPresentationWindow(VideoOutWindow(), false);
    CHECK(adopted.context == &fakeLayer);
    CHECK(adopted.createSurface == nullptr);
    CHECK(adopted.timing == nullptr);
    CHECK(adopted.extensions.empty());
    CHECK_EQ(adopted.width, 1920u);
    CHECK_EQ(adopted.height, 1080u);
    std::uint32_t w = 0, h = 0;
    adopted.getDrawableSize(adopted.context, &w, &h);
    CHECK(fakeContextSeen == &fakeLayer);
    CHECK_EQ(w, 2880u);
    CHECK_EQ(h, 1800u);
}

TEST(present_window_copy_outlives_the_videoout_temporary) {
    // AttachWindow receives a temporary: the adopted copy must not alias it.
    auto temporary = std::make_unique<PresentationWindow>(VideoOutWindow());
    const auto adopted = AdoptPresentationWindow(*temporary, false);
    std::memset(static_cast<void*>(temporary.get()), 0xa5, sizeof(PresentationWindow) - sizeof(std::shared_ptr<FrameTiming>));
    temporary.reset();
    CHECK(adopted.context == &fakeLayer);
    CHECK(adopted.getDrawableSize == &FakeDrawableSize);
    CHECK_EQ(adopted.width, 1920u);
}

TEST(present_window_refuses_contract_violations_by_name) {
    auto w = VideoOutWindow();
    w.context = nullptr;
    CHECK(ErrorOf(w).find("[GX-VIDEOOUT-FLIP] PresentationWindow.context") != std::string::npos);
    w = VideoOutWindow();
    w.createSurface = &FakeCreateSurface;
    CHECK(ErrorOf(w).find("createSurface must be null") != std::string::npos);
    w = VideoOutWindow();
    static const char* const ext[] = {"VK_KHR_surface"};
    w.extensions = ext;
    CHECK(ErrorOf(w).find("extensions must be empty") != std::string::npos);
    w = VideoOutWindow();
    w.getDrawableSize = nullptr;
    CHECK(ErrorOf(w).find("getDrawableSize is missing") != std::string::npos);
    w = VideoOutWindow();
    w.height = 0;
    CHECK(ErrorOf(w).find("scanout extent") != std::string::npos);
    CHECK(ErrorOf(VideoOutWindow(), true).find("AttachWindow called on the AppKit main thread") != std::string::npos);
    CHECK(ErrorOf(VideoOutWindow()).empty());
}

TEST(present_window_presenter_thread_rule) {
    RequirePresenterThread(false, "PresentBuffer");
    try {
        RequirePresenterThread(true, "PresentBuffer");
        CHECK(false);
    } catch (const MetalBackendError& e) {
        CHECK(std::string(e.what()).find("[GX-VIDEOOUT-FLIP] PresentBuffer called on the AppKit main thread") != std::string::npos);
    }
}

TEST(present_window_drawable_size_changes_only) {
    LayerDrawableSize size;
    CHECK(!size.Update(0, 0).has_value());  // minimised before the first frame: layer untouched
    auto first = size.Update(2880, 1800);
    CHECK(first.has_value());
    CHECK_EQ(first->first, 2880u);
    CHECK_EQ(first->second, 1800u);
    CHECK(!size.Update(2880, 1800).has_value());  // every flip re-reads the size: no resize, no retire
    CHECK(!size.Update(0, 1800).has_value());     // minimised: keep the last size
    CHECK(!size.Update(2880, 0).has_value());
    CHECK_EQ(size.Width(), 2880u);
    CHECK(!size.Update(2880, 1800).has_value());  // restored to the same size
    auto resized = size.Update(1440, 900);
    CHECK(resized.has_value());
    CHECK_EQ(resized->first, 1440u);
    CHECK_EQ(size.Height(), 900u);
}
