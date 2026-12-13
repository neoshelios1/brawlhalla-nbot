#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Process.hpp"

// Writes directly into the keyboard state inside Brawlhalla's keyboard plugin MultiKeyboard.dll (AIR native extension)
// to "press" dodge.
//
// WHY: The plugin reads the keyboard through WM_INPUT sent to its own hidden window and
// DROPS events with RAWINPUTHEADER.hDevice == 0 (RVA 0x1516: test rbx,rbx / je).
// Since keys injected with SendInput have hDevice 0, the game never sees them
// - this is the source of the "injected K does not work" result measured on this machine.
//
// The plugin keeps one object per physical keyboard. When a real key is pressed,
// the handler (RVA 0x15D4-0x1680) does the following; this class imitates the same writes:
//   down    (+0x20) |= action_mask        (GetDownState(idx,false) returns this)
//   pressed (+0x24) |= action_mask        (GetActionThisFrame reads and clears it)
//   alt     (+0x28) |= alt_mask           (second mapping table, GetDownState(idx,true))
// When the key is released the bit is cleared from down/alt. The action mask is read from the table
// (VK -> mask) the game itself writes with SetInputMapping; it is not made up.
//
// All RVA/offset values are in the config (native.*), with their sources. If the module's PE
// timestamp or size does not match the config, nothing is written.
class NativeKeyboard {
public:
    struct Mapping {
        std::uint32_t vk = 0;
        std::uint32_t mask = 0;
    };
    struct Device {
        std::uintptr_t node = 0;
        std::uintptr_t hDevice = 0;
        std::uintptr_t object = 0;
        bool active = false;
        bool pickMode = false;
        std::uint32_t down = 0;
        std::uint32_t pressed = 0;
        std::uint32_t alt = 0;
        std::vector<Mapping> map;     // +0x30 table
        std::vector<Mapping> altMap;  // +0x70 table
    };

    NativeKeyboard() = default;
    ~NativeKeyboard();
    NativeKeyboard(const NativeKeyboard&) = delete;
    NativeKeyboard& operator=(const NativeKeyboard&) = delete;

    // Reads the config. Returns false if a required key is missing (feature off).
    bool configure(const Config& cfg, std::string& error);

    // Opens a handle with write access, finds the module and verifies the PE signature.
    bool attach(const Process& proc, std::string& error);
    void detach();
    bool attached() const { return handle_ != nullptr; }

    // Re-reads the keyboard objects and mapping tables.
    bool refresh(std::string& error);
    const std::vector<Device>& devices() const { return devices_; }
    bool focusLost() const;

    // Press / release dodge. Target: every keyboard that is active and has the dodge key mapped.
    // false: no target at all or the write failed (reason in lastError()).
    bool press();
    bool release();
    const std::string& lastError() const { return lastError_; }

    std::uint32_t dodgeVk() const { return dodgeVk_; }
    std::uintptr_t moduleBase() const { return base_; }

    // Finds the mask from the mapping on a keyboard (config native.dodge_mask takes priority).
    std::uint32_t maskFor(const Device& d, bool alt) const;

    // Lightweight read (for monitoring): the down/pressed/alt masks of a single object.
    bool readMasks(std::uintptr_t object, std::uint32_t& down, std::uint32_t& pressed,
                   std::uint32_t& alt) const;

private:
    bool readRaw(std::uintptr_t a, void* dst, std::size_t n) const;
    bool writeRaw(std::uintptr_t a, const void* src, std::size_t n) const;
    template <class T>
    bool rd(std::uintptr_t a, T& v) const { return readRaw(a, &v, sizeof(T)); }
    bool readMap(std::uintptr_t listHeadField, std::vector<Mapping>& out) const;
    // Read-modify-write only the bytes the mask touches (narrows the window for clobbering
    // neighboring bits the game changes at the same time).
    bool orBits(std::uintptr_t a, std::uint32_t mask) const;
    bool clearBits(std::uintptr_t a, std::uint32_t mask) const;

    HANDLE handle_ = nullptr;
    std::uintptr_t base_ = 0;
    std::vector<Device> devices_;
    std::string lastError_;

    // Config (native.*)
    std::wstring module_ = L"MultiKeyboard.dll";
    std::uint32_t peTimestamp_ = 0;
    std::uint32_t imageSize_ = 0;
    std::uintptr_t rvaDeviceListHead_ = 0;
    std::uintptr_t rvaFocusLost_ = 0;
    std::uintptr_t offNodeKey_ = 0, offNodeValue_ = 0;
    std::uintptr_t offActive_ = 0, offPickMode_ = 0, offMouseMode_ = 0, offPickedKey_ = 0;
    std::uintptr_t offDown_ = 0, offPressed_ = 0, offAlt_ = 0;
    std::uintptr_t offMapHead_ = 0, offAltMapHead_ = 0;
    std::uintptr_t offMapNodeKey_ = 0, offMapNodeValue_ = 0;
    std::uint32_t mouseModeMask_ = 0;
    std::uint32_t dodgeVk_ = 0;
    std::uint32_t maskOverride_ = 0;  // 0 = read from the table
    bool configured_ = false;

    // which bits were written to which object by press() (release goes to the same place).
    struct Pressed {
        std::uintptr_t object = 0;
        std::uint32_t mask = 0;
        std::uint32_t altMask = 0;
    };
    std::vector<Pressed> held_;
};
