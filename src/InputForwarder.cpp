#include "InputForwarder.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cctype>
#include <sstream>

#include "Log.hpp"

namespace {

InputForwarder* g_forwarder = nullptr;

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

} // namespace

InputForwarder::~InputForwarder() { stop(); }

int InputForwarder::vkFromName(const std::string& raw) {
    const std::string n = upper(raw);
    if (n.size() == 1) {
        const char c = n[0];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
    }
    struct Named { const char* name; int vk; };
    static const Named kNamed[] = {
        {"LEFT", VK_LEFT},     {"RIGHT", VK_RIGHT},   {"UP", VK_UP},         {"DOWN", VK_DOWN},
        {"SPACE", VK_SPACE},   {"ENTER", VK_RETURN},  {"TAB", VK_TAB},       {"ESC", VK_ESCAPE},
        {"BACKSPACE", VK_BACK},{"LSHIFT", VK_LSHIFT}, {"RSHIFT", VK_RSHIFT}, {"LCTRL", VK_LCONTROL},
        {"LBUTTON", VK_LBUTTON}, {"RBUTTON", VK_RBUTTON}, {"MBUTTON", VK_MBUTTON},
        {"XBUTTON1", VK_XBUTTON1}, {"XBUTTON2", VK_XBUTTON2},
    };
    for (const auto& e : kNamed) {
        if (n == e.name) return e.vk;
    }
    return 0;
}

std::uint32_t InputForwarder::targetsFromSpec(const std::string& spec) {
    std::uint32_t t = 0;
    std::stringstream ss(spec);
    std::string part;
    while (std::getline(ss, part, '+')) {
        part.erase(std::remove_if(part.begin(), part.end(),
                                  [](unsigned char c) { return std::isspace(c); }),
                   part.end());
        std::transform(part.begin(), part.end(), part.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (part == "a") t |= T_A;
        else if (part == "b") t |= T_B;
        else if (part == "x") t |= T_X;
        else if (part == "y") t |= T_Y;
        else if (part == "lb") t |= T_LB;
        else if (part == "rb") t |= T_RB;
        else if (part == "lt") t |= T_LT;
        else if (part == "rt") t |= T_RT;
        else if (part == "start") t |= T_START;
        else if (part == "back") t |= T_BACK;
        else if (part == "stick_left") t |= T_SL;
        else if (part == "stick_right") t |= T_SR;
        else if (part == "stick_up") t |= T_SU;
        else if (part == "stick_down") t |= T_SD;
        else if (part == "block" || part == "none") t |= T_BLOCK;
    }
    return t;
}

bool InputForwarder::start(const Config& cfg, DWORD gamePid, GamepadInput* pad,
                           std::string& error) {
    if (started_.load()) return true;

    // Scan the fwd.<KEY> = <target> lines. Since the Config class does not provide a key list,
    // we query the known key names one by one.
    static const char* kKeys[] = {
        "LEFT", "RIGHT", "UP", "DOWN", "SPACE", "ENTER", "TAB", "ESC", "BACKSPACE",
        "LSHIFT", "RSHIFT", "LCTRL", "LBUTTON", "RBUTTON", "MBUTTON", "XBUTTON1", "XBUTTON2",
        "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q",
        "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
    };
    maps_.clear();
    std::fill(std::begin(mappedTargetsByVk_), std::end(mappedTargetsByVk_), 0u);
    for (const char* k : kKeys) {
        const auto spec = cfg.str(std::string("fwd.") + k);
        if (!spec) continue;
        const int vk = vkFromName(k);
        const std::uint32_t t = targetsFromSpec(*spec);
        if (vk <= 0 || vk > 255 || t == 0) {
            LOGW("fwd.%s = '%s' not understood, skipped", k, spec->c_str());
            continue;
        }
        maps_.push_back({vk, t});
        mappedTargetsByVk_[vk] = t;
    }
    if (maps_.empty()) {
        error = "no fwd.* mappings";
        return false;
    }

    gamePid_.store(gamePid);
    pad_ = pad;
    debugLog_ = cfg.boolOr("fwd.debug_log", false);
    g_forwarder = this;
    started_.store(true);
    thread_ = std::thread(&InputForwarder::hookThread, this);

    // Wait for the hooks to be installed.
    for (int i = 0; i < 50 && threadId_.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!hooksOk_.load()) {
        error = "SetWindowsHookEx failed";
        stop();
        return false;
    }
    // A 1 ms pump independent of the main loop: even if a scan or other work slows the main loop
    // down, keys reach the pad without delay.
    pumpStop_.store(false);
    if (pad_ != nullptr) pump_ = std::thread(&InputForwarder::pumpLoop, this);
    LOGI("forwarder ready: %zu keys mapped to the pad (they do not also reach the game while it is in the foreground)",
         maps_.size());
    return true;
}

void InputForwarder::pumpLoop() {
    while (!pumpStop_.load()) {
        apply(*pad_);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void InputForwarder::stop() {
    if (!started_.load()) return;
    pumpStop_.store(true);
    if (pump_.joinable()) pump_.join();
    const DWORD tid = threadId_.load();
    if (tid != 0) ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (thread_.joinable()) thread_.join();
    threadId_.store(0);
    started_.store(false);
    if (g_forwarder == this) g_forwarder = nullptr;
    for (auto& k : keyDown_) k.store(false);
}

void InputForwarder::hookThread() {
    HHOOK kb = ::SetWindowsHookExW(WH_KEYBOARD_LL, &InputForwarder::keyboardProc,
                                   ::GetModuleHandleW(nullptr), 0);
    HHOOK ms = ::SetWindowsHookExW(WH_MOUSE_LL, &InputForwarder::mouseProc,
                                   ::GetModuleHandleW(nullptr), 0);
    hooksOk_.store(kb != nullptr && ms != nullptr);
    // Create this thread's message queue (for PostThreadMessage).
    MSG msg;
    ::PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    threadId_.store(::GetCurrentThreadId());

    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    if (kb) ::UnhookWindowsHookEx(kb);
    if (ms) ::UnhookWindowsHookEx(ms);
}

bool InputForwarder::gameForeground() const {
    const DWORD pid = gamePid_.load();
    if (pid == 0) return false;
    const HWND fg = ::GetForegroundWindow();
    if (!fg) return false;
    DWORD owner = 0;
    ::GetWindowThreadProcessId(fg, &owner);
    return owner == pid;
}

bool InputForwarder::handle(int vk, bool down) {
    if (vk <= 0 || vk > 255) return false;
    seen_.fetch_add(1);
    const std::uint32_t t = mappedTargetsByVk_[vk];
    if (t == 0) return false;  // unmapped key: do not touch
    if (!active_.load() || !gameForeground()) {
        // While inactive or with the game in the background, clear the key state so it does not stay stuck on the pad.
        keyDown_[vk].store(false);
        return false;
    }
    if (down && !keyDown_[vk].load()) {
        pressSeq_[vk].store(++seq_);
        downAt_[vk].store(::GetTickCount64());
    }
    keyDown_[vk].store(down);
    blocked_.fetch_add(1);
    return true;  // do not also let it reach the game
}

LRESULT CALLBACK InputForwarder::keyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && g_forwarder != nullptr) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (down || up) {
            if (g_forwarder->handle(static_cast<int>(k->vkCode), down)) return 1;
        }
    }
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK InputForwarder::mouseProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && g_forwarder != nullptr) {
        int vk = 0;
        bool down = false;
        switch (wParam) {
            case WM_LBUTTONDOWN: vk = VK_LBUTTON; down = true; break;
            case WM_LBUTTONUP:   vk = VK_LBUTTON; break;
            case WM_RBUTTONDOWN: vk = VK_RBUTTON; down = true; break;
            case WM_RBUTTONUP:   vk = VK_RBUTTON; break;
            case WM_MBUTTONDOWN: vk = VK_MBUTTON; down = true; break;
            case WM_MBUTTONUP:   vk = VK_MBUTTON; break;
            case WM_XBUTTONDOWN:
            case WM_XBUTTONUP: {
                const auto* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
                vk = (HIWORD(m->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                down = (wParam == WM_XBUTTONDOWN);
                break;
            }
            default: break;  // movement and wheel: do not touch
        }
        if (vk != 0 && g_forwarder->handle(vk, down)) return 1;
    }
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
}

void InputForwarder::apply(GamepadInput& pad) {
    std::uint32_t held = 0;
    std::uint64_t seqLeft = 0, seqRight = 0, seqUp = 0, seqDown = 0;
    const std::uint64_t nowTick = ::GetTickCount64();
    for (const auto& m : maps_) {
        // Even if released, count it as held for at least minHoldMs_ after the press.
        const bool recent = (nowTick - downAt_[m.vk].load()) < static_cast<std::uint64_t>(minHoldMs_);
        if (!keyDown_[m.vk].load() && !recent) continue;
        held |= m.targets;
        const std::uint64_t s = pressSeq_[m.vk].load();
        if ((m.targets & T_SL) && s > seqLeft) seqLeft = s;
        if ((m.targets & T_SR) && s > seqRight) seqRight = s;
        if ((m.targets & T_SU) && s > seqUp) seqUp = s;
        if ((m.targets & T_SD) && s > seqDown) seqDown = s;
    }

    std::uint16_t buttons = 0;
    if (held & T_A) buttons |= XUSB_A_MASK;
    if (held & T_B) buttons |= XUSB_B_MASK;
    if (held & T_X) buttons |= XUSB_X_MASK;
    if (held & T_Y) buttons |= XUSB_Y_MASK;
    if (held & T_LB) buttons |= XUSB_LB_MASK;
    if (held & T_RB) buttons |= XUSB_RB_MASK;
    if (held & T_START) buttons |= XUSB_START_MASK;
    if (held & T_BACK) buttons |= XUSB_BACK_MASK;
    const std::uint8_t lt = (held & T_LT) ? 255 : 0;
    const std::uint8_t rt = (held & T_RT) ? 255 : 0;

    // SOCD: if opposite directions are held at the same time, the LAST pressed wins.
    std::int16_t lx = 0, ly = 0;
    const bool left = (held & T_SL) != 0, right = (held & T_SR) != 0;
    if (left && right) lx = (seqLeft > seqRight) ? -32767 : 32767;
    else if (left) lx = -32767;
    else if (right) lx = 32767;
    const bool up = (held & T_SU) != 0, down = (held & T_SD) != 0;
    if (up && down) ly = (seqUp > seqDown) ? 32767 : -32767;
    else if (up) ly = 32767;
    else if (down) ly = -32767;

    const std::uint32_t key = (static_cast<std::uint32_t>(buttons) << 16) |
                              (static_cast<std::uint32_t>(lt) << 8) | rt;
    const std::int32_t stick = (static_cast<std::int32_t>(lx) << 16) ^ ly;
    if (key == lastButtonsKey_ && stick == lastStick_) return;
    lastButtonsKey_ = key;
    lastStick_ = stick;
    const bool ok = pad.setUserState(buttons, lt, rt, lx, ly);
    if (debugLog_ || !ok) LOGI("  [fwd] button=0x%04X LT=%u RT=%u stick=(%d,%d) %s", buttons, lt, rt, lx, ly,
         ok ? "" : "SEND FAILED");
}
