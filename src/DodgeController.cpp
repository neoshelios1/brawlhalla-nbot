#include "DodgeController.hpp"

#include "Log.hpp"

DodgeController::DodgeController(const Config& cfg, input::HeldKeys& keys, GamepadInput* pad,
                                 NativeKeyboard* native)
    : cfg_(cfg), keys_(keys), pad_(pad), native_(native) {
    padName_ = cfg_.str("input.pad_dodge").value_or("rt");
    if (padName_ == "lt" || padName_ == "rt") {
        padIsTrigger_ = true;
        padRightTrigger_ = (padName_ == "rt");
    } else {
        padIsTrigger_ = false;
        padButton_ = GamepadInput::buttonFromName(padName_);
        if (padButton_ == 0) {
            LOGW("input.pad_dodge='%s' not recognized, rt will be used", padName_.c_str());
            padIsTrigger_ = true;
            padRightTrigger_ = true;
            padName_ = "rt";
        }
    }
    dodgeVk_ = static_cast<std::uint16_t>(cfg_.i64Or("input.dodge_vk", VK_LSHIFT));
    if (const auto dir = cfg_.i64("input.direction_vk")) {
        directionVk_ = static_cast<std::uint16_t>(*dir);
    }
    reactionDelayMs_ = cfg_.f64Or("timing.reaction_delay_ms", 0.0);
    holdMs_ = cfg_.f64Or("timing.hold_ms", 40.0);
    cooldownMs_ = cfg_.f64Or("timing.cooldown_ms", 600.0);
    dryRun_ = cfg_.boolOr("safety.dry_run", true);

    if (reactionDelayMs_ < 0.0) reactionDelayMs_ = 0.0;
    if (holdMs_ < 1.0) holdMs_ = 1.0;
    if (cooldownMs_ < 0.0) cooldownMs_ = 0.0;
}

const char* DodgeController::phaseName() const {
    switch (phase_) {
        case Phase::Idle:          return "idle";
        case Phase::ReactionDelay: return "delay";
        case Phase::Holding:       return "hold";
        case Phase::Cooldown:      return "cooldown";
    }
    return "?";
}

void DodgeController::pressKeys() {
    if (dryRun_) return;
    pressMs_ = lg::elapsed_ms();
    usingAs3_ = false;
    if (as3_ != nullptr && as3_->ready()) {
        if (as3_->press()) {
            usingAs3_ = true;
            lastPressAs3_ = true;
            LOGI("  [input] game memory (AS3 _-l11): dodge PRESSED");
            return;
        }
        LOGW("  [input] AS3 write failed (%s), falling back to SendInput", as3_->lastError().c_str());
    }
    lastPressAs3_ = false;
    if (native_ != nullptr) {
        const bool ok = native_->press();
        LOGI("  [input] memory: dodge PRESSED (%s%s)", ok ? "ok" : "ERROR: ",
             ok ? "" : native_->lastError().c_str());
        return;
    }
    if (pad_ != nullptr) {
        const bool ok = padIsTrigger_ ? pad_->setTrigger(padRightTrigger_, 255)
                                      : pad_->setButton(padButton_, true);
        LOGI("  [input] pad %s PRESSED (%s)", padName_.c_str(), ok ? "ok" : "ERROR");
        return;
    }
    // Direction + dodge on the ground = dash (not invulnerable): show the held LEFT/RIGHT/DOWN keys
    // to the game as released first, and swallow physical repeats during this time.
    const bool keepDirs = beforePress_ ? beforePress_() : false;
    suppressed_.clear();
    if (guard_ != nullptr && guard_->running() && !directionVk_ && !keepDirs) {
        suppressed_ = guard_->beginSuppress();
        for (const auto vk : suppressed_) input::sendKey(vk, false);
    }
    if (directionVk_) keys_.press(*directionVk_);
    const bool ok = keys_.press(dodgeVk_);
    if (suppressed_.empty()) {
        LOGI("  [input] vk=0x%02X PRESSED (SendInput %s)", dodgeVk_, ok ? "ok" : "ERROR");
    } else {
        std::string names;
        for (const auto vk : suppressed_) {
            char b[8];
            std::snprintf(b, sizeof(b), "%s0x%02X", names.empty() ? "" : ",", vk);
            names += b;
        }
        LOGI("  [input] vk=0x%02X PRESSED (SendInput %s), direction keys released: %s", dodgeVk_,
             ok ? "ok" : "ERROR", names.c_str());
    }
}

void DodgeController::restoreDirections() {
    if (guard_ == nullptr || !guard_->suppressing()) return;
    const auto still = guard_->endSuppress();
    for (const auto vk : still) input::sendKey(vk, true);
    if (!suppressed_.empty() || !still.empty()) {
        LOGI("  [input] direction keys pressed again: %zu (ones still held)", still.size());
    }
    suppressed_.clear();
}

void DodgeController::releaseKeys() {
    if (dryRun_) return;
    if (usingAs3_) {
        usingAs3_ = false;
        if (as3_ != nullptr) as3_->release();
    } else if (native_ != nullptr) {
        native_->release();
    } else if (pad_ != nullptr) {
        if (padIsTrigger_) {
            pad_->setTrigger(padRightTrigger_, 0);
        } else {
            pad_->setButton(padButton_, false);
        }
    } else {
        keys_.release(dodgeVk_);
        if (directionVk_) keys_.release(*directionVk_);
        restoreDirections();
    }
    if (pressMs_ > 0.0) {
        LOGI("  [input] RELEASED (actual held time %.1f ms)", lg::elapsed_ms() - pressMs_);
        pressMs_ = 0.0;
    }
}

void DodgeController::abort(const char* why) {
    const bool wasActive = phase_ != Phase::Idle;
    keys_.releaseAll();
    restoreDirections();
    if (pad_ != nullptr) pad_->releaseAll();
    if (native_ != nullptr && native_->attached()) native_->release();
    if (as3_ != nullptr && as3_->holding()) as3_->release();
    usingAs3_ = false;
    phase_ = Phase::Idle;
    phaseStart_ = 0.0;
    if (wasActive) LOGW("dodge aborted (%s), keys released", why);
}

bool DodgeController::tick(double now_ms, bool signal, bool allowed) {
    // Permission is re-checked every frame: focus loss or toggle off
    // does not leave a half-finished key stuck down.
    if (!allowed) {
        if (phase_ != Phase::Idle || keys_.anyHeld()) abort("not allowed");
        return false;
    }

    switch (phase_) {
        case Phase::Idle:
            if (signal) {
                if (reactionDelayMs_ > 0.0) {
                    phase_ = Phase::ReactionDelay;
                    phaseStart_ = now_ms;
                } else {
                    pressKeys();
                    phase_ = Phase::Holding;
                    phaseStart_ = now_ms;
                    ++dodgeCount_;
                    if (dryRun_) {
                        LOGI("[DRY-RUN] dodge would have been sent (#%llu)",
                             static_cast<unsigned long long>(dodgeCount_));
                    } else {
                        LOGI("dodge (#%llu)", static_cast<unsigned long long>(dodgeCount_));
                    }
                    return true;
                }
            }
            return false;

        case Phase::ReactionDelay:
            if (now_ms - phaseStart_ >= reactionDelayMs_) {
                pressKeys();
                phase_ = Phase::Holding;
                phaseStart_ = now_ms;
                ++dodgeCount_;
                if (dryRun_) {
                    LOGI("[DRY-RUN] dodge would have been sent (#%llu)",
                         static_cast<unsigned long long>(dodgeCount_));
                } else {
                    LOGI("dodge (#%llu)", static_cast<unsigned long long>(dodgeCount_));
                }
                return true;
            }
            return false;

        case Phase::Holding:
            if (now_ms - phaseStart_ >= holdMs_) {
                releaseKeys();
                phase_ = Phase::Cooldown;
                phaseStart_ = now_ms;
            }
            return false;

        case Phase::Cooldown:
            if (now_ms - phaseStart_ >= cooldownMs_) {
                phase_ = Phase::Idle;
                phaseStart_ = now_ms;
            }
            return false;
    }
    return false;
}
