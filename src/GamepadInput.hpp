#pragma once

#include <cstdint>
#include <mutex>
#include <string>

// XInput button masks (same as XINPUT_GAMEPAD_*). The a/b/x/y/lb/rb values
// were verified on this machine with XInputGetState (probe padcheck).
constexpr std::uint16_t XUSB_START_MASK = 0x0010;
constexpr std::uint16_t XUSB_BACK_MASK = 0x0020;
constexpr std::uint16_t XUSB_LB_MASK = 0x0100;
constexpr std::uint16_t XUSB_RB_MASK = 0x0200;
constexpr std::uint16_t XUSB_A_MASK = 0x1000;
constexpr std::uint16_t XUSB_B_MASK = 0x2000;
constexpr std::uint16_t XUSB_X_MASK = 0x4000;
constexpr std::uint16_t XUSB_Y_MASK = 0x8000;

// Input through a virtual Xbox 360 gamepad.
//
// Two layers: "automatic" (setButton/setTrigger/setLeftStick: dodge and pad
// commands) and "user" (setUserState: keyboard/mouse forwarder). The report
// that is sent is the union of both; one does not erase the other.
//
// WHY: Measured on this machine (2026-12-01) - injected keyboard input
// does not trigger Brawlhalla's dodge. Modifier keys (Shift) never get through,
// and normal keys (K) get through unreliably in the live game. Since the game supports
// XInput natively, the virtual pad is seen as a real device and
// the injected-input problem goes away completely.
//
// The ViGEmBus driver must be installed (github.com/nefarius/ViGEmBus).
class GamepadInput {
public:
    GamepadInput() = default;
    ~GamepadInput();
    GamepadInput(const GamepadInput&) = delete;
    GamepadInput& operator=(const GamepadInput&) = delete;

    // Connects to the driver and plugs the virtual pad into the system.
    bool connect(std::string& error);
    void disconnect();
    bool connected() const { return target_ != nullptr; }

    // XUSB button mask (same values as XINPUT_GAMEPAD_*).
    bool setButton(std::uint16_t buttonMask, bool down);
    bool releaseAll();

    // Triggers (0-255). In Brawlhalla's controller layout, dodge is usually on a trigger.
    bool setTrigger(bool right, std::uint8_t value);

    // Left analog stick (-32768..32767). For directional dodge and movement.
    bool setLeftStick(std::int16_t x, std::int16_t y);

    // User layer (forwarder). Does not touch the automatic layer.
    bool setUserState(std::uint16_t buttons, std::uint8_t lt, std::uint8_t rt, std::int16_t lx,
                      std::int16_t ly);
    bool releaseUser();

    // Name -> XUSB button mask. Returns 0 for an unknown name.
    static std::uint16_t buttonFromName(const std::string& name);
    static const char* buttonNames();

private:
    bool submit();

    // The forwarder writes on its own thread and dodge writes on the main loop: a lock is required.
    std::recursive_mutex mu_;

    void* client_ = nullptr;  // PVIGEM_CLIENT
    void* target_ = nullptr;  // PVIGEM_TARGET
    std::uint16_t buttons_ = 0;
    std::int16_t lx_ = 0, ly_ = 0;
    std::uint8_t lt_ = 0, rt_ = 0;

    // User layer
    std::uint16_t userButtons_ = 0;
    std::uint8_t userLt_ = 0, userRt_ = 0;
    std::int16_t userLx_ = 0, userLy_ = 0;
};
