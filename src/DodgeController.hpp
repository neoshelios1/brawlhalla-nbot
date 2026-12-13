#pragma once

#include <functional>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "As3Input.hpp"
#include "DirectionGuard.hpp"
#include "Config.hpp"
#include "GamepadInput.hpp"
#include "Input.hpp"
#include "NativeKeyboard.hpp"

// Dodge timing state machine.
// All durations come from the config and are NOT CALIBRATED: unless you measure the in-game dodge
// startup/cooldown frame counts and write them in, the values are estimates.
class DodgeController {
public:
    enum class Phase { Idle, ReactionDelay, Holding, Cooldown };

    // If pad != nullptr, dodge is sent through the virtual gamepad.
    // If native != nullptr, dodge is written into MultiKeyboard.dll memory (for a keyboard
    // player; the user's keyboard is not touched).
    DodgeController(const Config& cfg, input::HeldKeys& keys, GamepadInput* pad = nullptr,
                    NativeKeyboard* native = nullptr);

    // allowed: is generating input permitted right now (toggle + focus + target valid).
    // signal: did an attack start this frame.
    // Returns: whether dodge was triggered this frame (for logging).
    bool tick(double now_ms, bool signal, bool allowed);

    // Toggle off / focus loss / exit: everything is released, the phase is reset.
    void abort(const char* why);

    Phase phase() const { return phase_; }
    const char* phaseName() const;
    std::uint16_t dodgeVk() const { return dodgeVk_; }
    bool dryRun() const { return dryRun_; }
    void setHoldMs(double ms) { holdMs_ = (ms < 1.0) ? 1.0 : ms; }
    double holdMs() const { return holdMs_; }
    std::uint64_t dodgeCount() const { return dodgeCount_; }

    // If as3 != nullptr and ready, dodge is written to the game's AS3 input controller;
    // if not ready (while calibration is running) it falls back to keyboard SendInput.
    void setAs3(As3Input* as3) { as3_ = as3; }
    // On the keyboard path, briefly releases the held direction keys while dodge is pressed
    // (direction + dodge on the ground = dash). Off if nullptr.
    void setDirectionGuard(DirectionGuard* g) { guard_ = g; }
    // On the keyboard path, called right before the dodge key is pressed (the bot releases its own direction keys).
    // Returns true: the bot itself is holding the direction keys for this press (directional air dodge), so the direction guard does not release them.
    void setBeforePress(std::function<bool()> f) { beforePress_ = std::move(f); }
    // Which path was used for the last press (for the panel).
    bool lastPressWasAs3() const { return lastPressAs3_; }

private:
    void pressKeys();
    void releaseKeys();
    void restoreDirections();

    const Config& cfg_;
    input::HeldKeys& keys_;
    GamepadInput* pad_ = nullptr;
    NativeKeyboard* native_ = nullptr;
    As3Input* as3_ = nullptr;
    DirectionGuard* guard_ = nullptr;
    std::function<bool()> beforePress_;
    std::vector<std::uint16_t> suppressed_;
    bool usingAs3_ = false;
    bool lastPressAs3_ = false;

    // Gamepad dodge input: trigger (lt/rt) or button mask.
    bool padIsTrigger_ = true;
    bool padRightTrigger_ = true;
    std::uint16_t padButton_ = 0;
    std::string padName_ = "rt";

    std::uint16_t dodgeVk_ = VK_LSHIFT;
    std::optional<std::uint16_t> directionVk_;  // unset => spot dodge
    double reactionDelayMs_ = 0.0;
    double holdMs_ = 40.0;      // NOT CALIBRATED
    double cooldownMs_ = 600.0; // NOT CALIBRATED
    bool   dryRun_ = true;      // default: do not send keys, only log

    Phase  phase_ = Phase::Idle;
    double phaseStart_ = 0.0;
    std::uint64_t dodgeCount_ = 0;
    double pressMs_ = 0.0;
};
