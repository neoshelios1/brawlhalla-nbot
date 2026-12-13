#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

class SettingsStore;

// v8.54: shared GUI <-> main loop state. Replaces the old OverlayShared (no monitoring / statistics).
struct GuiShared {
    // GUI -> main loop
    std::atomic<bool> autoDodge{false};          // auto-dodge on? (same as F8)
    std::atomic<double> maxDistance{-1.0};       // < 0 = unlimited
    std::atomic<double> holdMs{80.0};
    std::atomic<std::uint32_t> liveVersion{0};   // incremented when distance / hold time changes
    std::atomic<int> botReq{-1};                 // -1 none, 0 turn off, 1 turn on
    std::atomic<int> espReq{-1};
    std::atomic<int> assistReq{-1};              // v8.55 auto attack
    std::atomic<bool> restartReq{false};
    std::atomic<bool> quitReq{false};
    // main loop -> GUI
    std::atomic<bool> botOn{false};
    std::atomic<bool> botReady{false};
    std::atomic<bool> assistOn{false};
    std::atomic<bool> espOn{false};
    std::atomic<bool> espAvail{false};
    std::atomic<std::uint32_t> gamePid{0};

    struct Status {
        bool attached = false;
        bool focusOk = false;
        bool inputWarn = false;
        std::wstring input;  // input path
        std::wstring keys;   // bot key note
    };
    void setStatus(const Status& s) {
        std::lock_guard<std::mutex> lk(mu_);
        if (seq_ != 0 && s.attached == st_.attached && s.focusOk == st_.focusOk && s.inputWarn == st_.inputWarn &&
            s.input == st_.input && s.keys == st_.keys)
            return;  // unchanged: avoid a needless window redraw
        st_ = s;
        ++seq_;
    }
    Status status(std::uint64_t* seq = nullptr) {
        std::lock_guard<std::mutex> lk(mu_);
        if (seq) *seq = seq_;
        return st_;
    }

private:
    std::mutex mu_;
    Status st_;
    std::uint64_t seq_ = 0;
};

// External control window (Direct2D, own thread). F7 show / hide.
class Gui {
public:
    Gui();
    ~Gui();
    Gui(const Gui&) = delete;
    Gui& operator=(const Gui&) = delete;

    bool start(GuiShared* shared, SettingsStore* store, bool visible, const std::wstring& version);
    void stop();
    void toggle();
    void setVisible(bool show);
    bool visible() const;
    // Waiting for a key binding: the main loop must not process hotkeys (F6/F8/...) meanwhile.
    bool capturing() const;

    // --gui-test: renders every page to PNG (no window / game needed). dir/gui_<n>_<name>.png
    static bool renderTest(GuiShared* shared, SettingsStore* store, const std::wstring& dir, float scale,
                           std::string& err);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};
