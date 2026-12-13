#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "BotWorld.hpp"
#include "Predict.hpp"

// Frame-by-frame hitbox and the engine's collision test (research/hitbox.md, config/bot_hitbox_frames.csv; 2026-12-03).
// Coordinates: x right, y down +, foot level (same as bot::Body).
namespace bot {

// Capsule: the (ax,ay)-(bx,by) segment, radius r. The engine's _-Ig._-u2v #6302 converts a box to a capsule this way.
struct Capsule {
    double ax = 0.0, ay = 0.0, bx = 0.0, by = 0.0, r = 0.0;
};

// Center + radii -> capsule: if rx >= ry, radius ry with a horizontal segment +-(rx-ry) from the center; otherwise radius rx,
// with a vertical segment +-(ry-rx).
Capsule capsuleOf(double cx, double cy, double rx, double ry);

// _-Ig._-k5C #6301: a hit if the segments intersect; otherwise the smallest of the four endpoint -> other segment distances
// <= (ra + rb - shrink). shrink > 0 is the safe side (prediction error margin).
bool capsuleHit(const Capsule& a, const Capsule& b, double shrink = 0.0);

// Signed gap: segment distance - (ra + rb). If <= 0 it gives the same result as capsuleHit(a, b, 0) (hit).
double capsuleGap(const Capsule& a, const Capsule& b);

// DEFAULT hurtbox (hurtboxTypes HurtboxID 1): 145 x 160, bottom end at the feet -> radius 72.5, segment foot-87.5..foot-72.5.
// The power's hurtbox during an attack (depends on the animation frame) was not extracted; DEFAULT is always used.
Capsule hurtCapsule(double footX, double footY);

struct HitFrame {
    int tMs = 0;               // from the attack start tick (same zero as bot_powers.csv first_hit)
    std::uint32_t phase = 0;   // the phase power active on that tick
    double cx = 0.0, cy = 0.0; // relative to the reference foot, facing right; cy = CenterOffsetY - 80
    double rx = 0.0, ry = 0.0; // AoERadiusX / Y
    // Shift of the reference foot relative to the start (standing, no direction key). On a body row, the attacker's foot on that tick;
    // on a projectile row, the foot equivalent of the power's target point tA (tA.x, tA.y + 80), with tA fixed from time tCapMs.
    double ox = 0.0, oy = 0.0;
    double oxRun = 0.0;        // started running (Speed7) with forward held
    int tCapMs = 0;            // the tick at which the reference was taken (body = tMs, projectile = capture moment); tMs in the old table
    // Air projectile with floor variants: valid if the depth of the floor under the feet at attack start is in [hMin, hMax).
    // On band = true rows the landing is modelled in the table (the bot does not apply the landMs cut).
    bool band = false;
    double hMin = 0.0, hMax = 0.0;
    // The banded row's reference y is tied to the floor (after a GroundCheck collision / GroundPound landing): the vertical position
    // comes from the real floor; the initial fall speed is not added.
    bool floorRef = false;
    bool proj() const { return tCapMs != tMs; }
};

class HitboxTable {
public:
    bool load(const std::string& csv, std::string& why);
    // Damaging ticks of the root power (sorted by t). nullptr for powers without a hitbox.
    const std::vector<HitFrame>* frames(std::uint32_t root) const;
    std::size_t size() const { return m_.size(); }
    std::size_t projRoots() const { return projRoots_; }  // roots that have projectile rows
    std::size_t bandRoots() const { return bandRoots_; }  // roots with height bands

private:
    std::unordered_map<std::uint32_t, std::vector<HitFrame>> m_;
    std::size_t projRoots_ = 0, bandRoots_ = 0;
};

// World capsule of the hitbox: the attacker's foot on that tick (footX, footY), facing direction face (+1 right, -1 left).
// When facing left, cx is mirrored and cy is not (#65).
Capsule hitCapsule(const HitFrame& f, double footX, double footY, int face);

// Entry path body table (config/bot_entry_paths.csv SECTION B; research/giris_yollari.md): where the body would be, relative to
// its position at T0, had the attack never started. dx: forward along the path direction +, dy: down +. 16 ms step, 0..800 ms.
struct BodyPt {
    double tMs = 0.0, dx = 0.0, dy = 0.0;
};

class EntryTable {
public:
    bool load(const std::string& csv, std::string& why);
    const std::vector<BodyPt>* get(const std::string& name) const;
    std::size_t size() const { return m_.size(); }

private:
    std::unordered_map<std::string, std::vector<BodyPt>> m_;
};

// Jump path: s0 = the body at T0 (the tick at which the game saw the first press). 1 tick of preparation (ground acceleration on the ground, ballistic in the air),
// then vy = 0 + pending impulse -57 reg (Entity.Jump #3043; same on ground and in the air). out[i].tMs = 16(i+1),
// relative to T0. Verification (scratchpad simtest/jumptest): vertical error 0.00 with bot_entry_paths.csv jump_air/neutral,
// air_jump_air/neutral <= 2 units; with a direction held, horizontal <= 19 units (the game uses 3 ticks of ground acceleration, here 1).
void jumpPath(PState s0, const World& w, int ticks, std::vector<PathPt>& out);

}  // namespace bot
