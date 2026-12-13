#include "BotWorld.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "Log.hpp"

namespace bot {

namespace {

// AIR runtime object layout (this AIR version; verified live in bot_re/harita.md, not included):
//   flash.geom.Rectangle: x +0x20, y +0x28, width +0x30, height +0x38 (double)
//   flash.geom.Point:     x +0x20, y +0x28 (double)
//   Vector.<Object>:      buffer +0x38, length u32 +0x40, atoms at buffer+0x10 (tag 1 = object)
constexpr std::uint64_t kRectX = 0x20, kRectY = 0x28, kRectW = 0x30, kRectH = 0x38;
constexpr std::uint64_t kPointY = 0x28;
constexpr std::uint64_t kVecBacking = 0x38, kVecLength = 0x40, kVecAtoms = 0x10;

const char* kKeys[] = {
    "memory.off_game_level",     "memory.off_level_backref",  "memory.off_level_camera",
    "memory.off_level_type",     "memory.off_level_ai",       "memory.off_lt_kill_left",
    "memory.off_lt_kill_right",  "memory.off_lt_kill_top",    "memory.off_lt_kill_bottom",
    "memory.off_ai_max_ground_x", "memory.off_ai_min_ground_x", "memory.off_ai_panic_line",
    "memory.off_ai_ground_line", "memory.off_game_collision", "memory.off_coll_static",
    "memory.off_seg_type",       "memory.off_seg_x1",         "memory.off_seg_y1",
    "memory.off_seg_x2",         "memory.off_seg_y2",         "memory.off_seg_normal",
};

}  // namespace

WorldReader::WorldReader(const Process& proc, const Config& cfg) : proc_(proc) {
    std::vector<std::string> keys(std::begin(kKeys), std::end(kKeys));
    missing_ = cfg.missing(keys);
    configured_ = missing_.empty();
    if (!configured_) return;
    auto g = [&](const char* k) { return *cfg.u64(k); };
    gameLevel_ = g("memory.off_game_level");
    levelBackref_ = g("memory.off_level_backref");
    levelCamera_ = g("memory.off_level_camera");
    levelType_ = g("memory.off_level_type");
    levelAi_ = g("memory.off_level_ai");
    ltKillL_ = g("memory.off_lt_kill_left");
    ltKillR_ = g("memory.off_lt_kill_right");
    ltKillT_ = g("memory.off_lt_kill_top");
    ltKillB_ = g("memory.off_lt_kill_bottom");
    aiMaxGX_ = g("memory.off_ai_max_ground_x");
    aiMinGX_ = g("memory.off_ai_min_ground_x");
    aiPanic_ = g("memory.off_ai_panic_line");
    aiGround_ = g("memory.off_ai_ground_line");
    gameColl_ = g("memory.off_game_collision");
    collStatic_ = g("memory.off_coll_static");
    segType_ = g("memory.off_seg_type");
    segX1_ = g("memory.off_seg_x1");
    segY1_ = g("memory.off_seg_y1");
    segX2_ = g("memory.off_seg_x2");
    segY2_ = g("memory.off_seg_y2");
    segNormal_ = g("memory.off_seg_normal");
    if (const auto d = cfg.u64("memory.off_coll_dynamic"); d && *d > 0 && *d < 0x1000) collDyn_ = *d;
}

void WorldReader::readVec(std::uintptr_t vecAddr, bool dyn, World& n) const {
    const auto vec = ptr(vecAddr);
    if (!vec) return;
    const auto len = u32(*vec + kVecLength);
    const auto back2 = ptr(*vec + kVecBacking);
    if (!len || !back2 || *len > 4096) return;
    for (std::uint32_t i = 0; i < *len; ++i) {
        const auto at = proc_.read<std::uint64_t>(*back2 + kVecAtoms + 8ull * i);
        if (!at || (*at & 7) != 1) continue;
        const std::uintptr_t s = static_cast<std::uintptr_t>(*at & ~std::uint64_t{7});
        Segment g;
        const auto t = u32(s + segType_);
        const auto x1 = f64(s + segX1_), y1 = f64(s + segY1_), x2 = f64(s + segX2_), y2 = f64(s + segY2_);
        if (!t || !x1 || !y1 || !x2 || !y2) continue;
        if (std::fabs(*x1) > 1e6 || std::fabs(*y1) > 1e6 || std::fabs(*x2) > 1e6 || std::fabs(*y2) > 1e6) continue;
        g.type = *t;
        g.x1 = *x1;
        g.y1 = *y1;
        g.x2 = *x2;
        g.y2 = *y2;
        g.dynamic = dyn;
        if (const auto np = ptr(s + segNormal_)) g.ny = f64(*np + kPointY).value_or(0.0);
        n.segs.push_back(g);
        if (dyn) ++n.dynSegs;
    }
}

std::optional<std::uintptr_t> WorldReader::ptr(std::uintptr_t a) const {
    const auto v = proc_.read<std::uint64_t>(a);
    if (!v) return std::nullopt;
    const std::uintptr_t p = static_cast<std::uintptr_t>(*v & ~std::uint64_t{7});
    if (p < 0x10000 || p > 0x00007FFFFFFFFFFFull) return std::nullopt;
    return p;
}

std::optional<double> WorldReader::f64(std::uintptr_t a) const {
    const auto v = proc_.read<double>(a);
    if (!v || !std::isfinite(*v)) return std::nullopt;
    return v;
}

std::optional<std::uint32_t> WorldReader::u32(std::uintptr_t a) const { return proc_.read<std::uint32_t>(a); }

bool WorldReader::read(std::uintptr_t game, World& w, std::string& why) {
    if (!configured_) {
        why = "map offsets missing";
        return false;
    }
    game &= ~std::uintptr_t{7};
    const auto level = ptr(game + gameLevel_);
    if (!level) {
        why = "level could not be read";
        return false;
    }
    // Back-pointer: level+backref must equal game (reject the wrong object).
    const auto back = ptr(*level + levelBackref_);
    if (!back || *back != game) {
        why = "level back-pointer did not match";
        return false;
    }
    const double nowMs = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
    // v8.29: if there are moving segments, the cache lasts 200 ms.
    // v8.35: at most 1000 ms on a static map too. Measurement (2026-12-06, match 4): on a new map the level pointer
    // stayed the same, the cache returned the old geometry; the bot tried to recover while "inside" the old map's solid block (1050,1864)
    // and fell at 46% / 73% damage (game screen: 2 accidents).
    if (cache_.ok && cache_.level == *level && nowMs - cacheAtMs_ < (cache_.dynSegs == 0 ? 1000.0 : 200.0)) {
        w = cache_;
        return true;
    }

    World n;
    n.level = *level;
    const auto cam = ptr(*level + levelCamera_);
    const auto lt = ptr(*level + levelType_);
    if (!cam || !lt) {
        why = "camera / LevelType could not be read";
        return false;
    }
    const auto cx = f64(*cam + kRectX), cy = f64(*cam + kRectY), cw = f64(*cam + kRectW), ch = f64(*cam + kRectH);
    const auto kl = u32(*lt + ltKillL_), kr = u32(*lt + ltKillR_), kt = u32(*lt + ltKillT_), kb = u32(*lt + ltKillB_);
    if (!cx || !cy || !cw || !ch || !kl || !kr || !kt || !kb || *cw <= 0.0 || *ch <= 0.0 || *kl > 100000 ||
        *kr > 100000 || *kt > 100000 || *kb > 100000) {
        why = "camera bounds / kill margins are implausible";
        return false;
    }
    n.camL = *cx;
    n.camT = *cy;
    n.camR = *cx + *cw;
    n.camB = *cy + *ch;
    n.killL = *kl;
    n.killR = *kr;
    n.killT = *kt;
    n.killB = *kb;

    if (const auto ai = ptr(*level + levelAi_)) {
        const auto mx = f64(*ai + aiMaxGX_), mn = f64(*ai + aiMinGX_), pl = f64(*ai + aiPanic_),
                   gl = f64(*ai + aiGround_);
        // v8.29: on some maps the AI fields are not filled in (min 999999 / max -999999, lines 0): reject.
        // v8.40: lines of exactly 0/0 also mean not filled in (2026-12-06 online: floor y=370, panicLine=0 -> the bot
        // thought it was "offstage" whenever it was airborne at y>0 and kept pressing recovery jumps; it could not leave the platform, 80% in the air).
        if (mx && mn && pl && gl && !(*gl == 0.0 && *pl == 0.0) && *gl > n.camT && *gl < n.dangerB() && *pl > *gl &&
            *mn < *mx &&
            std::fabs(*mn) < 1e5 && std::fabs(*mx) < 1e5) {
            n.aiOk = true;
            n.maxGroundX = *mx;
            n.minGroundX = *mn;
            n.panicLine = *pl;
            n.groundLine = *gl;
        }
    }

    if (const auto coll = ptr(game + gameColl_)) {
        readVec(*coll + collStatic_, false, n);
        if (collDyn_) readVec(*coll + collDyn_, true, n);
    }

    // Derived stage edges: from walkable surfaces; otherwise from the AI floor range.
    // v8.34: if there is a static (not from the moving vector) walkable surface inside the camera, only statics count.
    // Source: 2026-12-06 Bot Group final (68 segments, 35 moving): the main floor (2650,640)-(4730,640) in the moving vector
    // was chosen (the real main floor is the static (60,1300)-(1860,1300)); the bot thought it was below the stage
    // and fled outward, 2 lives were lost at 50% damage.
    auto inCam = [&](const Segment& s) {
        // v8.29: surfaces outside the camera bounds (e.g. y=-2010 beyond the top kill line) do not count as stage.
        return !(std::min(s.y1, s.y2) < n.camT || std::max(s.y1, s.y2) > n.camB || s.x2 < n.camL || s.x1 > n.camR);
    };
    bool haveStatic = false;
    for (const auto& s : n.segs) {
        if (s.walkable() && !s.dynamic && inCam(s)) haveStatic = true;
    }
    double bestLen = -1.0;
    bool any = false;
    const Segment* mainSeg = nullptr;
    for (const auto& s : n.segs) {
        if (!s.walkable() || !inCam(s)) continue;
        if (haveStatic && s.dynamic) continue;
        if (!any) {
            n.stageL = s.x1;
            n.stageR = s.x2;
            any = true;
        }
        n.stageL = std::min(n.stageL, s.x1);
        n.stageR = std::max(n.stageR, s.x2);
        if (!s.soft() && s.x2 - s.x1 > bestLen) {
            bestLen = s.x2 - s.x1;
            n.mainY = std::min(s.y1, s.y2);
            mainSeg = &s;
        }
    }
    if (mainSeg != nullptr) {
        // Main floor range: extend with adjacent (gap <= 30) HARD walkables at the same level (|dy| <= 20).
        n.mainL = mainSeg->x1;
        n.mainR = mainSeg->x2;
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& s : n.segs) {
                if (!s.walkable() || s.soft() || !inCam(s) || (haveStatic && s.dynamic)) continue;
                if (std::fabs(std::min(s.y1, s.y2) - n.mainY) > 20.0) continue;
                if (s.x1 < n.mainL && s.x2 >= n.mainL - 30.0) {
                    n.mainL = s.x1;
                    grew = true;
                }
                if (s.x2 > n.mainR && s.x1 <= n.mainR + 30.0) {
                    n.mainR = s.x2;
                    grew = true;
                }
            }
        }
    }
    // v8.40: a panic line above the main floor is meaningless (on all measured valid maps panic > main floor).
    if (any && n.aiOk && n.panicLine <= n.mainY) {
        // shows up as "(AI lines could not be read)" in the map line (the line is once per level).
        n.aiOk = false;
    }
    if (!any && n.aiOk) {
        n.stageL = n.minGroundX;
        n.stageR = n.maxGroundX;
        n.mainY = n.groundLine;
        n.mainL = n.stageL;
        n.mainR = n.stageR;
        any = true;
    }
    if (!any) {
        why = "no walkable floor found";
        return false;
    }
    n.ok = true;
    cache_ = n;
    cacheAtMs_ = nowMs;
    w = n;
    // Map line: when the level pointer or the geometry signature changes (the pointer can be reused).
    double sig = n.camL * 1.0 + n.camR * 3.0 + n.camT * 5.0 + n.camB * 7.0 + static_cast<double>(n.segs.size() - static_cast<std::size_t>(n.dynSegs)) * 1e6;
    // v8.36: moving segments are not part of the signature (2026-12-06 ranked: on a map with moving parts the map line + 14 segment
    // dump was written every 200 ms, 202 lines / 2046 segment lines).
    for (const auto& g : n.segs) {
        if (!g.dynamic) sig += g.x1 * 11.0 + g.y1 * 13.0 + g.x2 * 17.0 + g.y2 * 19.0 + g.type;
    }
    if (loggedLevel_ == n.level && loggedSig_ == sig) return true;
    if (loggedLevel_ == n.level) LOGI("[bot] map changed (same level pointer 0x%llx): geometry re-read",
                                      static_cast<unsigned long long>(n.level));
    loggedLevel_ = n.level;
    loggedSig_ = sig;
    int walk = 0;
    for (const auto& s : n.segs) walk += s.walkable() ? 1 : 0;
    LOGI("[bot] map: camera x %.0f..%.0f y %.0f..%.0f | kill margins L%.0f R%.0f T%.0f B%.0f | floor x %.0f..%.0f "
         "y=%.0f (main %.0f..%.0f) | %zu segments (%d walkable, %d from the moving vector) | AI groundLine=%.0f panicLine=%.0f%s",
         n.camL, n.camR, n.camT, n.camB, n.killL, n.killR, n.killT, n.killB, n.stageL, n.stageR, n.mainY,
         n.mainL, n.mainR, n.segs.size(), walk, n.dynSegs, n.groundLine, n.panicLine, n.aiOk ? "" : " (AI lines could not be read)");
    // Segment dump (for wall-hang / pathfinding measurement): type 1 HARD, 2 SOFT; ny < 0 is an upward-facing surface.
    {
        int k = 0;
        for (const auto& s : n.segs) {
            if (k++ >= 48) break;
            LOGI("  [bot] map seg %d: type %u (%.0f,%.0f) -> (%.0f,%.0f) ny %.2f%s%s", k, s.type, s.x1, s.y1, s.x2,
                 s.y2, s.ny, s.walkable() ? " walkable" : "", s.dynamic ? " [moving vector]" : "");
        }
    }
    return true;
}

}  // namespace bot
