#include "DirectionGuard.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

std::atomic<DirectionGuard*> DirectionGuard::self_{nullptr};

DirectionGuard::DirectionGuard() {
    for (auto& p : phys_) p.store(false);
}

DirectionGuard::~DirectionGuard() { stop(); }

bool DirectionGuard::start(const std::vector<std::uint16_t>& vks, std::string& why) {
    stop();
    vks_.clear();
    for (auto& d : isDir_) d = false;
    for (const auto vk : vks) {
        if (vk == 0 || vk > 255) continue;
        isDir_[vk] = true;
        vks_.push_back(vk);
    }
    if (vks_.empty()) {
        why = "no direction keys";
        return false;
    }
    DirectionGuard* expected = nullptr;
    if (!self_.compare_exchange_strong(expected, this)) {
        why = "another DirectionGuard is running";
        return false;
    }
    state_.store(0);
    th_ = std::thread([this] { threadMain(); });
    for (int i = 0; i < 200 && state_.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (state_.load() != 1) {
        why = "SetWindowsHookEx(WH_KEYBOARD_LL) failed";
        stop();
        return false;
    }
    return true;
}

void DirectionGuard::stop() {
    suppress_.store(false);
    if (th_.joinable()) {
        const DWORD tid = tid_.load();
        if (tid != 0) ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
        th_.join();
    }
    ok_.store(false);
    tid_.store(0);
    DirectionGuard* me = this;
    self_.compare_exchange_strong(me, nullptr);
}

void DirectionGuard::threadMain() {
    tid_.store(::GetCurrentThreadId());
    MSG msg;
    ::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // create the message queue
    HHOOK h = ::SetWindowsHookExW(WH_KEYBOARD_LL, &DirectionGuard::hookProc, ::GetModuleHandleW(nullptr), 0);
    if (!h) {
        state_.store(-1);
        return;
    }
    ok_.store(true);
    state_.store(1);
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    ::UnhookWindowsHookEx(h);
    ok_.store(false);
}

LRESULT CALLBACK DirectionGuard::hookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        DirectionGuard* g = self_.load();
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (g != nullptr && k->vkCode < 256 && (k->flags & LLKHF_INJECTED) == 0) {
            const bool down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            g->phys_[k->vkCode].store(down);
            // While suppressing, physical presses of direction keys (including keyboard repeat)
            // do not reach the game; releases pass through.
            if (down && g->suppress_.load() && (g->isDir_[k->vkCode] || (g->full_.load() && g->isExtra_[k->vkCode])))
                return 1;
        }
    }
    return ::CallNextHookEx(nullptr, code, wp, lp);
}

void DirectionGuard::setExtraKeys(const std::vector<std::uint16_t>& vks) {
    for (auto& e : isExtra_) e = false;
    extra_.clear();
    for (const auto vk : vks) {
        if (vk == 0 || vk > 255 || isDir_[vk] || isExtra_[vk]) continue;
        isExtra_[vk] = true;
        extra_.push_back(vk);
    }
}

std::vector<std::uint16_t> DirectionGuard::beginSuppress(bool full) {
    std::vector<std::uint16_t> held;
    if (!ok_.load()) return held;
    full_.store(full);
    suppress_.store(true);
    auto scan = [&](const std::vector<std::uint16_t>& list) {
        for (const auto vk : list) {
            const bool d = phys_[vk].load() || (::GetAsyncKeyState(vk) & 0x8000) != 0;
            if (d) {
                phys_[vk].store(true);
                held.push_back(vk);
            }
        }
    };
    scan(vks_);
    if (full) scan(extra_);
    return held;
}

std::vector<std::uint16_t> DirectionGuard::endSuppress() {
    std::vector<std::uint16_t> still;
    if (!suppress_.exchange(false)) return still;
    const bool full = full_.exchange(false);
    for (const auto vk : vks_) {
        if (phys_[vk].load()) still.push_back(vk);
    }
    if (full) {
        for (const auto vk : extra_) {
            if (phys_[vk].load()) still.push_back(vk);
        }
    }
    return still;
}

namespace keybinds {

std::wstring defaultPath() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = ::GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    return std::wstring(buf) + L"\\BrawlhallaAir\\Local Store\\#SharedObjects\\bhKeybinds.sol";
}

std::vector<std::uint16_t> readDirectionVks(const std::wstring& path, std::string& why) {
    std::vector<std::uint16_t> out;
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        why = "could not open the key binding file";
        return out;
    }
    const std::string b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    static const char* names[] = {"left1", "left2", "right1", "right2", "down1", "down2"};
    int found = 0;
    for (const char* nm : names) {
        const std::size_t len = std::strlen(nm);
        std::string pat;
        pat.push_back(static_cast<char>((len << 1) | 1));  // AMF3 inline string header
        pat += nm;
        pat.push_back('\x04');  // AMF3 integer
        const std::size_t at = b.find(pat);
        if (at == std::string::npos) continue;
        ++found;
        std::size_t p = at + pat.size();
        std::uint32_t v = 0;
        for (int i = 0; i < 4 && p < b.size(); ++i, ++p) {
            const auto c = static_cast<std::uint8_t>(b[p]);
            if (i < 3) {
                v = (v << 7) | (c & 0x7F);
                if ((c & 0x80) == 0) break;
            } else {
                v = (v << 8) | c;
            }
        }
        if (v == 0 || v >= 255) continue;  // unassigned
        out.push_back(static_cast<std::uint16_t>(v));
    }
    if (found == 0) why = "left/right/down keys not found in the file";
    return out;
}

int readBindVk(const std::wstring& path, const std::string& name) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return -2;
    const std::string b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string pat;
    pat.push_back(static_cast<char>((name.size() << 1) | 1));  // AMF3 inline string header
    pat += name;
    pat.push_back('\x04');  // AMF3 integer
    const std::size_t at = b.find(pat);
    if (at == std::string::npos) return -1;
    std::size_t p = at + pat.size();
    std::uint32_t v = 0;
    for (int i = 0; i < 4 && p < b.size(); ++i, ++p) {
        const auto c = static_cast<std::uint8_t>(b[p]);
        if (i < 3) {
            v = (v << 7) | (c & 0x7F);
            if ((c & 0x80) == 0) break;
        } else {
            v = (v << 8) | c;
        }
    }
    if (v == 0 || v >= 255) return 0;  // unassigned
    return static_cast<int>(v);
}

}  // namespace keybinds
