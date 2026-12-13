#include "GamepadInput.hpp"

#include <windows.h>

#include <ViGEm/Client.h>

#include <algorithm>
#include <cctype>

#include "Log.hpp"

namespace {

struct ButtonName {
    const char* name;
    std::uint16_t mask;
};

// XUSB_BUTTON values (same as XINPUT_GAMEPAD_*).
const ButtonName kButtons[] = {
    {"a", XUSB_GAMEPAD_A},
    {"b", XUSB_GAMEPAD_B},
    {"x", XUSB_GAMEPAD_X},
    {"y", XUSB_GAMEPAD_Y},
    {"lb", XUSB_GAMEPAD_LEFT_SHOULDER},
    {"rb", XUSB_GAMEPAD_RIGHT_SHOULDER},
    {"ls", XUSB_GAMEPAD_LEFT_THUMB},
    {"rs", XUSB_GAMEPAD_RIGHT_THUMB},
    {"start", XUSB_GAMEPAD_START},
    {"back", XUSB_GAMEPAD_BACK},
    {"dup", XUSB_GAMEPAD_DPAD_UP},
    {"ddown", XUSB_GAMEPAD_DPAD_DOWN},
    {"dleft", XUSB_GAMEPAD_DPAD_LEFT},
    {"dright", XUSB_GAMEPAD_DPAD_RIGHT},
};

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

GamepadInput::~GamepadInput() { disconnect(); }

std::uint16_t GamepadInput::buttonFromName(const std::string& name) {
    const std::string l = lower(name);
    for (const auto& b : kButtons) {
        if (l == b.name) return b.mask;
    }
    return 0;
}

const char* GamepadInput::buttonNames() {
    return "a b x y lb rb ls rs start back dup ddown dleft dright";
}

bool GamepadInput::connect(std::string& error) {
    if (target_) return true;

    auto* client = vigem_alloc();
    if (client == nullptr) {
        error = "vigem_alloc failed (memory)";
        return false;
    }
    const auto rc = vigem_connect(client);
    if (!VIGEM_SUCCESS(rc)) {
        vigem_free(client);
        error = "could not connect to the ViGEmBus driver (is it installed?), error 0x" +
                [&] {
                    char buf[16];
                    std::snprintf(buf, sizeof(buf), "%X", static_cast<unsigned>(rc));
                    return std::string(buf);
                }();
        return false;
    }

    auto* pad = vigem_target_x360_alloc();
    if (pad == nullptr) {
        vigem_disconnect(client);
        vigem_free(client);
        error = "vigem_target_x360_alloc failed";
        return false;
    }
    const auto rc2 = vigem_target_add(client, pad);
    if (!VIGEM_SUCCESS(rc2)) {
        vigem_target_free(pad);
        vigem_disconnect(client);
        vigem_free(client);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%X", static_cast<unsigned>(rc2));
        error = std::string("could not add the virtual pad to the system, error 0x") + buf;
        return false;
    }

    client_ = client;
    target_ = pad;
    buttons_ = 0;
    lx_ = ly_ = 0;
    submit();
    LOGI("virtual Xbox 360 pad plugged in (ViGEm)");
    return true;
}

void GamepadInput::disconnect() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (target_ != nullptr && client_ != nullptr) {
        userButtons_ = 0;
        userLt_ = userRt_ = 0;
        userLx_ = userLy_ = 0;
        releaseAll();
        vigem_target_remove(static_cast<PVIGEM_CLIENT>(client_),
                            static_cast<PVIGEM_TARGET>(target_));
        vigem_target_free(static_cast<PVIGEM_TARGET>(target_));
    }
    if (client_ != nullptr) {
        vigem_disconnect(static_cast<PVIGEM_CLIENT>(client_));
        vigem_free(static_cast<PVIGEM_CLIENT>(client_));
    }
    target_ = nullptr;
    client_ = nullptr;
}

bool GamepadInput::submit() {
    if (target_ == nullptr || client_ == nullptr) return false;
    XUSB_REPORT report{};
    report.wButtons = static_cast<USHORT>(buttons_ | userButtons_);
    const bool userStick = (userLx_ != 0 || userLy_ != 0);
    report.sThumbLX = userStick ? userLx_ : lx_;
    report.sThumbLY = userStick ? userLy_ : ly_;
    report.bLeftTrigger = std::max(lt_, userLt_);
    report.bRightTrigger = std::max(rt_, userRt_);
    const auto rc = vigem_target_x360_update(static_cast<PVIGEM_CLIENT>(client_),
                                             static_cast<PVIGEM_TARGET>(target_), report);
    return VIGEM_SUCCESS(rc);
}

bool GamepadInput::setButton(std::uint16_t buttonMask, bool down) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (buttonMask == 0) return false;
    if (down) {
        buttons_ = static_cast<std::uint16_t>(buttons_ | buttonMask);
    } else {
        buttons_ = static_cast<std::uint16_t>(buttons_ & ~buttonMask);
    }
    return submit();
}

bool GamepadInput::releaseAll() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    buttons_ = 0;
    lx_ = ly_ = 0;
    lt_ = rt_ = 0;
    return submit();
}

bool GamepadInput::setUserState(std::uint16_t buttons, std::uint8_t lt, std::uint8_t rt,
                                std::int16_t lx, std::int16_t ly) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    userButtons_ = buttons;
    userLt_ = lt;
    userRt_ = rt;
    userLx_ = lx;
    userLy_ = ly;
    return submit();
}

bool GamepadInput::releaseUser() { return setUserState(0, 0, 0, 0, 0); }

bool GamepadInput::setTrigger(bool right, std::uint8_t value) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (right) {
        rt_ = value;
    } else {
        lt_ = value;
    }
    return submit();
}

bool GamepadInput::setLeftStick(std::int16_t x, std::int16_t y) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    lx_ = x;
    ly_ = y;
    return submit();
}
