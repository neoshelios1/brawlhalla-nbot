#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "Config.hpp"
#include "GamepadInput.hpp"

// Keyboard + mouse -> virtual Xbox 360 pad forwarder.
//
// WHY: Brawlhalla binds player 1 to a single device. Since automatic dodge goes through the virtual
// pad, player 1 must be the pad; the user, however, wants to play with keyboard/mouse.
// The forwarder reads the user's keys with a low-level hook,
// converts them to the pad and (while the game is in the foreground) prevents the same keys from also reaching the game
// so that the game does not switch player 1 back to the keyboard.
//
// Mapping comes from the config (fwd.<KEY> = <target>); the defaults were read on this machine
// from the game's Controls screen (2026-12-02).
class InputForwarder {
public:
    InputForwarder() = default;
    ~InputForwarder();
    InputForwarder(const InputForwarder&) = delete;
    InputForwarder& operator=(const InputForwarder&) = delete;

    // Installs the hooks on a separate thread. gamePid: blocking is done only while this process's
    // window is in the foreground.
    bool start(const Config& cfg, DWORD gamePid, GamepadInput* pad, std::string& error);
    void stop();

    void setGamePid(DWORD pid) { gamePid_.store(pid); }
    void setActive(bool on) { active_.store(on); }
    bool active() const { return active_.load(); }
    std::size_t mappingCount() const { return maps_.size(); }

    // Called every frame in the main loop: builds the pad's user layer from the key state.
    void apply(GamepadInput& pad);

private:
    enum Target : std::uint32_t {
        T_A = 1u << 0, T_B = 1u << 1, T_X = 1u << 2, T_Y = 1u << 3,
        T_LB = 1u << 4, T_RB = 1u << 5, T_LT = 1u << 6, T_RT = 1u << 7,
        T_START = 1u << 8, T_BACK = 1u << 9,
        T_SL = 1u << 10, T_SR = 1u << 11, T_SU = 1u << 12, T_SD = 1u << 13,
        T_BLOCK = 1u << 14,  // unmapped but should not reach the game
    };
    struct Mapping {
        int vk = 0;
        std::uint32_t targets = 0;
    };

    static LRESULT CALLBACK keyboardProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK mouseProc(int code, WPARAM wParam, LPARAM lParam);
    void hookThread();
    bool handle(int vk, bool down);  // true => block the event
    bool gameForeground() const;

    static int vkFromName(const std::string& name);
    static std::uint32_t targetsFromSpec(const std::string& spec);

    std::vector<Mapping> maps_;
    std::uint32_t mappedTargetsByVk_[256] = {};

    std::atomic<bool> keyDown_[256] = {};
    std::atomic<std::uint64_t> pressSeq_[256] = {};
    std::atomic<std::uint64_t> seq_{0};
    std::atomic<DWORD> gamePid_{0};
    std::atomic<bool> active_{true};

    std::thread thread_;
    std::thread pump_;
    std::atomic<bool> pumpStop_{false};
    GamepadInput* pad_ = nullptr;
    void pumpLoop();
    std::atomic<DWORD> threadId_{0};
    std::atomic<bool> hooksOk_{false};
    std::atomic<bool> started_{false};

    // Diagnostics: events the hook saw / blocked. So that fast taps (ms-long presses like
    // computer-use) are not missed, every press is held for at least minHoldMs_.
    std::atomic<std::uint64_t> seen_{0};
    std::atomic<std::uint64_t> blocked_{0};
    std::atomic<std::uint64_t> downAt_[256] = {};
    double minHoldMs_ = 40.0;
    bool debugLog_ = false;

public:
    std::uint64_t seenCount() const { return seen_.load(); }
    std::uint64_t blockedCount() const { return blocked_.load(); }

private:
    std::uint32_t lastButtonsKey_ = 0xFFFFFFFF;
    std::int32_t lastStick_ = 0x7FFFFFFF;
};
