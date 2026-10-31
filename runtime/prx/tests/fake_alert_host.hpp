// Display host for the dialog tests: records every native alert / text panel request and lets the test press a
// button (or type text) later, from the test thread, the way the Cocoa host's main thread would. Window and
// presentation methods are inert. With `nativeUi = false` it answers ShowAlert/ShowTextInput with false, which
// sends the dialogs down their headless path.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include <string>
#include <vector>

#include "prx/libSceVideoOut/include/DisplayHost.hpp"

namespace dialogtest {

class AlertHost final : public rt::display::Host {
public:
    explicit AlertHost(bool nativeUi = true) : nativeUi_(nativeUi) {}

    void Ensure(std::uint32_t, std::uint32_t) override {}
    void Destroy() noexcept override {}
    void* Context() const override { return nullptr; }
    void DrawableSize(std::uint32_t* w, std::uint32_t* h) const override { *w = 0; *h = 0; }
    void WindowSize(std::uint32_t* w, std::uint32_t* h) const override { *w = 0; *h = 0; }
    int RefreshRate() const override { return 60; }
    void SetTitle(const char*) override {}
    void SetIcon(std::span<const std::uint8_t>) override {}
    bool PollEvent(rt::display::HostEvent*) override { return false; }

    bool ShowAlert(std::uint64_t id, const rt::display::AlertRequest& request, rt::display::AlertDone done) override {
        if (!nativeUi_) return false;
        std::lock_guard lock(mutex_);
        alerts_[id] = Alert{request, std::move(done), 0, {}};
        last_ = id;
        requests.push_back(request);
        return true;
    }
    void UpdateAlert(std::uint64_t id, double progress, const std::string* message) override {
        std::lock_guard lock(mutex_);
        auto it = alerts_.find(id);
        if (it == alerts_.end()) return;
        it->second.progress = progress;
        if (message != nullptr) it->second.message = *message;
    }
    void DismissAlert(std::uint64_t id) override {
        rt::display::AlertDone done;
        {
            std::lock_guard lock(mutex_);
            auto it = alerts_.find(id);
            if (it == alerts_.end()) return;
            done = std::move(it->second.done);
            alerts_.erase(it);
            ++dismissed;
        }
        done(-1);  // the late report every caller must ignore
    }
    bool ShowTextInput(std::uint64_t id, const rt::display::TextInputRequest& request, rt::display::TextInputDone done) override {
        if (!nativeUi_) return false;
        std::unique_lock lock(mutex_);
        if (blockNextTextInput_) {
            textInputEntered_ = true;
            textInputCv_.notify_all();
            textInputCv_.wait(lock, [this] { return !blockNextTextInput_; });
        }
        texts_[id] = std::move(done);
        lastText_ = id;
        textRequests.push_back(request);
        return true;
    }
    void DismissTextInput(std::uint64_t id) override {
        rt::display::TextInputDone done;
        {
            std::lock_guard lock(mutex_);
            auto it = texts_.find(id);
            if (it == texts_.end()) return;
            done = std::move(it->second);
            texts_.erase(it);
            if (deferNextTextInputDismiss_) {
                deferNextTextInputDismiss_ = false;
                deferredTextInputDone_ = std::move(done);
                dismissRequested_ = true;
                dismissCv_.notify_all();
                return;
            }
            ++dismissed;
        }
        done(rt::display::TextInputResult{});
    }

    // Make the next native text panel wait until ReleaseTextInput. These hooks make the Init/Abort

    // registration window deterministic without running any UI or game code.
    void BlockNextTextInput() {
        std::lock_guard lock(mutex_);
        blockNextTextInput_ = true;
        textInputEntered_ = false;
    }
    bool WaitForTextInputEntered() {
        std::unique_lock lock(mutex_);
        return textInputCv_.wait_for(lock, std::chrono::seconds(2), [this] { return textInputEntered_; });
    }
    void ReleaseTextInput() {
        std::lock_guard lock(mutex_);
        blockNextTextInput_ = false;
        textInputCv_.notify_all();
    }

    // Defer the host completion callback after DismissTextInput returns. This models Cocoa's asynchronous
    // main-run-loop cleanup and makes lifecycle races deterministic without opening a native panel.
    void DeferNextTextInputDismiss() {
        std::lock_guard lock(mutex_);
        deferNextTextInputDismiss_ = true;
        dismissRequested_ = false;
        deferredTextInputDone_ = {};
    }
    bool WaitForTextInputDismissRequested() {
        std::unique_lock lock(mutex_);
        return dismissCv_.wait_for(lock, std::chrono::seconds(2), [this] { return dismissRequested_; });
    }
    void CompleteDeferredTextInputDismiss() {
        rt::display::TextInputDone done;
        {
            std::lock_guard lock(mutex_);
            done = std::move(deferredTextInputDone_);
            deferredTextInputDone_ = {};
            dismissRequested_ = false;
            if (done) ++dismissed;
        }
        if (done) done(rt::display::TextInputResult{});
    }

    // The user presses button `index` of the newest open alert. false if none is open.
    bool Press(int index) {
        rt::display::AlertDone done;
        {
            std::lock_guard lock(mutex_);
            auto it = alerts_.find(last_);
            if (it == alerts_.end()) return false;
            done = std::move(it->second.done);
            alerts_.erase(it);
        }
        done(index);
        return true;
    }
    // The user ends the newest text panel.
    bool Type(bool accepted, const std::string& text) {
        rt::display::TextInputDone done;
        {
            std::lock_guard lock(mutex_);
            auto it = texts_.find(lastText_);
            if (it == texts_.end()) return false;
            done = std::move(it->second);
            texts_.erase(it);
        }
        done(rt::display::TextInputResult{accepted, text});
        return true;
    }
    double Progress() {
        std::lock_guard lock(mutex_);
        auto it = alerts_.find(last_);
        return it == alerts_.end() ? -1 : it->second.progress;
    }
    std::string Message() {
        std::lock_guard lock(mutex_);
        auto it = alerts_.find(last_);
        return it == alerts_.end() ? std::string() : it->second.message;
    }
    std::size_t OpenAlerts() {
        std::lock_guard lock(mutex_);
        return alerts_.size();
    }

    std::vector<rt::display::AlertRequest> requests;
    std::vector<rt::display::TextInputRequest> textRequests;
    int dismissed = 0;

private:
    struct Alert {
        rt::display::AlertRequest request;
        rt::display::AlertDone done;
        double progress;
        std::string message;
    };
    bool nativeUi_;
    std::mutex mutex_;
    std::map<std::uint64_t, Alert> alerts_;
    std::map<std::uint64_t, rt::display::TextInputDone> texts_;
    std::condition_variable textInputCv_;
    std::condition_variable dismissCv_;
    bool blockNextTextInput_ = false;
    bool textInputEntered_ = false;
    bool deferNextTextInputDismiss_ = false;
    bool dismissRequested_ = false;
    rt::display::TextInputDone deferredTextInputDone_;
    std::uint64_t last_ = 0;
    std::uint64_t lastText_ = 0;
};

// Installs a fresh host and returns it (the registry keeps it until the next test installs another).
inline std::shared_ptr<AlertHost> Install(bool nativeUi = true) {
    auto host = std::make_shared<AlertHost>(nativeUi);
    rt::display::SetHost(host);
    return host;
}

}  // namespace dialogtest
