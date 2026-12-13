#include "Input.hpp"

#include "Log.hpp"

namespace input {

namespace {

// Keys that must be sent as extended keys (right-side keys, arrow keys, non-numpad).
bool isExtended(std::uint16_t vk) {
    switch (vk) {
        case VK_RCONTROL:
        case VK_RMENU:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_INSERT:
        case VK_DELETE:
        case VK_NUMLOCK:
        case VK_DIVIDE:
            return true;
        default:
            return false;
    }
}

} // namespace

bool sendKey(std::uint16_t vk, bool down) { return sendKeyEx(vk, down, true); }

bool sendKeyEx(std::uint16_t vk, bool down, bool useScancode) {
    const UINT scan = useScancode ? ::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) : 0u;
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 0;
    in.ki.wScan = static_cast<WORD>(scan);
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (!down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    if (isExtended(vk)) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;

    if (scan == 0) {
        // If there is no scancode mapping, send by VK (last resort).
        in.ki.wScan = 0;
        in.ki.wVk = vk;
        in.ki.dwFlags = down ? 0u : static_cast<DWORD>(KEYEVENTF_KEYUP);
    }

    const UINT sent = ::SendInput(1, &in, sizeof(INPUT));
    if (sent != 1) {
        LOGE("SendInput failed (vk=0x%02X, error %lu)", vk, ::GetLastError());
        return false;
    }
    return true;
}

bool isForeground(DWORD pid) {
    const HWND hwnd = ::GetForegroundWindow();
    if (!hwnd) return false;
    DWORD owner = 0;
    if (::GetWindowThreadProcessId(hwnd, &owner) == 0) return false;
    return owner == pid;
}

HeldKeys::~HeldKeys() { releaseAll(); }

bool HeldKeys::press(std::uint16_t vk) {
    if (!sendKey(vk, true)) return false;
    held_.insert(vk);
    return true;
}

bool HeldKeys::release(std::uint16_t vk) {
    const bool ok = sendKey(vk, false);
    held_.erase(vk);  // drop it from tracking even on failure: retrying would get stuck
    return ok;
}

void HeldKeys::releaseAll() {
    // Iterate over a copy: release() modifies the set.
    const auto copy = held_;
    for (const auto vk : copy) release(vk);
    held_.clear();
}

bool KeyEdge::pressed() {
    const bool down = (::GetAsyncKeyState(vk_) & 0x8000) != 0;
    const bool edge = down && !prev_;
    prev_ = down;
    return edge;
}

} // namespace input
