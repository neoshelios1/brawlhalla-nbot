#include "NativeKeyboard.hpp"

#include <cstdio>
#include <cstring>

#include "Log.hpp"
#include "Strings.hpp"

namespace {

std::uintptr_t need(const Config& cfg, const char* key, std::vector<std::string>& missing) {
    const auto v = cfg.u64(key);
    if (!v) {
        missing.emplace_back(key);
        return 0;
    }
    return static_cast<std::uintptr_t>(*v);
}

}  // namespace

NativeKeyboard::~NativeKeyboard() { detach(); }

bool NativeKeyboard::configure(const Config& cfg, std::string& error) {
    configured_ = false;
    std::vector<std::string> miss;
    if (const auto m = cfg.str("native.module")) module_ = strs::widen(*m);
    peTimestamp_ = static_cast<std::uint32_t>(need(cfg, "native.pe_timestamp", miss));
    imageSize_ = static_cast<std::uint32_t>(need(cfg, "native.image_size", miss));
    rvaDeviceListHead_ = need(cfg, "native.rva_device_list_head", miss);
    rvaFocusLost_ = need(cfg, "native.rva_focus_lost", miss);
    offNodeKey_ = need(cfg, "native.off_node_key", miss);
    offNodeValue_ = need(cfg, "native.off_node_value", miss);
    offActive_ = need(cfg, "native.off_active", miss);
    offPickMode_ = need(cfg, "native.off_pick_mode", miss);
    offPickedKey_ = need(cfg, "native.off_picked_key", miss);
    offMouseMode_ = need(cfg, "native.off_mouse_mode", miss);
    offDown_ = need(cfg, "native.off_down", miss);
    offPressed_ = need(cfg, "native.off_pressed", miss);
    offAlt_ = need(cfg, "native.off_alt", miss);
    offMapHead_ = need(cfg, "native.off_map_head", miss);
    offAltMapHead_ = need(cfg, "native.off_alt_map_head", miss);
    offMapNodeKey_ = need(cfg, "native.off_map_node_key", miss);
    offMapNodeValue_ = need(cfg, "native.off_map_node_value", miss);
    mouseModeMask_ = static_cast<std::uint32_t>(need(cfg, "native.mouse_mode_mask", miss));
    dodgeVk_ = static_cast<std::uint32_t>(cfg.u64("input.dodge_vk").value_or(0));
    if (dodgeVk_ == 0) miss.emplace_back("input.dodge_vk");
    maskOverride_ = static_cast<std::uint32_t>(cfg.u64("native.dodge_mask").value_or(0));
    if (!miss.empty()) {
        error = "native.* missing:";
        for (const auto& k : miss) error += " " + k;
        return false;
    }
    configured_ = true;
    return true;
}

bool NativeKeyboard::attach(const Process& proc, std::string& error) {
    detach();
    if (!configured_) {
        error = "configure() failed";
        return false;
    }
    ModuleInfo mod;
    if (!proc.findModule(module_, mod)) {
        error = "module not loaded: " + strs::narrow(module_);
        return false;
    }
    handle_ = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ |
                                PROCESS_VM_WRITE | PROCESS_VM_OPERATION,
                            FALSE, proc.pid());
    if (handle_ == nullptr) {
        error = "OpenProcess with write access failed (error " + std::to_string(::GetLastError()) +
                ")";
        return false;
    }
    base_ = mod.base;

    // PE signature: is it the same as the analyzed DLL?
    std::uint32_t lfanew = 0, sig = 0, stamp = 0, sizeOfImage = 0;
    if (!rd(base_ + 0x3C, lfanew) || !rd(base_ + lfanew, sig) || sig != 0x00004550 ||
        !rd(base_ + lfanew + 8, stamp) || !rd(base_ + lfanew + 24 + 56, sizeOfImage)) {
        error = "PE header could not be read";
        detach();
        return false;
    }
    if (stamp != peTimestamp_ || sizeOfImage != imageSize_) {
        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "MultiKeyboard.dll version differs: timestamp 0x%08X (expected 0x%08X), "
                      "size 0x%X (expected 0x%X) - offsets must be re-extracted",
                      stamp, peTimestamp_, sizeOfImage, imageSize_);
        error = buf;
        detach();
        return false;
    }
    return true;
}

void NativeKeyboard::detach() {
    if (handle_ != nullptr) {
        if (!held_.empty()) release();
        ::CloseHandle(handle_);
    }
    handle_ = nullptr;
    base_ = 0;
    devices_.clear();
    held_.clear();
}

bool NativeKeyboard::readRaw(std::uintptr_t a, void* dst, std::size_t n) const {
    if (handle_ == nullptr || a == 0) return false;
    SIZE_T got = 0;
    return ::ReadProcessMemory(handle_, reinterpret_cast<LPCVOID>(a), dst, n, &got) && got == n;
}

bool NativeKeyboard::writeRaw(std::uintptr_t a, const void* src, std::size_t n) const {
    if (handle_ == nullptr || a == 0) return false;
    SIZE_T put = 0;
    return ::WriteProcessMemory(handle_, reinterpret_cast<LPVOID>(a), src, n, &put) && put == n;
}

bool NativeKeyboard::readMap(std::uintptr_t listHeadField, std::vector<Mapping>& out) const {
    out.clear();
    std::uint64_t head = 0;
    if (!rd(listHeadField, head) || head == 0) return false;
    std::uint64_t node = 0;
    if (!rd(head, node)) return false;
    for (int guard = 0; node != head && guard < 512; ++guard) {
        Mapping m{};
        if (!rd(node + offMapNodeKey_, m.vk) || !rd(node + offMapNodeValue_, m.mask)) return false;
        out.push_back(m);
        if (!rd(node, node)) return false;
    }
    return node == head;
}

bool NativeKeyboard::refresh(std::string& error) {
    devices_.clear();
    if (handle_ == nullptr) {
        error = "not attached";
        return false;
    }
    std::uint64_t head = 0;
    if (!rd(base_ + rvaDeviceListHead_, head) || head == 0) {
        error = "device list head could not be read";
        return false;
    }
    std::uint64_t node = 0;
    if (!rd(head, node)) {
        error = "device list could not be read";
        return false;
    }
    for (int guard = 0; node != head && guard < 64; ++guard) {
        Device d{};
        d.node = static_cast<std::uintptr_t>(node);
        std::uint64_t h = 0, obj = 0;
        if (!rd(node + offNodeKey_, h) || !rd(node + offNodeValue_, obj)) break;
        d.hDevice = static_cast<std::uintptr_t>(h);
        d.object = static_cast<std::uintptr_t>(obj);
        if (d.object != 0) {
            std::uint8_t a = 0, p = 0;
            rd(d.object + offActive_, a);
            rd(d.object + offPickMode_, p);
            d.active = a != 0;
            d.pickMode = p != 0;
            rd(d.object + offDown_, d.down);
            rd(d.object + offPressed_, d.pressed);
            rd(d.object + offAlt_, d.alt);
            readMap(d.object + offMapHead_, d.map);
            readMap(d.object + offAltMapHead_, d.altMap);
        }
        devices_.push_back(std::move(d));
        if (!rd(node, node)) break;
    }
    if (devices_.empty()) {
        error = "no keyboard object (the game has not seen keyboard input yet)";
        return false;
    }
    return true;
}

bool NativeKeyboard::readMasks(std::uintptr_t object, std::uint32_t& down,
                               std::uint32_t& pressed, std::uint32_t& alt) const {
    return rd(object + offDown_, down) && rd(object + offPressed_, pressed) &&
           rd(object + offAlt_, alt);
}

bool NativeKeyboard::focusLost() const {
    std::uint8_t b = 0;
    return rd(base_ + rvaFocusLost_, b) && b != 0;
}

std::uint32_t NativeKeyboard::maskFor(const Device& d, bool alt) const {
    if (!alt && maskOverride_ != 0) return maskOverride_;
    for (const auto& m : alt ? d.altMap : d.map) {
        if (m.vk == dodgeVk_) return m.mask;
    }
    return 0;
}

bool NativeKeyboard::orBits(std::uintptr_t a, std::uint32_t mask) const {
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t m = static_cast<std::uint8_t>(mask >> (8 * i));
        if (m == 0) continue;
        std::uint8_t b = 0;
        if (!rd(a + i, b)) return false;
        b = static_cast<std::uint8_t>(b | m);
        if (!writeRaw(a + i, &b, 1)) return false;
    }
    return true;
}

bool NativeKeyboard::clearBits(std::uintptr_t a, std::uint32_t mask) const {
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t m = static_cast<std::uint8_t>(mask >> (8 * i));
        if (m == 0) continue;
        std::uint8_t b = 0;
        if (!rd(a + i, b)) return false;
        b = static_cast<std::uint8_t>(b & ~m);
        if (!writeRaw(a + i, &b, 1)) return false;
    }
    return true;
}

bool NativeKeyboard::press() {
    lastError_.clear();
    if (!held_.empty()) release();
    std::string err;
    if (!refresh(err)) {
        lastError_ = err;
        return false;
    }
    int targets = 0, skippedPick = 0;
    for (const auto& d : devices_) {
        if (!d.active || d.object == 0) continue;
        if (d.pickMode) {
            ++skippedPick;
            continue;
        }
        const std::uint32_t m = maskFor(d, false);
        const std::uint32_t am = maskFor(d, true);
        if (m == 0 && am == 0) continue;
        Pressed p{d.object, m, am};
        bool ok = true;
        // Same order as the real keydown handler: down, pressed, (mouse mode), alt.
        if (m != 0) {
            ok = ok && orBits(d.object + offDown_, m);
            ok = ok && orBits(d.object + offPressed_, m);
            if ((m & mouseModeMask_) != 0) {
                const std::uint8_t zero = 0;
                ok = ok && writeRaw(d.object + offMouseMode_, &zero, 1);
            }
        }
        if (am != 0) {
            ok = ok && orBits(d.object + offAlt_, am);
            const std::uint32_t zero = 0;
            ok = ok && writeRaw(d.object + offPickedKey_, &zero, 4);
        }
        held_.push_back(p);
        if (!ok) {
            lastError_ = "WriteProcessMemory failed (error " + std::to_string(::GetLastError()) +
                         ")";
            return false;
        }
        ++targets;
    }
    if (targets == 0) {
        char buf[120];
        std::snprintf(buf, sizeof(buf), "dodge key (vk 0x%02X) is not mapped on the active keyboard",
                      dodgeVk_);
        lastError_ = skippedPick ? "keyboard is in key-pick mode (controls menu)" : buf;
        return false;
    }
    return true;
}

bool NativeKeyboard::release() {
    bool ok = true;
    // If the user is physically holding the dodge key, do not clear its bit:
    // the plugin clears it anyway when the real keyup arrives.
    const bool userHolding = (::GetAsyncKeyState(static_cast<int>(dodgeVk_)) & 0x8000) != 0;
    if (!userHolding) {
        for (const auto& p : held_) {
            if (p.mask != 0) ok = clearBits(p.object + offDown_, p.mask) && ok;
            if (p.altMask != 0) ok = clearBits(p.object + offAlt_, p.altMask) && ok;
        }
    }
    held_.clear();
    if (!ok) lastError_ = "release write failed";
    return ok;
}
