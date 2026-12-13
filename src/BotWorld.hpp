#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Process.hpp"

// Stage geometry (for the bot). Source: scratchpad bot_re/harita.md (2026-12-03, Small Brawlhaven live; not included).
// Root: Entity+0x518 = game object _-63d. Coordinates: +y down; entity Y is foot level.
namespace bot {

struct Segment {
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;  // x1 <= x2
    std::uint32_t type = 0;                 // 1 HARD, 2 SOFT (one-way), 4 TRIGGER, ...
    double ny = 0;                          // normal y (<0 = upward-facing surface)
    bool walkable() const { return (type & 3u) != 0 && ny < 0.0; }
    bool soft() const { return (type & 2u) != 0; }
    bool dynamic = false;                   // v8.29: from the collision manager's 2nd vector (maps with moving parts)
};

struct World {
    bool ok = false;
    std::uintptr_t level = 0;
    // CameraBounds and kill margins (LevelType *Kill). KO test _-63d._-G43 (#3589):
    // bottom y > camB + killB; sides x < camL - killL / x > camR + killR (+200 if not stunned);
    // top y < camT - killT (only while stunned / on the ground).
    double camL = 0, camT = 0, camR = 0, camB = 0;
    double killL = 0, killR = 0, killT = 0, killB = 0;
    // AI lines (_-Ym): the game's bot switches to recovery when airborne and Y > groundLine,
    // unconditionally if Y >= panicLine.
    bool aiOk = false;
    double groundLine = 0, panicLine = 0, minGroundX = 0, maxGroundX = 0;
    std::vector<Segment> segs;
    int dynSegs = 0;  // v8.29: number of segments read from the memory.off_coll_dynamic vector
    // Derived: leftmost / rightmost walkable surfaces, main floor (longest HARD walkable).
    double stageL = 0, stageR = 0, mainY = 0;
    // v8.34: x range of the main floor (the longest HARD walkable surface at mainY + adjacent HARD walkables at the same height).
    // The "I am below the stage" test uses this (stageL/R covers all walkables, including distant islands).
    double mainL = 0, mainR = 0;
    double dangerL() const { return camL - killL; }
    double dangerR() const { return camR + killR; }
    double dangerB() const { return camB + killB; }
    double dangerT() const { return camT - killT; }
};

class WorldReader {
public:
    WorldReader(const Process& proc, const Config& cfg);
    bool configured() const { return configured_; }
    const std::vector<std::string>& missing() const { return missing_; }
    // game: the game object read from Entity+0x518. Served from cache if the level has not changed.
    bool read(std::uintptr_t game, World& w, std::string& why);

private:
    std::optional<std::uintptr_t> ptr(std::uintptr_t a) const;
    std::optional<double> f64(std::uintptr_t a) const;
    std::optional<std::uint32_t> u32(std::uintptr_t a) const;

    const Process& proc_;
    bool configured_ = false;
    std::vector<std::string> missing_;
    // memory.* (all in the config, with their sources)
    std::uint64_t gameLevel_ = 0, levelBackref_ = 0, levelCamera_ = 0, levelType_ = 0, levelAi_ = 0;
    std::uint64_t ltKillL_ = 0, ltKillR_ = 0, ltKillT_ = 0, ltKillB_ = 0;
    std::uint64_t aiMaxGX_ = 0, aiMinGX_ = 0, aiPanic_ = 0, aiGround_ = 0;
    std::uint64_t gameColl_ = 0, collStatic_ = 0;
    std::uint64_t collDyn_ = 0;  // v8.29 optional; 0 = not set (not read)
    std::uint64_t segType_ = 0, segX1_ = 0, segY1_ = 0, segX2_ = 0, segY2_ = 0, segNormal_ = 0;
    World cache_;
    double cacheAtMs_ = 0;           // v8.29: cache lifetime if there are moving segments
    std::uintptr_t loggedLevel_ = 0;  // map line once per level
    double loggedSig_ = 0;            // v8.35: geometry signature (the level pointer can be reused)
    void readVec(std::uintptr_t vec, bool dyn, World& n) const;
};

}  // namespace bot
