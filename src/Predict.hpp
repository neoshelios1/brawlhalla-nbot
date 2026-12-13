#pragma once

#include <cstdint>
#include <vector>

#include "BotWorld.hpp"

// Body path prediction: a simplified port of the game's physics tick (Entity._-F32 #2975) for the bot; same pieces as Chosen's
// prediction (_-v3R._-Q5g #13276) (velocity, friction _-46Q #13278, gravity, fall cap 70/85,
// ground clamping) + stun knockback (_-95 #2992), apex gravity (_-Az #3162), bounce, landing on all segments.
// Constants and verification: research/fizik_tahmin.md, harness research/predict_test/ (not included).
namespace bot {

struct PState {
    // Same units as bot::Body: x/y feet, y down +, vx/vy units/s (= Entity reg * 24).
    double x = 0, y = 0, vx = 0, vy = 0;
    bool grounded = false;
    double stunLeftMs = 0;  // remaining stun timer (46g + D3z - now); 0 = no timer
    int holdX = 0;          // held horizontal direction (-1/0/+1); for the opponent 0 = ballistic (Chosen's assumption)
    bool fastFall = false;  // down held / Entity._-Z1h: fall cap 85, rise is cut off
    // --- optional (defaults behave the same as the definition above) ---
    bool hitstun = false;     // Entity._-B7 (Body::hitstun). Lasts while speed^2 > 2500 even after the timer ends.
    double dodgeLeftMs = 0;   // remaining ms if a dodge is active: no gravity and no friction
    int speedStat = -1;       // legend Speed stat (0..11, HeroTypes.xml); -1 = unknown -> 5
    int weightStat = -1;      // legend Weight stat (0..11); -1 = unknown -> 5 (stun friction)
    double exVx = 0, exVy = 0;  // extra knockback (Entity._-Sp / _-Q1L, units/s); 0 = none or unreadable
    // Pending impulse (Entity._-C2o / _-w1b register, units/s = reg * 24; hareket.md impX +0x038, impY +0x1BC).
    // On the hit tick the engine zeroes the velocity and writes the knockback here; it is added to the velocity on the next tick. If unread,
    // a prediction starting at the hit tick assumes the body is standing still (harness: main source of the stun p90 error).
    double impVx = 0, impVy = 0;
};

struct PathPt {
    double tMs = 0, x = 0, y = 0, vx = 0, vy = 0;
    bool grounded = false;
    bool stunned = false;  // predicted B7 (stunned; longer than the timer if the knockback velocity persists)
};

// 16 ms tick; out[i] = state after tick (i+1) (tMs = 16*(i+1)). out is cleared first.
// If World segments (w.ok) exist: HARD collides from every direction, SOFT only when descending from above; foot point.
// With no segments: the w.stageL..stageR / w.mainY floor; if that is missing too, an infinite floor under the feet if grounded at the start.
void predictPath(const PState& s, const World& w, int ticks, std::vector<PathPt>& out);

// "Input continues" assumption for the opponent: if at the speed limit, that direction is held (holdX); if the fall exceeds 70, fastFall.
// Does not touch it while stunned / dodging. Measurement (fizik_tahmin.md, live_pass.csv): in the air the median improves (304 ms
// 108 -> 84 units) but p90 gets slightly worse (233 -> 244); on the ground it is no better than ballistic. For a free opponent on the ground,
// the old constant velocity + 300 ms cap is still better on the median (137 vs 159).
void inferHeldInput(PState& s);

// HeroTypes.xml (HeroID -> Speed, Weight). false = not in the table.
bool legendStats(std::uint32_t heroId, int& speed, int& weight);

}  // namespace bot
