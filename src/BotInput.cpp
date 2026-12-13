#include "BotInput.hpp"

#include <algorithm>
#include <cstdio>

#include "DirectionGuard.hpp"
#include "Input.hpp"
#include "Log.hpp"

namespace bot {

namespace {
const char* kNames[kActCount] = {"up", "down", "left", "right", "jump", "light", "heavy", "dodge", "throw"};
}

const char* actName(Act a) {
    const int i = static_cast<int>(a);
    return (i >= 0 && i < kActCount) ? kNames[i] : "?";
}

std::string KeyMap::missing() const {
    std::string m;
    for (int i = 0; i < kActCount; ++i) {
        if (vk[i] != 0) continue;
        if (!m.empty()) m += ",";
        m += kNames[i];
    }
    return m;
}

KeyMap loadKeyMap(const Config& cfg, const std::wstring& solPath) {
    KeyMap km;
    for (int i = 0; i < kActCount; ++i) {
        const std::string key = std::string("bot.key_") + kNames[i];
        if (const auto v = cfg.u64(key); v && *v > 0 && *v < 255) {
            km.vk[i] = static_cast<std::uint16_t>(*v);
            km.source[i] = key;
            continue;
        }
        const auto sol = cfg.str(std::string("bot.sol_") + kNames[i]);
        if (!sol || sol->empty() || solPath.empty()) continue;
        const int v = keybinds::readBindVk(solPath, *sol);
        if (v > 0) {
            km.vk[i] = static_cast<std::uint16_t>(v);
            km.source[i] = "bhKeybinds.sol:" + *sol;
        } else {
            km.source[i] = "bhKeybinds.sol:" + *sol + (v == 0 ? " unassigned" : v == -1 ? " not found" : " could not open");
        }
    }
    return km;
}

void Pad::tap(Act a, double startMs, double holdMs) {
    for (const auto& t : taps_) {
        if (t.act == a) return;  // this key's press is already queued / in progress
    }
    const std::uint16_t vk = km_.of(a);
    double start = startMs;
    if (vk != 0 && !down_[vk & 0xFF]) start = std::max(start, releasedAt_[vk & 0xFF] + releaseGapMs_);
    taps_.push_back({a, start, start + holdMs});
}

bool Pad::tapActive(Act a, double now) const {
    for (const auto& t : taps_) {
        if (t.act == a && t.start <= now && t.until > now) return true;
    }
    return false;
}

bool Pad::idle(Act a, double now) const {
    for (const auto& t : taps_) {
        if (t.act == a && t.until > now) return false;
    }
    const std::uint16_t vk = km_.of(a);
    return vk == 0 || !down_[vk & 0xFF];
}

void Pad::tick(double now, bool send) {
    bool want[256] = {};
    if (send) {
        const bool dirsOk = now >= dirsOffUntil_;
        auto setAct = [&](Act a) {
            const std::uint16_t vk = km_.of(a);
            if (vk != 0) want[vk & 0xFF] = true;
        };
        const bool forced = now < forceUntil_;
        const int ux = forced ? fdx_ : dx_;
        const int uy = forced ? fdy_ : dy_;
        if (dirsOk || forced) {
            if (ux < 0) setAct(Act::Left);
            if (ux > 0) setAct(Act::Right);
            if (uy > 0) setAct(Act::Up);
            if (uy < 0) setAct(Act::Down);
        }
        for (const auto& t : taps_) {
            if (t.start <= now && t.until > now) setAct(t.act);
        }
    }
    taps_.erase(std::remove_if(taps_.begin(), taps_.end(), [&](const Tap& t) { return t.until <= now; }),
                taps_.end());
    // Releases first, then presses: so that if the direction changes in the same round, two opposite directions do not overlap.
    for (int vk = 1; vk < 256; ++vk) {
        if (down_[vk] && !want[vk]) {
            input::sendKey(static_cast<std::uint16_t>(vk), false);
            down_[vk] = false;
            releasedAt_[vk] = now;
            ++sent_;
        }
    }
    for (int vk = 1; vk < 256; ++vk) {
        if (!down_[vk] && want[vk]) {
            input::sendKey(static_cast<std::uint16_t>(vk), true);
            down_[vk] = true;
            ++sent_;
        }
    }
}

void Pad::releaseAll() {
    taps_.clear();
    dx_ = dy_ = 0;
    for (int vk = 1; vk < 256; ++vk) {
        if (down_[vk]) {
            input::sendKey(static_cast<std::uint16_t>(vk), false);
            down_[vk] = false;
            ++sent_;
        }
    }
}

}  // namespace bot
