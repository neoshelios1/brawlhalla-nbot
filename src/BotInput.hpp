#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "Config.hpp"

// Bot input: SendInput keyboard events only. Every round, the set of "keys that should be held right now"
// is computed and only the difference from the real state is sent; this way no key stays stuck.
namespace bot {

enum class Act : int { Up = 0, Down, Left, Right, Jump, Light, Heavy, Dodge, Throw, Count };
constexpr int kActCount = static_cast<int>(Act::Count);
const char* actName(Act a);

struct KeyMap {
    std::uint16_t vk[kActCount] = {};  // 0 = unassigned / unknown
    std::string source[kActCount];     // where each key came from (config / bhKeybinds.sol)
    std::uint16_t of(Act a) const { return vk[static_cast<int>(a)]; }
    // Missing keys (0), comma-separated; empty if all are present.
    std::string missing() const;
};

// Priority: config bot.key_<name> (VK). If absent, read from bhKeybinds.sol under the name bot.sol_<name>
// (AMF3 "name" + integer). If neither exists it stays 0.
KeyMap loadKeyMap(const Config& cfg, const std::wstring& solPath);

class Pad {
public:
    // The game samples input in 16 ms ticks (#3329); buttons are edge-triggered (#6316):
    // before pressing the same key again, at least one sample must see the key released -> releaseGapMs.
    explicit Pad(const KeyMap& km, double releaseGapMs = 35.0) : km_(km), releaseGapMs_(releaseGapMs) {}
    ~Pad() { releaseAll(); }
    Pad(const Pad&) = delete;
    Pad& operator=(const Pad&) = delete;

    // Horizontal -1 left / 0 / +1 right, vertical -1 down / 0 / +1 up: held down.
    void setDir(int dx, int dy) {
        dx_ = dx;
        dy_ = dy;
    }
    int dirX() const { return dx_; }
    int dirY() const { return dy_; }
    // Hold the key from startMs for holdMs (in addition to holding a direction). If the key was just
    // released, the start is delayed until releaseGapMs elapses.
    void tap(Act a, double startMs, double holdMs);
    // Is this key idle right now (not held, no pending press)?
    bool idle(Act a, double now) const;
    // Release the direction keys for a given time (so a dash does not happen during dodge).
    void suppressDirs(double untilMs) { dirsOffUntil_ = untilMs; }
    // v8.22: force a direction for a given time (directional air dodge: the direction must be held on the tick where the Dodge press is processed).
    // While forcing is active, setDir and suppressDirs have no effect.
    void forceDir(int dx, int dy, double untilMs) {
        fdx_ = dx;
        fdy_ = dy;
        forceUntil_ = untilMs;
    }
    // Sends the desired set. If send=false it only releases (no focus / bot off).
    void tick(double now, bool send);
    void releaseAll();
    bool tapActive(Act a, double now) const;
    std::uint64_t sentEvents() const { return sent_; }
    // v8.58: is this key currently held by our SendInput (excluded from the assist's physical key reading).
    bool sentDown(std::uint16_t vk) const { return down_[vk & 0xFF]; }

private:
    struct Tap {
        Act act;
        double start;
        double until;
    };
    KeyMap km_;
    double releaseGapMs_;
    double releasedAt_[256] = {};
    int dx_ = 0;
    int dy_ = 0;
    double dirsOffUntil_ = -1.0;
    int fdx_ = 0, fdy_ = 0;
    double forceUntil_ = -1.0;
    std::vector<Tap> taps_;
    bool down_[256] = {};
    std::uint64_t sent_ = 0;
};

}  // namespace bot
