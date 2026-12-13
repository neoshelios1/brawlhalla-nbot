#pragma once

#include <windows.h>

#include <cstdint>
#include <set>

namespace input {

// Scancode-based SendInput: feeds the Flash/AIR input path better.
bool sendKey(std::uint16_t vk, bool down);
// If useScancode=false, sends via virtual-key code (some game engines
// expect a VK instead of a scancode).
bool sendKeyEx(std::uint16_t vk, bool down, bool useScancode);

// Focus check: does the foreground window belong to this pid?
bool isForeground(DWORD pid);

// Tracks held keys; releases all of them on destruction / releaseAll.
// In a panic case (focus loss, shutdown, toggle off) no key stays stuck down.
class HeldKeys {
public:
    HeldKeys() = default;
    ~HeldKeys();
    HeldKeys(const HeldKeys&) = delete;
    HeldKeys& operator=(const HeldKeys&) = delete;

    bool press(std::uint16_t vk);
    bool release(std::uint16_t vk);
    void releaseAll();
    bool anyHeld() const { return !held_.empty(); }

private:
    std::set<std::uint16_t> held_;
};

// Hotkey reader with edge detection (no window required).
class KeyEdge {
public:
    explicit KeyEdge(int vk) : vk_(vk) {}
    bool pressed();

private:
    int  vk_;
    bool prev_ = false;
};

} // namespace input
