#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

// On the ground, pressing the dodge key while a direction key is held makes the game DASH (Entity.Dodge #3116:
// if dir & (LEFT|RIGHT|DOWN) and not _-nU, Dash is called; dash is not invulnerable).
//
// While dodge is pressed, DirectionGuard makes the user's held LEFT/RIGHT/DOWN keys
// appear briefly released to the game:
//   beginSuppress(): returns the held direction keys and starts swallowing
//                    physical presses (including keyboard repeat); the caller
//                    sends key releases for them.
//   endSuppress():   ends swallowing; returns the ones still physically held,
//                    the caller presses them again.
// Physical state is tracked with WH_KEYBOARD_LL (LLKHF_INJECTED events are not counted).
class DirectionGuard {
public:
    DirectionGuard();
    ~DirectionGuard();
    DirectionGuard(const DirectionGuard&) = delete;
    DirectionGuard& operator=(const DirectionGuard&) = delete;

    bool start(const std::vector<std::uint16_t>& vks, std::string& why);
    void stop();
    bool running() const { return ok_.load(); }
    const std::vector<std::uint16_t>& keys() const { return vks_; }

    // v8.62: full = in addition to the direction keys, the setExtraKeys keys (up / jump) are also swallowed (auto attack turn-around).
    std::vector<std::uint16_t> beginSuppress(bool full = false);
    std::vector<std::uint16_t> endSuppress();
    void setExtraKeys(const std::vector<std::uint16_t>& vks);
    const std::vector<std::uint16_t>& extraKeys() const { return extra_; }
    bool suppressing() const { return suppress_.load(); }

private:
    static LRESULT CALLBACK hookProc(int code, WPARAM wp, LPARAM lp);
    void threadMain();

    static std::atomic<DirectionGuard*> self_;
    std::vector<std::uint16_t> vks_;
    bool isDir_[256] = {};
    std::atomic<bool> phys_[256];
    std::atomic<bool> suppress_{false};
    std::atomic<bool> full_{false};
    bool isExtra_[256] = {};
    std::vector<std::uint16_t> extra_;
    std::thread th_;
    std::atomic<DWORD> tid_{0};
    std::atomic<bool> ok_{false};
    std::atomic<int> state_{0};  // 0 not started, 1 ready, -1 error
};

namespace keybinds {

// The game's key binding file (Adobe AIR SharedObject).
std::wstring defaultPath();

// Reads the left1/left2/right1/right2/down1/down2 VK values from bhKeybinds.sol
// (AMF3: name string + 0x04 integer marker + U29). Unassigned (255) and 0 are skipped.
std::vector<std::uint16_t> readDirectionVks(const std::wstring& path, std::string& why);

// Single binding: VK (>0), 0 = unassigned, -1 = name not in the file, -2 = file could not be opened.
int readBindVk(const std::wstring& path, const std::string& name);

}  // namespace keybinds
