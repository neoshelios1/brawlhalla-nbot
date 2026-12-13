#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <tuple>
#include <optional>
#include <string>
#include <vector>

#include "BotInput.hpp"
#include "BotWorld.hpp"
#include "Recorder.hpp"
#include "Config.hpp"
#include "Predict.hpp"
#include "Process.hpp"
#include "Sim.hpp"
#include "Visual.hpp"

namespace vis {
class Esp;
}

class EntityAttackDetector;
class MatchTracker;

// The playing bot (rule based). Input is SendInput keyboard only (bot::Pad).
// Plays only when all opponents are bots or the local player (metric: win rate against Chosen);
// waits when facing an online opponent.
//
// v2 (2026-12-03): works together with auto-dodge. While the detector has a pending threat the bot does not
// attack / jump (so the dodge is not blocked); once the dodge is confirmed it presses a buffered attack in the
// last ~80 ms of the dodge (the attack comes out as soon as the dodge ends). It attacks only when there is an
// "opening": opponent stunned, in the end lag of their attack, their dodge is ending, their dodge is on
// cooldown, offstage; or a rare "bait" strike. The hit / whiff result of every attack is logged.
//
// Fields: scratchpad bot_re/hareket.md, silah.md, harita.md, chosen.md (2026-12-03). Offsets are in the config.
class DirectionGuard;

namespace bot {

// One attack move (bot_moves.csv: from the game's power data, tools/mkmoves.py).
struct Move {
    std::string kind;   // NLight SLight DLight NAir SAir DAir Recovery GroundPound NSig SSig DSig
    std::string sig;    // internal legend name for signatures
    std::uint32_t power = 0;
    int frame = 0;      // first damage frame (16 ms)
    double reach = 0;   // max(CenterOffsetX + AoERadiusX)
    double xmin = 0;    // min(CenterOffsetX - AoERadiusX)
    bool hasXmin = false;
    double ymin = 0, ymax = 0;
    int total = 0;
    int activeEnd = 0;  // last frame of the first damage phase; 0 = unknown
    bool antiair = false;
    bool air() const { return kind == "NAir" || kind == "SAir" || kind == "DAir"; }
    bool side() const { return !kind.empty() && kind[0] == 'S'; }
    bool down() const { return !kind.empty() && kind[0] == 'D'; }
    bool heavy() const { return kind.size() > 3 && kind.compare(kind.size() - 3, 3, "Sig") == 0; }
};

// Duration and damage frames for every power (phases included) + whiff chain (bot_powers.csv, tools/mkpowers.py).
struct PowerInfo {
    int total = 0;       // duration of this power (frames)
    int first = -1;      // first / last damage frame within this power, -1 = none
    int last = -1;
    int rest = 0;        // total duration after this power in the whiff chain (frames)
    int chainFirst = -1; // first damage frame in the chain after this power ends, -1 = no damage in the chain
    bool charge = false; // chargeable (Smash): duration depends on the player
};

// Effective reach (bot_effective_reach.csv, scratchpad bot_re/tools/etkin_menzil.py; 2026-12-03): hitbox tip
// measured forward in the FACING direction from the attack start point, including the attacker's own movement
// (Cast/Fire impulse, run, dash). Speed7 reference. y: hitbox coverage relative to the starting foot (up -, body
// center is foot-80). Explains 105 of the 110 measured hits (bot_re/karsilastirma.csv).
struct EffReach {
    double xStill = -1.0;    // at the first damage frame, stationary attacker
    double xRun = -1.0;      // at the first damage frame, attack started while running
    double xEndRun = -1.0;   // farthest up to the last damage frame (running, chain included)
    double ymin = 0.0, ymax = 0.0;
    double firstMs = -1.0, lastMs = -1.0;  // first / last damage from the attack start (ms)
    double dashFirst = -1.0;    // if a ground power starts from a dash (vx 75.8): tip at the first damage (relative to attack start)
    double dashFirstMs = -1.0;  // ... ms from the attack start to the first damage
    double dashMax = -1.0;      // ... farthest
    bool downToGround = false;  // ground pound / meteor: descends until it lands, y_max only for the first frames
};

// KO threshold (bot_ko_thresholds.csv; scratchpad bot_re/olum_esikleri.csv, tools/imza.py): the lowest damage at
// which the opponent crosses the KO line when hit by this move. Model: Small Brawlhaven, Str5/Def5, no DI; not verified live.
struct KillTh {
    double mid = -1.0;   // at stage center
    double edge = -1.0;  // at stage edge
};

// Learned combos (combo_learned.csv; the bot writes it itself). Key: weapon + root power of the previous hit + root
// power of the follow-up move. Our own tries (follow-up pressed while the opponent is stunned by our hit) and the
// follow-ups a CPU opponent lands on us (second hit while stunned, same weapon) are counted separately. Position:
// where the target is relative to the attacker at press time (fx: forward in the attacker's facing direction, ry: down +); averaged over the hit tries / observed ones.
struct ComboStat {
    std::string prevKind, nextKind;
    int tries = 0, hits = 0;
    double gapSum = 0.0, fxSum = 0.0, rySum = 0.0;  // sums over the hits
    int cpuSeen = 0;
    double cpuGapSum = 0.0, cpuFxSum = 0.0, cpuRySum = 0.0;
};

class ComboBook {
public:
    bool load(const std::string& path, std::string& why);
    bool save(std::string& why);
    ComboStat& at(const std::string& weapon, std::uint32_t prev, std::uint32_t next) {
        dirty_ = true;
        return m_[Key{weapon, prev, next}];
    }
    const ComboStat* find(const std::string& weapon, std::uint32_t prev, std::uint32_t next) const;
    std::size_t size() const { return m_.size(); }
    bool dirty() const { return dirty_; }
    const std::string& path() const { return path_; }

private:
    using Key = std::tuple<std::string, std::uint32_t, std::uint32_t>;
    std::string path_;
    std::map<Key, ComboStat> m_;
    bool dirty_ = false;
};

// Hit advantage (v8.15): the opponent's remaining stun (ms, game clock; 0 if the stun is over) at the tick our own
// hitting attack ends. The bot measures it itself and writes it to a file. A move that leaves enough advantage for a
// follow-up move counts as a "combo starter".
struct AdvStat {
    std::string kind;
    int n = 0;
    double sum = 0.0, mn = 1.0e9, mx = 0.0;
    double mean() const { return n > 0 ? sum / n : 0.0; }
};

class AdvBook {
public:
    bool load(const std::string& path, std::string& why);
    bool save(std::string& why);
    void add(const std::string& weapon, std::uint32_t power, const std::string& kind, double advMs);
    const AdvStat* find(const std::string& weapon, std::uint32_t power) const;
    std::size_t size() const { return m_.size(); }
    bool dirty() const { return dirty_; }

private:
    using Key = std::pair<std::string, std::uint32_t>;
    std::string path_;
    std::map<Key, AdvStat> m_;
    bool dirty_ = false;
};

// Move book (v8.48): results of our own attacks against a human (non-CPU) opponent; weapon x move type x opening
// class (free: opponent may move / locked) x distance bucket at decision time (|dx| near <200, mid <300, far).
// whiff_punished: the attack whiffed and we were hit within max(end, +move_book_pun_ms) of the decision time. Seed:
// research/hareket_defteri_tohum.py (online logs); the bot adds live.
struct MoveStat {
    int n = 0, hit = 0, wpun = 0, pun = 0;
};

class MoveBook {
public:
    bool load(const std::string& path, std::string& why);
    bool save(std::string& why);
    MoveStat& at(const std::string& weapon, const std::string& kind, const std::string& cls, const std::string& dist) {
        dirty_ = true;
        return m_[Key{weapon, kind, cls, dist}];
    }
    // dist "*" = sum of the three buckets
    MoveStat get(const std::string& weapon, const std::string& kind, const std::string& cls,
                 const std::string& dist) const;
    MoveStat total(const std::string& cls) const;  // all rows of the class
    std::size_t size() const { return m_.size(); }
    bool dirty() const { return dirty_; }

private:
    using Key = std::tuple<std::string, std::string, std::string, std::string>;
    std::string path_;
    std::map<Key, MoveStat> m_;
    bool dirty_ = false;
};

class MoveTable {
public:
    bool load(const std::string& movesCsv, const std::string& heroesCsv, std::string& why);
    bool loadPowers(const std::string& csv, std::string& why);
    bool loadReach(const std::string& csv, std::string& why);
    bool loadKill(const std::string& csv, std::string& why);
    // Variant power -> root power (powerTypes.csv ExhaustedVersion / GCVersion / MomentumVersion). A variant has no row
    // in the move table; byPower / reach return the root move (frames come from the variant's own PowerInfo).
    bool loadVariants(const std::string& csv, std::string& why);
    std::size_t variantCount() const { return alias_.size(); }
    const KillTh* kill(std::uint32_t id) const;
    std::size_t killCount() const { return kill_.size(); }
    const PowerInfo* power(std::uint32_t id) const;
    const EffReach* reach(std::uint32_t id) const;
    std::size_t powerCount() const { return powers_.size(); }
    std::size_t reachCount() const { return reach_.size(); }
    // Moves usable for a weapon + legend internal name (light + air + that legend's signatures).
    std::vector<const Move*> movesFor(const std::string& weapon, const std::string& hero) const;
    const Move* byPower(std::uint32_t power) const;
    std::string heroName(std::uint32_t id) const;
    std::size_t size() const { return moves_.size(); }

private:
    std::vector<Move> moves_;
    std::multimap<std::string, std::size_t> byWeapon_;
    std::map<std::uint32_t, std::size_t> byPower_;
    std::map<std::uint32_t, std::string> heroes_;
    std::map<std::uint32_t, PowerInfo> powers_;
    std::map<std::uint32_t, EffReach> reach_;
    std::map<std::uint32_t, KillTh> kill_;
    std::map<std::uint32_t, std::uint32_t> alias_;
};

struct Item {
    double x = 0, y = 0;
    bool crate = false;
    std::string name;  // v8.31: ItemType name (+off_itemtype_name), ESP label
};

// A character's current state as the bot needs it.
struct Body {
    bool ok = false;
    std::uintptr_t obj = 0;
    std::uintptr_t game = 0;
    std::int32_t state = 0;     // _-13d: 0 normal, 3 KO, 4 waiting for respawn, 5 respawn invulnerability, 7/8 eliminated
    double x = 0.0, y = 0.0;    // y down +, at foot level
    double vx = 0.0, vy = 0.0;  // units/s
    bool velKnown = false;
    // Pending impulse (_-C2o / _-w1b, units/s): on the hit tick the motor velocity is zeroed and the knockback is
    // written here, added to the velocity on the next tick. If it is not read, a path prediction starting at the hit
    // moment assumes the body is standing still.
    double impVx = 0.0, impVy = 0.0;
    bool impKnown = false;
    bool grounded = false;      // Entity._-G4o != null
    std::uint32_t groundType = 0;
    int facing = 1;             // -1 left, +1 right (body direction _-a6i)
    bool facingKnown = false;
    int airJumpsUsed = -1;      // -1 unknown; at most 2
    int recoveryUsed = -1;      // -1 unknown
    int wall = 0;               // 0 none, 1 left, 2 right
    bool hitstun = false;
    double damage = -1.0;  // MatchTracker (memory.off_damage, Entity._-g3l); -1 = not read
    std::uint32_t attack = 0;   // current attack power id, 0 = none, 0xFFFFFFFF = id could not be read
    std::uint32_t attackInst = 0;  // current attack instance (_-d6R), 0 = none
    std::uint32_t heroId = 0;
    std::string weapon;         // "Unarmed" or the weapon name; empty = not read
    // Dodge (Entity._-N1J / _-36g / _-a1k) and end of stun (_-j41), game clock.
    bool dodgeKnown = false;
    bool dodging = false;
    bool dodgeCd = false;
    std::uint32_t dodgeStart = 0;  // game time (ms), 0 = none
    std::uint32_t dodgeLen = 0;    // dodge duration written by the game (ms, memory.off_dodge_len); 0 = not read
    double dodgeEl = -1.0;         // time elapsed since the dodge started (ms); -1 = unknown
    std::uint32_t stunEnd = 0;     // game time (ms): _-46g + _-D3z (_-j41 if unreadable)
    bool stunFromTimer = false;    // stunEnd came from the stun timer (46g + D3z)
    std::uint32_t gameNow = 0;     // (36y & ~15) + 71w; 0 = not read
    std::optional<std::uint32_t> hitBy;  // attack instance that last hit this character (_-m1D)
    // If CPU, the attack _-D5O chosen by its brain (_-S4q): planned hit (game clock ms, 0x7FFFFFFF = none),
    // root power (h2s) and the sub-power whose hitbox hits (U6Y). Cleared and searched again every 48 ms decision tick.
    bool cpu = false;
    std::int32_t planHit = 0x7FFFFFFF;
    std::uint32_t planPower = 0, planSub = 0;
};

struct SelfDodge {
    bool ok = false, active = false, cooldown = false, ownAttack = false;
    bool ready() const { return ok && !active && !cooldown && !ownAttack; }
};

// Auto-dodge's pending threat (copy of EntityAttackDetector::ThreatView).
struct Threat {
    bool pending = false;
    bool inGate = false;    // inside the distance gate: the dodge will be pressed
    bool awaiting = false;  // dodge pressed, waiting for acceptance
    bool vetoed = false;    // the bot said "out of range", dodge held back
    bool held = false;      // the bot said "the next phase hits", dodge is being held (the threat persists)
    std::uint32_t power = 0;
    double sinceMs = 0.0;
    double distance = -1.0;
};

class Brain {
public:
    explicit Brain(const Config& cfg);
    void reset();
    void step(double now, const Body& me, const Body& opp, const World& w, const std::vector<Item>& items,
              const MoveTable& mt, const SelfDodge& sd, const Threat& th, Pad& pad);
    // The decision body of step; step calls this, then applies wall climbing (unstick).
    void stepCore(double now, const Body& me, const Body& opp, const World& w, const std::vector<Item>& items,
                  const MoveTable& mt, const SelfDodge& sd, const Threat& th, Pad& pad);
    // v8.55 botless auto attack (assist): the user plays themselves (direction / movement is theirs). Only the light /
    // heavy key is pressed; the move is chosen from the direction the user is CURRENTLY holding (hx: -1 left / 0 / +1
    // right, hy: +1 up / 0 / -1 down) and if the frame simulation says it hits. note: the chosen attack. Returns true if pressed.
    // v8.60 --assist-replay bench: for one frame, the predicted hit of every candidate move (live path model) and the
    // actual hit (future paths in the recording; contact during the opponent's dodge does not count). CSV rows are appended to out.
    void assistEval(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                    const std::vector<PathPt>& meTrue, const std::vector<PathPt>& oppTrue,
                    const std::vector<std::uint8_t>& oppDodge, std::string& out);
    // v8.57: releases the down direction pressed by the assist when it expires (called every round).
    void assistRelease(double now, Pad& pad);
    void setGuard(::DirectionGuard* g) { guard_ = g; }
    bool assistStep(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                    const SelfDodge& sd, Pad& pad, int hx, int hy, std::string& note);
    // Wall climbing (v8.15): if there is no progress in the desired horizontal direction (wall contact / HARD segment
    // ahead / x not changing) it jumps while that direction is held; in the air it also keeps jumping along the wall.
    void unstick(double now, const Body& me, const World& w, const SelfDodge& sd, Pad& pad);
    void landFast(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad);
    void platformDrop(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad);
    void readOpponent(double now, const Body& opp);
    bool readDodgesOut() const;
    void platformClimb(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad);
    // v8.21: chained dash on a long ground route (target goalX_), and applying the "brake" request.
    void travelDash(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad);
    void applyBrake(double now, const Body& me, const Body& opp, Pad& pad);
    // v8.17 frame-by-frame threat test (dodge decision). The smallest gap between the hitbox frames anchored to the
    // attacker's CURRENT real position (bot_hitbox_frames.csv) and my own predicted path. Source: research/hitbox_dogrulama.txt
    // Test B (27/27 hits explained with the position at hit time, tolerance 40); all 13 hits that cannot be explained by
    // the starting distance are the attacker moving during the attack (d > max), anchoring closes this.
    struct ThreatSim {
        bool known = false;    // frame table + attack reference present
        bool any = false;      // a damage frame remains within the horizon
        bool proj = false;     // includes a projectile row (not attached to the body)
        double gap = 1.0e9;    // smallest effective gap (raw - slack), units
        double raw = 1.0e9;    // raw gap at that frame
        double tGap = -1.0;    // time of the smallest gap (ms from now)
        double tFirst = -1.0;  // first frame with effective gap <= margin (ms from now); -1 if none
        double tEnd = -1.0;    // last damage frame (ms from now)
        // v8.21: path with the key released (no direction / fast fall) separately; the second path exists only while a key is held.
        bool stopPath = false;
        double gapStop = 1.0e9;    // smallest effective gap on the key-released path
        double tFirstStop = -1.0;  // first frame with effective gap <= margin on the key-released path; -1 if none
        double tLast = -1.0;       // v8.22: last frame with effective gap <= margin (ms from now); -1 if none
    };
    // v8.22 directional air dodge: -1 / 0 / +1 (0 = in place). why is always filled in (empty: could not decide).
    int dodgeDir(double now, const Body& me, const Body& opp, std::uint32_t power, double sinceMs,
                 std::string& why, int* dyOut = nullptr) const;
    void noteDirDodge(double now, int dx, double x) const;
    double dodgeLen(bool air) const { return dodgeLenMs_[air ? 1 : 0]; }
    // v8.24: hit times the detector learned per power (ms from the attack start): the earliest clean hit and the latest
    // hit "after the dodge ends". false: neither is known.
    using HitSpan = std::function<bool(std::uint32_t, double&, double&)>;
    void setHitSpan(HitSpan f) { hitSpan_ = std::move(f); }
    double chainTail() const { return chainTailMs_; }
    // v8.26 visual layer. visTrack: tracks both sides' attack starts (position / velocity / direction / time) for drawing and
    // updates the world marker (also called while the bot is off). setVisCap: makes threatSim also write the hitbox capsules
    // it tried into this vector (the decision and the drawing use the same frames). visFill: bodies, paths, my own hitbox, decision text.
    void visTrack(double now, const Body& me, const Body& opp, const World* w);
    void setVisCap(std::vector<vis::Cap>* v) const { visCap_ = v; }
    void visOppHits(double now, const Body& opp, std::vector<vis::Cap>& out) const;
    void visFill(double now, const Body& me, const Body& opp, const MoveTable& mt, bool botOn, vis::Frame& f) const;
    // v8.21 "brake": release the direction key instead of dodging (do not run into the attack). Called by Controller::dodgeCall.
    bool canBrake(double now, const Body& me) const;
    void brake(double now, double untilMs) const;
    // If ownPath is given, my own path is that (a dodge candidate); frames before fromMs are not counted (invulnerability),
    // if horizonMs > 0 the horizon is that.
    ThreatSim threatSim(double now, const Body& me, const Body& opp, std::uint32_t power, double sinceMs, int holdX,
                        bool fastFall, double margin, double projExtra, const std::vector<PathPt>* ownPath = nullptr,
                        double fromMs = -1.0e9, double horizonMs = -1.0) const;
    // v8.17 empty dodge measurement: for every opponent attack where a dodge was pressed, how close the hitbox really came to my body.
    void trackDodgeUse(double now, const Body& me, const Body& opp, const SelfDodge& sd);
    const char* stateName() const;
    void logSummary(const char* why) const;
    // v8.33: machine-readable report card line ([karne] {...} JSON; counters accumulate since the bot was turned on).
    void logKarne(const char* why) const;
    const std::string& visOpenName() const { return visOpen_; }
    // Write the learned combos to disk (if changed; force: ignore the time limit).
    void saveCombos(double now, bool force);

private:
    enum class State { Wait, Recover, Stun, Pickup, Approach, Attack, EdgeGuard, Hold, Guard, Retreat, Punish, Escape };
    // Opening: an attack only while one of these exists (bait excepted). Hit time window [minT, maxT] ms.
    // DodgeBait: opponent CPU is in the air, its dodge is ready and in my weapon's range box -> as soon as any attack of
    // mine starts, it throws a reflex air dodge on the next decision tick (chosen_beyin.md 1.3, Z18 #716 @1505).
    // No hit is searched for; the shortest move is pressed, and once its dodge ends it is hit with OppDodgeEnd / NoDodge.
    // Chase: after our own hit, once the chase dodge (dash.md 7) ends, a follow-up while the opponent is still stunned.
    enum class Open { None, Stun, EndLag, OppDodgeEnd, NoDodge, OffStage, OwnDodge, Bait, Counter, DodgeBait, Chase, Follow };
    static const char* openName(Open o);
    struct Window {
        Open open = Open::None;
        double minT = 0.0, maxT = 0.0;  // ms from the press at which a hit is allowed
        std::string why;
        bool locked = false;    // opponent cannot move during the window (stunned / end lag): slow KO allowed
        bool killOnly = false;  // KO hunt: only a move that crosses the KO threshold is chosen
    };
    Window findOpening(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                       bool baitReady, bool allowCounter) const;
    // The opponent's current attack phase (bot_powers.csv): startup (ms to damage) / active / end lag.
    struct OppAtk {
        bool known = false;
        bool startup = false;
        double toDmgMs = -1.0;
        bool active = false;
        bool endLag = false;
        double remainMs = 0.0;
    };
    OppAtk oppAttack(double now, const Body& opp, const MoveTable& mt) const;
    // Chooses and presses the earliest-hitting move that fits the window. extraMs: extra delay between the press and the move
    // starting (dodge buffer: the dodge's remaining time).
    bool tryAttack(double now, const Body& me, const Body& opp, const MoveTable& mt, Pad& pad, const Window& win,
                   double extraMs, std::string& note);
    // er: effective reach (if present, shifts the hitbox forward up to the move's own first damage frame).
    bool fits(const Move& m, const EffReach* er, double tHitMs, const Body& me, const Body& opp, bool meAir, int& face,
              double& rx, double& ry) const;
    // Dash + attack (dash.md 4): direction + Dodge (T), attack at T+40 (buffer; first attack tick T+32, |vx| >= 60
    // window until T+160). Hit test with the dash note (x_first@ms) of the effective reach table.
    bool fitsDash(const Move& m, const EffReach& er, double tHitMs, const Body& me, const Body& opp, int dir,
                  double& rx, double& ry) const;
    static double stunLeftMs(const Body& o);  // opponent's remaining stun (ms), 0 if not stunned
    bool dashAllowed(double now, const Body& me, const SelfDodge& sd, double gapMs = -1.0) const;
    void dash(double now, int dir, Pad& pad);
    // Dash + jump: within 160 ms of the dash impulse the jump preparation (32 ms) is skipped (dash.md 5).
    void dashJump(double now, int dir, Pad& pad);
    // The farthest hitbox tip the opponent can reach from the ground (effective reach: running / standing, light moves) +
    // our body half width. While the opponent is within this distance it can hit us (the CPU attacks then anyway).
    double oppThreat(const Body& me, const Body& opp, const MoveTable& mt) const;
    int    rnd(int lo, int hi);
    double humanJitterMs();   // v8.49: legit reaction delay (0=off)
    double humanTapMs();      // v8.49: legit key press duration variation  // [lo, hi] (deterministic LCG)
    void trackOwnAttack(double now, const Body& me, const Body& opp);
    // v8.26 combo buffer (see config bot.combo_buffer*).
    // trackSelf: the phase of my own attack (the power id changes phase by phase) + the measured duration of the last phase.
    // ownRemainMs: ms until the attack that hit ends (power table / measured duration); -1 if unknown.
    // finishOwn: closes the own_ record (result log, counters, chain); if ended = false the attack is still going on
    // (a follow-up was buffered) and the hit advantage is measured when the attack really ends.
    // advOf: the learned advantage (n >= combo_starter_min_n) or the config prior; false = unknown.
    void trackSelf(double now, const Body& me, const MoveTable& mt);
    double ownRemainMs(double now, const Body& me, const MoveTable& mt) const;
    void finishOwn(double now, const Body& me, const Body& opp, bool ended);
    bool advOf(const std::string& weapon, std::uint32_t power, double& ms) const;
    bool comboBufOn_ = true, scytheNeutralOn_ = true, ownPhaseLog_ = true;
    double comboBufLeadMs_ = 48.0, comboBufTailMs_ = 0.0;
    // v8.28 follow-up window: a hit on an opponent stunned by our hit is also accepted after the stun ends
    // (follow_tail_ready_ms if the dodge is ready, follow_tail_cd_ms if it is on cooldown). It also stays
    // open after the stun ends until followUntilMs_ (as long as the opponent does not attack / dodge).
    bool followOn_ = true;
    double followTailReadyMs_ = 220.0, followTailCdMs_ = 300.0;
    double followUntilMs_ = -1.0e12;
    std::uint32_t followInst_ = 0;
    int followWindows_ = 0, followAfterStun_ = 0;
    // v8.39: if the opponent mostly leaves stun with a dodge (opponent read) and its dodge is ready, the tail is read_follow_tail_ms.
    double followTail(bool canDodgeOut) const {
        if (canDodgeOut && readDodgesOut()) {
            ++readTailUses_;
            return readTailMs_;
        }
        return canDodgeOut ? followTailReadyMs_ : followTailCdMs_;
    }
    std::uint32_t myPhInst_ = 0, myPhPower_ = 0;
    double myPhStartMs_ = -1.0e9, myAtkEndMs_ = -1.0e9;
    std::map<std::uint32_t, double> ownPhaseLen_;
    int comboBufs_ = 0, comboBufRetaps_ = 0, comboBufNoMove_ = 0, scytheNeutral_ = 0, ownPhaseLogged_ = 0;
    std::uint32_t comboBufNoInst_ = 0, scytheNeutralInst_ = 0;
    std::uint32_t advPendInst_ = 0, advPendPower_ = 0;
    std::string advPendWeapon_, advPendKind_;
    std::map<std::pair<std::string, std::uint32_t>, double> advPrior_;
    void trackOpp(double now, const Body& me, const Body& opp);
    // Writes the follow-up hits (second hit while stunned) that the CPU opponent lands on us into the combo book.
    void observeCpuCombo(double now, const Body& me, const Body& opp, const MoveTable& mt);
    // Escape from an attack coming while the dodge is not ready: change trajectory (Chosen decides every 48 ms,
    // hits with a ballistic prediction: jump / fast fall / change direction).
    bool escape(double now, const Body& me, const Body& opp, const World& w, bool offstage, int side, Pad& pad,
                std::string& why);
    void say(double now, const std::string& why, const Body& me, const Body& opp);

    // v8.26 visual layer state.
    struct VisAtk {
        std::uint32_t inst = 0, power = 0;
        double ms = 0.0, x = 0.0, y = 0.0, vx = 0.0, vy = 0.0;
        bool air = false;
        int face = 1;
    };
    VisAtk visMy_, visOpp_;
    mutable std::vector<vis::Cap>* visCap_ = nullptr;
    std::string visWhy_, visOpen_;
    void visHits(const VisAtk& a, const Body& b, double now, int kind, std::vector<vis::Cap>& out) const;

    State state_ = State::Wait;
    State loggedState_ = State::Wait;
    double lastLogMs_ = -1.0e9;
    double lastJumpMs_ = -1.0e9;
    double lastAttackMs_ = -1.0e9;
    double lastRecoveryMs_ = -1.0e9;
    double lastAirDodgeMs_ = -1.0e9;
    double lastPickupMs_ = -1.0e9;
    double lastBaitMs_ = -1.0e9;
    double lastWhiffMs_ = -1.0e9;
    double commitUntil_ = -1.0e9;  // the chosen direction is held until this time
    int commitDx_ = 0, commitDy_ = 0;
    int jumpsSinceGround_ = 0;     // our own count if the jump counter is unreadable

    // Our own attack: pressed -> game started it (new instance) -> ended; it is a hit if the opponent's _-m1D is this instance.
    struct OwnAtk {
        bool active = false;
        double pressMs = 0.0;
        std::uint32_t instBefore = 0;
        std::uint32_t inst = 0;
        bool hit = false;
        Open open = Open::None;
        std::string label;
        Act key = Act::Light;
        int dx = 0, dy = 0;
        bool retapped = false;
        bool dash = false;  // dash + attack
        bool kill = false;  // move that crosses the KO threshold
        std::uint32_t power = 0;  // root power of the pressed move
        std::string kind;         // move type (+ signature)
        std::string weapon;
        // Combo: if pressed while the opponent was stunned by our previous hit, the power of the previous hit (0 = not a combo).
        std::uint32_t comboPrev = 0;
        std::string comboPrevKind;
        double comboGap = 0.0;        // ms from the previous hit to the press
        double fx0 = 0.0, ry0 = 0.0;  // target position at press time (forward in the facing direction, down +)
        bool learned = false;         // the geometry did not fit, a learned position chose it
        int entry = 0;                // Brain::Entry
        bool sim = false;             // chosen by frame-by-frame simulation
        bool simLate = false;         // not the first hitbox frame, a later active frame hits
        bool starter = false;         // chosen as a combo starter by learned advantage
        std::uint32_t quickPrev = 0;  // if pressed as soon as our previous attack ended (quick_window_ms), its power
        bool buffered = false;        // v8.26 combo buffer: pressed before my previous attack ended
        // v8.48 move book record (human opponent; at decision time; empty = not recorded)
        std::string bookKind, bookCls, bookDist;
        double bookMs = 0.0;
        std::string liveRow;  // v8.63 auto attack live record row (result excluded; empty = not written)
    };
    OwnAtk own_;
    int attacks_ = 0, hits_ = 0, unprocessed_ = 0;
    std::map<Open, std::pair<int, int>> byOpen_;  // opening -> (attacks, hits)

    // The opponent's attack (for end lag).
    std::uint32_t oppInst_ = 0;
    std::uint32_t oppPower_ = 0;
    double oppAtkStartMs_ = -1.0e9;
    // The opponent's current phase (the power id changes phase by phase, the instance stays the same).
    std::uint32_t oppPhasePower_ = 0;
    std::uint32_t oppPhaseInst_ = 0;
    double oppPhaseStartMs_ = -1.0e9;

    // Our own dodge (auto-dodge presses it): rising edge time, duration measurement, penalty.
    bool lastSdActive_ = false;
    double myDodgeStartMs_ = -1.0e9;
    bool myDodgeAir_ = false;
    bool punishTried_ = false;
    double dodgeLenMs_[2];  // [0] ground, [1] air; updated as measured

    // Gameplay settings (config bot.*; not tied to the build).
    double tapMs_;
    // v8.49 legit humanization (ASSUMPTION thresholds)
    double legitReactMaxMs_    = 0.0;   // 0=off; >0 = max reaction jitter ms (uniform sample)
    double legitDodgeMissRate_ = 0.0;   // 0.0-1.0: probability of skipping on each dodge
    double legitTapVaryMs_     = 0.0;   // 0=fixed tapMs_; >0 = +-ms variation
    // v8.55 auto attack (assist). assist_ is true only during the assistStep -> tryAttack call.
    bool assist_ = false;
    int assistHx_ = 0, assistHy_ = 0;
    bool assistFree_ = true;         // attack even without an opening (if the sim says hit)
    double assistMaxHitMs_ = 0.0;    // at most from press to hit; 0 = unlimited (sim horizon 1200 ms)
    double assistGapMs_ = 0.0;       // minimum between two automatic attacks; 0 = none (it waits until the press is processed anyway)
    bool assistSigs_ = true;         // signatures (heavy)
    bool assistSpecials_ = true;     // Recovery / GroundPound
    int assistPicks_ = 0;
    // v8.56: whether the combo buffer (follow-up before my attack ends) was pressed on this attack instance; the move type the
    // game picks while diagonal (side + down) is held is measured from the user's own attacks: [0 ground / 1 air][0 light / 1 heavy],
    // -1 unknown (not pressed), 0 down move, 1 side move.
    std::uint32_t assistBufInst_ = 0, assistSeenInst_ = 0;
    int assistSame_ = 0, assistDiff_ = 0;  // v8.58: chosen power = power that started in the game
    // v8.57: the heavy key (signature / recovery / ground pound) only when it crosses the KO threshold; while neutral is held in the air,
    // a down attack at the opponent below (down direction key from us, briefly).
    bool assistHeavyKoOnly_ = true;
    bool assistAirDown_ = true;
    double assistDirUntil_ = 0.0;
    // v8.59: diagonal counter [0 ground / 1 air][0 light / 1 heavy][0 down / 1 side move came out]; decision >= 70% majority.
    // Source: the user's and the assist's own attacks (root power that started while side + down was held).
    int assistDiagN_[2][2][2] = {};
    // v8.60 hit probability model (bot_assist_model.csv, tools/train_assist_model.py): the probability that a candidate the sim says
    // "fits" matches the real future in the recording. A candidate below the threshold is not pressed; among candidates, the highest probability.
    std::map<std::string, double> assistW_;
    // v8.61 automatic turn-around: when the opponent is on the other side, a side attack (SLight / SAir) toward the opponent; if needed
    // the user's held direction keys are shown as released for a moment via DirectionGuard, and pressed again after the attack press.
    bool assistTurn_ = true;
    ::DirectionGuard* guard_ = nullptr;
    bool assistGuarded_ = false;
    // v8.62: during the turn-around the user's movement keys (direction + up + jump) are invalid until the attack starts in the game;
    // they are released assist_turn_hold_ms after the start (assist_turn_cap_ms at the latest).
    double assistGuardFromMs_ = 0.0, assistGuardStartMs_ = -1.0;
    double assistTurnHoldMs_ = 60.0, assistTurnCapMs_ = 350.0;
    int assistTurns_ = 0;
    // v8.63 live model (bot_assist_live.csv, tools/train_assist_live.py): from the HIT / WHIFF results of auto attack choices in real
    // matches (including the opponent's reaction). If loaded and on, it replaces the bench model as gate + selection criterion.
    // While the opponent is free and its dodge is ready (live: 285 choices, 20.7% hit; the opponent dodges 25-100 ms after the choice):
    // probability = live(window base) x (1 - this opponent's dodge rate). Rate: whether the opponent dodged within assist_dodge_probe_ms
    // while the opponent is free + its dodge is ready + we have a sim hit (whether we press or not); prior assist_dodge_prior
    // (live measurement ~0.55) x assist_dodge_prior_n pseudo samples. Reset when the opponent changes.
    std::map<std::string, double> assistLiveW_;
    bool assistLiveOn_ = true;
    double assistLiveMinP_ = 0.45;
    bool assistDodgeGate_ = true;
    double assistDodgePrior_ = 0.55, assistDodgePriorN_ = 6.0, assistProbeMs_ = 300.0;
    bool assistFreeWin_ = false, assistFreeThreat_ = false;
    double assistLastLive_ = -1.0;
    std::uintptr_t assistRateObj_ = 0;
    int assistProbeN_ = 0, assistProbeDodge_ = 0;
    double assistProbeT0_ = -1.0, assistLastProbeMs_ = -1.0e9;
    std::string assistLiveFile_;
    long long assistSession_ = 0;
    double assistDodgeRate() const {
        return (assistProbeDodge_ + assistDodgePrior_ * assistDodgePriorN_) / (assistProbeN_ + assistDodgePriorN_);
    }
    bool assistLiveReady() const { return assistLiveOn_ && !assistLiveW_.empty(); }
    static const char* liveWinName(Open o, bool freeWin, bool oppDodging);
    double assistLiveProb(const Move& m, double tHit, double fx, double ry, const char* winName, bool tampon, bool turn,
                          bool late, const char* sim) const;
    void assistLiveWrite(const std::string& row, const char* res) const;
    bool assistModelOn_ = true;
    double assistMinP_ = 0.55;
    double assistLastP_ = -1.0;
    int assistLowP_ = 0;
    double assistProb(const Move& m, double tHit, bool robust, bool inAir, const Body& me, const Body& opp, double rx,
                      double ry) const;
    bool assistHold_ = false;  // v8.59: buildPaths predicts my own path with the user's held direction
    int    legitDodgeMiss_     = 0;     // skipped dodge counter
    double dirLeadMs_;      // the direction key must be held this long before the attack press
    double attackGapMs_;    // from the end of my own attack to a new attack
    double whiffGapMs_;     // after a whiffed attack (if the opening is not stun / end lag)
    double baitGapMs_;      // between two bait strikes
    double baitMaxMs_;      // a bait strike must hit within this time at most (fast move)
    double edgeMargin_;     // on the ground, do not get closer than this to the stage edge
    double hurtHalfW_;      // opponent body half width (margin for the hit test)
    double hurtH_;          // opponent body height (from the foot upward)
    double hitboxDy_;       // hitbox vertical origin relative to the foot (body center Y-80, inferred)
    double marginX_, marginY_;  // inner margin required in the hit test
    double maxPredictMs_;   // opponent position prediction at most this far ahead (constant velocity assumed)
    double punishLeadMs_;   // press the buffered attack this long before the dodge ends
    double spacing_;        // horizontal distance to keep from the opponent when there is no opening
    double jumpGapMs_;
    double counterMarginMs_;  // counter hit: our hit at least this much earlier than the opponent's
    bool counterWhenReady_;   // counter hit also while the dodge is ready (default: no, dodge + punish)
    // The "opponent dodge cooldown" (Open::NoDodge) opening only while our own dodge is ready: otherwise neither attack nor
    // approach (bot.nododge_open_needs_own_dodge, default on). Source: 2026-12-03 Chosen match, 2 of the 3 KOs came while
    // attacking in this opening while our own dodge was on cooldown (README v8.2).
    bool noDodgeNeedsOwn_;
    bool noDodgeVetoPrev_ = false;
    int noDodgeVetoes_ = 0;   // number of blocked openings (consecutive ticks count once)
    // Not approaching an opening when we have no dodge: if (2D distance - chaseReach_) / chaseSpeed_ + chaseHitMs_ > the opening duration,
    // do not approach (bot.nododge_chase_*). Source: v8.1 + v8.2 logs (README v8.4).
    bool noDodgeChaseCheck_;
    double chaseSpeed_;   // units/s (ground run ~700, v in the log)
    double chaseReach_;   // typical attack reach
    double chaseHitMs_;   // time to the first damage of a fast attack
    bool chaseSkipPrev_ = false;
    int chaseSkips_ = 0;
    // Gadget (a throwable item with 0 moves: SpikeBall, StickyBomb, HomingBoomerang ...): no attacks while holding one.
    // v8 / v8.1 logs: all 6 gadget holds ended by being hit and dropping it (0.5-4.5 s, no strikes at all). Throw it at the opponent.
    bool gadgetOn_ = true;
    bool gadgetAnyZero_ = true;          // even if not in the list, a weapon with 0 moves (except CTFFlag*) counts as a gadget
    std::vector<std::string> gadgetNames_;
    double gadgetMaxDx_ = 900.0;         // aligned throw: horizontal at most
    double gadgetMaxDy_ = 140.0;         // aligned throw: vertical at most
    double gadgetForceMs_ = 1500.0;      // if held this long, throw toward the opponent even when not aligned
    std::string gadgetHeld_;
    double gadgetSinceMs_ = 0.0;
    double lastThrowMs_ = -1.0e9;
    int gadgetSeen_ = 0, gadgetThrows_ = 0, gadgetForced_ = 0;
    bool isGadget(const std::string& weapon, const MoveTable& mt, std::uint32_t hero) const;
    // CPU dodge bait (Open::DodgeBait).
    bool dodgeBaitOn_;
    double dodgeBaitRange_;      // within |dx|, |dy| this much (the CPU's M4M box: 250 unarmed)
    double dodgeBaitGapMs_;      // between two baits
    double dodgeBaitMaxTotalMs_; // the bait move must last this long at most (we are free before the opponent's dodge ends)
    double lastDodgeBaitMs_ = -1.0e9;
    double baitWatchUntil_ = -1.0e9;
    bool baitWatchSeen_ = false;
    int baitTries_ = 0, baitCaught_ = 0;

    // Dash (dash.md): on the ground direction + Dodge = dash, does NOT spend the dodge cooldown. Game: >= 112 ms after the previous
    // dash impulse, dodge duration + 240 ms after our own dodge, not while a power is running.
    bool dashOn_;
    double dashGapMs_;
    double dashApproachMin_;  // if this far away at an opening, approach with a dash
    double dashSafeGap_;      // while the opponent is free, we must stay at least this far after a dash
    double lastDashMs_ = -1.0e9;
    int dashAttacks_ = 0, dashHits_ = 0, dashMoves_ = 0;
    double stageL_ = -1.0e9, stageR_ = 1.0e9;  // stage edges of the last step (so a dash does not take us off the stage)
    // Second stage direction hold: direction for the dash, then another direction at the attack press (neutral attack: no direction).
    double commit2Until_ = -1.0e9;
    int commit2Dx_ = 0, commit2Dy_ = 0;

    // Chase dodge (dash.md 7): within <= 192 ms of our own hit, Dodge + forward/up; also works while the dodge is on cooldown
    // (once per cooldown). Used only while the dodge is on cooldown (so auto-dodge's dodge is not spent).
    bool chaseOn_;
    double chaseMinStunMs_;
    double ownHitMs_ = -1.0e9;
    int ownHitFace_ = 1;
    bool chaseUsed_ = true;
    bool chaseDodge_ = false;  // the running / last dodge of ours is a chase dodge
    int chaseTries_ = 0;
    double chaseLenMs_;  // directional dodge duration (14 frames = 224 ms, dash.md 10)
    // Chase window guard (v8.14): no dash() for chaseGuardMs_ after the moment we damage the opponent.
    // In this window the game counts direction + Dodge as a Fast (chase) dodge, not a dash (B2j + 192 ms, giris_yollari.md 3.7);
    // if the dodge is ready the cooldown starts. Damage moment: the opponent's damage counter increased (every hit of a multi-hit attack).
    double chaseGuardMs_ = 230.0;
    double ownDamageMs_ = -1.0e9;
    double prevOppDamage_ = -1.0;
    bool chaseGuardPrev_ = false;
    int chaseGuardWindows_ = 0;  // number of windows in which the guard blocked a dash
    int strayChase_ = 0;         // number of times a dash turned into a chase dodge despite the guard

    // Movement layer (bot.move_*): when there is no opening, stand at the edge of the opponent's threat range, approach from afar with a
    // dash (the dash ends outside the range), while the dodge is ready enter the range at intervals (draw the CPU into attacking: dodge +
    // punish / whiff strike + end lag punish), if it does not attack leave with a back dash; if the opponent is above, dash-jump.
    bool moveOn_;
    double movePad_;         // margin added to the threat range
    double moveBodyHalf_;    // our body half width (hurtboxTypes DEFAULT 145 / 2)
    double moveBaitInMs_;    // wait after entering the range
    int moveBaitGapMin_, moveBaitGapMax_;
    double baitInUntil_ = -1.0e9, nextBaitInMs_ = -1.0e9, lastBackDashMs_ = -1.0e9;
    int baitIns_ = 0, backDashes_ = 0, dashJumps_ = 0;
    std::uint32_t rng_ = 0x9E3779B9u;
    // Whether a dash attack / approach is allowed in this step (step computes it, tryAttack reads it).
    bool dashOkNow_ = false;
    // KO finish: if the opponent's damage exceeds the move's KO threshold (+margin), that move (signatures included) is preferred.
    bool killOn_;
    double killMargin_;
    int killTries_ = 0, killHits_ = 0;
    double killMaxHitMs_ = 250.0;  // KO priority: the hit at most this many ms later (stun opening excepted); 0 = no limit
    // Wall climbing state
    bool wallOn_ = true;
    double wallLook_ = 90.0;       // we look for a HARD segment within this many units ahead
    double wallQuickMs_ = 120.0;   // if a wall is seen (contact / geometry), jump after this long without progress
    double wallBlindMs_ = 450.0;   // if no wall is seen (no segment), jump after this long without progress
    double wallJumpGapMs_ = 260.0;
    int wallDir_ = 0;
    double wallSinceMs_ = -1.0e9, wallX0_ = 0.0, wallEpisodeMs_ = -1.0e9;
    bool wallLogged_ = false;
    int wallJumps_ = 0, wallEpisodes_ = 0;

    // v8.21 (1) fast movement on the ground: chained dash on a long route. goalX_ = the target x being walked to in this step (NaN: none).
    bool travelOn_ = true;
    double travelGapMs_ = 176.0, travelMin_ = 320.0, travelLen_ = 300.0, travelSafeGap_ = 600.0, travelHoldMs_ = 48.0;
    int travelDashes_ = 0, travelDir_ = 0;
    // v8.50 travel dash jump: carries the dash's horizontal momentum into the jump, lands early with fast fall.
    // Timing source: user's recipe (window ~9 frames = ~144 ms after the dash; early = short dash,
    // late = lost momentum). Default 96 ms (6 frames), the late half of the window [ASSUMPTION, NOT MEASURED].
    bool travelJumpOn_ = true;
    double travelJumpDelayMs_ = 96.0;   // Jump delay after the dash press
    double travelJumpMinRem_ = 700.0;   // if the remaining route to the target is longer than this, dash jump instead of dash
    double travelJumpLen_ = 700.0;      // estimated horizontal range of the dash jump (landing ground check)
    double travelJumpGapMs_ = 120.0;    // minimum time between consecutive dash jumps (landing -> new loop)
    int travelDashJumps_ = 0, travelJumpSkips_ = 0;
    // v8.51 fast fall in every state: descending from a respawn platform, landing after a jump, general air movement.
    // Works in every state except Recover / Escape (it does not run anyway if there is no ground below me).
    bool landAnyState_ = true;
    // v8.52 DJFF (Dash Jump Fast Fall). Game rule: normal fast fall is processed only near the apex height of the
    // first jump, but DASH JUMP is outside this restriction: fast fall at full speed immediately.
    // Source: brawlhalla.wiki.gg Movement + Steam patch 2.2 notes (old sources, not verified in the game).
    bool djffOn_ = true;
    double djffDelayMs_ = 0.0;      // extra delay downward after the jump commit ends (0 = immediately)
    double djffMaxMs_ = 1500.0;     // safety ceiling (cleared on landing anyway)
    double djffFromMs_ = -1.0e9, djffUntilMs_ = -1.0e9;
    bool djffPrev_ = false;
    int djffs_ = 0;
    // v8.53a staying entangled: when very close, the spacing target stayed within tolerance and the bot got stuck.
    bool stallFixOn_ = true;
    double stallMinDx_ = 150.0;   // closer than this counts as "entangled"
    double stallMs_ = 600.0;      // if there has been no attack for this long, intervene
    double stallGapMs_ = 700.0;   // between consecutive interventions
    double lastStallFixMs_ = -1.0e9;
    int stallFixes_ = 0;
    // v8.53b DJFF measurement: real timeline (to tune by measurement, not by estimate)
    bool djLogOn_ = true;
    double djDashMs_ = -1.0e12, djJumpAt_ = 0.0, djDownMs_ = -1.0e12, djAirMs_ = -1.0e12;
    double djX0_ = 0.0, djY0_ = 0.0, djApexY_ = 0.0, djApexMs_ = -1.0e12;
    bool djTracking_ = false;
    // v8.51 dash dance while waiting: while the opponent respawns / when idle it does not stand still, it moves back and forth around the center.
    // The radius must be larger than travel_dash_min so that the back and forth triggers dash + dash jump.
    bool idleMoveOn_ = true;
    double idleMoveRange_ = 420.0;
    double idleMoveFlipMs_ = 850.0;
    double idleFlipMs_ = -1.0e9;
    int idleDir_ = 1, idleMoves_ = 0;
    double travelJumpMs_ = -1.0e9;
    double travelSinceMs_ = -1.0e9, travelLogMs_ = -1.0e9;
    double goalX_ = std::numeric_limits<double>::quiet_NaN();
    // (2) "brake": dodgeCall asks, step applies (the direction key toward the opponent is released).
    mutable double brakeUntilMs_ = -1.0e9, brakeSetMs_ = -1.0e9;
    mutable int brakes_ = 0;
    int brakeTicks_ = 0;
    // (3) whiff reduction: robust sim (when the opponent's path is unreliable, the hit must hold in both opponent models), no bait on an
    // airborne opponent, signature only for KO, no press on the landing tick, extra margin on the end lag window.
    bool simRobustOn_ = true, baitAirOn_ = false, sigKillOnly_ = true;
    double endLagSlackMs_ = 0.0, landGuardVy_ = 500.0;
    mutable bool simRobust_ = false;
    mutable int robustRejects_ = 0;
    int robustRejAll_ = 0, landGuards_ = 0, sigSkips_ = 0, baitAirSkips_ = 0;
    bool landGuardPrev_ = false, baitAirPrev_ = false;
    // (4) readable combo: after our hit, while the opponent is stunned, only a follow-up that hits before the stun ends (a real combo).
    bool advPreferOn_ = true;
    double advPreferMaxMs_ = 250.0;
    int chainLen_ = 0, chainMax_ = 0, chains_ = 0;
    std::string chainStr_;
    bool robustPrev_ = false;
    mutable bool robustSeen_ = false;
    // v8.22 directional air dodge (Standard type: 224 ms constant speed, speed is not clipped at the end; giris_yollari.md 7).
    bool dodgeDirOn_ = true, dodgeDirPrefer_ = true;
    double dodgeDirSpeed_ = 66.0, dodgeDirMultLo_ = 0.56, dodgeDirMultHi_ = 0.74, dodgeDirLenMs_ = 224.0;
    double dodgeDirSafe_ = 100.0, dodgeDirInSafe_ = 160.0, dodgeDirLookMs_ = 300.0, dodgeDirLatMs_ = 16.0;
    double dodgeDirEdgePad_ = 120.0;
    mutable double dirDodgeMs_ = -1.0e9, dirDodgeX0_ = 0.0;
    mutable int dirDodgeDx_ = 0, dirDodges_ = 0, dirDodgeIn_ = 0;
    bool dodgeDownOn_ = true;
    double dodgeDownY_ = 0.9;  // v8.36 y component of the down dodge (DodgeTypes, STATIC)
    mutable int dirDownDodges_ = 0;
    // v8.37 follow-up after dodge (dodgeDir chooses, update applies)
    bool dfolOn_ = true;
    double dfolMinGain_ = 20.0, dfolLeadMs_ = 32.0;
    mutable double dfolSetMs_ = -1.0e9;
    mutable int dfolDx_ = 0, dfolDy_ = 0, dfolPicks_ = 0;
    mutable std::uint32_t dfolInst_ = 0;
    mutable const char* dfolName_ = "none";
    bool dfolArmed_ = false, dfolCounted_ = false;
    double dfolUntil_ = -1.0e9;
    int dfolUsed_ = 0, dfolPunished_ = 0;
    mutable double dirEvalUsSum_ = 0.0, dirEvalUsMax_ = 0.0;
    mutable int dirEvalN_ = 0;
    // v8.37 spam reading
    struct SpamRec {
        std::uint32_t root;
        double t;
    };
    void noteSpam(double now, const Body& opp);
    bool spamOn_ = true, spamApproachOn_ = true, spamSpaceOn_ = true;
    int spamMinPrior_ = 2;
    double spamWindowMs_ = 15000.0, spamApproachGap_ = 70.0, spamApproachStop_ = 140.0, spamSpacePad_ = 30.0;
    std::deque<SpamRec> spamLog_;
    std::uintptr_t spamObj_ = 0;
    std::uint32_t spamRoot_ = 0, spamCurInst_ = 0, spamApproachInst_ = 0;
    int spamRootN_ = 0, spamCurPrior_ = 0;
    int spamSeen_ = 0, spamApproaches_ = 0, spamApproachUnsafe_ = 0, spamSpacings_ = 0;
    bool spamApproachPrev_ = false, spamUnsafePrev_ = false, spamSpacePrev_ = false;
    bool myDodgeDir_ = false;
    int dirDodgeSeen_ = 0;
    bool baitAttackOn_ = false;  // v8.22: bait strike (fast strike at a free opponent) off
    // v8.25 "rage" profile: constant pressure without waiting for an opening (bot.rage). At the end of the constructor it overrides the bait / chase /
    // distance settings; the movement layer (10a, waiting at the range edge) is also skipped.
    bool rageOn_ = false, rageAir_ = true;
    double rageRange_ = 90.0, rageGapMs_ = 350.0, rageWhiffGapMs_ = 250.0, rageHitMaxMs_ = 200.0;
    double rageDashMin_ = 380.0, rageJumpGapMs_ = 600.0;
    int ragePushes_ = 0, rageJumps_ = 0;
    bool ragePushPrev_ = false;
    // v8.24 chain attack: if the learned (latest - earliest hit) does not fit in a ground dodge, jump and throw an air dodge.
    HitSpan hitSpan_;
    bool chainJumpOn_ = true, evadeDashOn_ = true, offEntryOn_ = false, offDLightOn_ = false;
    double chainTailMs_ = 24.0, chainJumpMinMs_ = 90.0, chainLeadMs_ = 56.0;
    std::uint32_t chainJumpInst_ = 0, evadeNoInst_ = 0;
    int chainJumps_ = 0, evadeDashes_ = 0;
    mutable int chainSpots_ = 0;
    // v8.23 evade first: even while the dodge is ready, if the evasion sim finds a clean path, walk / jump; the dodge stays in reserve
    // (the auto-dodge frame sim asks again every round: if the path is clear it holds, otherwise it presses again).
    bool evadeOn_ = true, evadeAir_ = false, evadeMode_ = false, escDashAny_ = true;
    double evadeMinGap_ = 70.0, evadeUntil_ = -1.0e9, noDodgeSpacing_ = 160.0, dodgeDirLandMs_ = 140.0;
    std::uint32_t evadeInst_ = 0, evadeLogInst_ = 0;
    int evades_ = 0;
    mutable int dirLandGuards_ = 0;
    mutable double dirLandGuardMs_ = -1.0e9;
    // v8.20 finishing: (1) KO priority in the punish after a dodge with a longer hit ceiling, (2) Recovery / GroundPound
    // only as a KO move (in the air, over the stage, in a reliable opening).
    bool finisherOn_ = true;
    bool gpPunishOn_ = true;  // v8.30 bot.groundpound_punish
    mutable int gpPunishPicks_ = 0;
    double killPunishMaxMs_ = 380.0, finisherEdgePad_ = 60.0;
    int finisherTries_ = 0, killPunishSlow_ = 0;
    // v8.19: normal attack off in the "opponent dodge cooldown" opening (4 matches: 4/22 hits, 10 of the 18 whiffs were
    // punished). If the opponent is on the ground and the bait is ready it turns into a fast bait strike; the KO hunt runs separately.
    bool noDodgeAttackOn_ = false;
    bool noDodgeAirOn_ = false;   // v8.40: also when the opponent is airborne (false: normal attack only on a grounded opponent)
    int noDodgeAtk_ = 0;          // v8.40: normal attack window against an opponent whose dodge is on cooldown (edge)
    bool noDodgeAtkPrev_ = false;
    int noDodgeOff_ = 0, noDodgeToBait_ = 0;
    bool noDodgeOffPrev_ = false;
    // v8.18 edge guard: when the opponent is offstage, get off the edge, air attack offstage, return when the budget runs out.
    bool edgeOn_ = true, edgeUnarmed_ = false;
    double edgeOutMax_ = 400.0, edgeAboveMax_ = 600.0, edgeBelowMax_ = 350.0, edgeDepthMax_ = 300.0;
    double edgeMaxHitMs_ = 380.0, edgeBudgetMs_ = 450.0, edgeMaxOwnDamage_ = 150.0, edgeStandMargin_ = 30.0;
    int edgeChases_ = 0, edgeAttacks_ = 0, edgeJumpOffs_ = 0, edgeAborts_ = 0, edgeLeaves_ = 0;
    double edgeOffMs_ = 0.0;
    bool edgeOffPrev_ = false;
    double edgeLeaveMs_ = -1.0e9;
    // v8.33: edge waiting reasons (ms, reason -> duration) and leaving the edge while airborne. Source: 23 logs, in 322 of 513
    // "waiting at the edge" lines the bot was airborne; the decision to leave was given only while on the ground.
    mutable std::map<std::string, double> edgeWaitMs_;
    bool edgeAirLeaveOn_ = true;
    int edgeAirLeaves_ = 0;
    double edgeAirLeaveMs_ = -1.0e9;
    // v8.34: the offstage check was split in two. Drift: from the ballistic state after edge_guard_drift_ms
    // (looked at again every tick, short is enough); attack: from the state after edge_guard_budget_ms, with a jump reserve or, if
    // recovery was not used, with all jumps. Source: --edge-test (450 ms ballistic fall ~400 units; the check with 1 jump
    // in reserve was cancelled as soon as it left the stage: 2026-12-06 Bot Group, 9 exits / 7 cancels, 0 attacks).
    double edgeDriftMs_ = 150.0;
    bool edgeChaseJumpOn_ = true;
    int edgeChaseJumps_ = 0, edgeAtkBlocked_ = 0;
    // v8.34 ground attack edge check: if the move's body displacement (hitbox table ox, the furthest of the damage frames
    // + attack_ledge_pad) carries me off the ground it is not chosen (edge guard target excepted). Source: 2026-12-06
    // Bot Group: Katar side ground attack (power 258, vx -3733) and the Bow slide (318/320) made the bot fall off the edge.
    bool ledgeGuardOn_ = true;
    double ledgePad_ = 40.0;
    int ledgeSkips_ = 0;
    // v8.36 for offstage attacks, a return budget with the move's own duration
    bool edgeMoveBudgetOn_ = true;
    double edgeMoveBudgetPadMs_ = 50.0;
    int edgeMoveBudgetSkips_ = 0;
    // v8.36 a charged signature that spawns an object / the throw phase does not count as end lag
    bool spawnNoEndLag_ = true;
    mutable int spawnEndLagSkips_ = 0;
    bool sigPunishOn_ = true;
    int sigPunishPicks_ = 0;
    bool recOutsideOn_ = true;
    // v8.41: if gliding back is enough during recovery, the jump / recovery is saved.
    bool recDriftOn_ = true;
    double recDriftAbove_ = 60.0;   // must be at least this far above the main ground
    double recDriftMaxMs_ = 900.0;  // if the gliding landing takes longer than this, jump
    int recDriftHolds_ = 0;
    bool recDriftPrev_ = false;
    // v8.41: after a dash the bot must stay at least this far inside the edge (dash momentum was carrying it over the edge).
    double travelEdgeClear_ = 300.0;
    double edgeAirStandMargin_ = 200.0;  // v8.41: edge waiting margin while airborne
    double edgeSpentScale_ = 1.3;        // v8.41: out/below limit multiplier if the opponent's air options are used up
    bool comboOffGuardOn_ = true;        // v8.42: combo follow-up offstage with a return check
    int comboOffBlocked_ = 0;
    int recDodgeWaits_ = 0;
    bool killOpenOn_ = true;             // v8.42: in a weak opening, only try KO moves
    double killOpenMaxMs_ = 250.0;
    int killOpen_ = 0;
    bool koDiagOn_ = true;               // v8.45: when picking without a KO within KO range, why the KO moves were eliminated
    bool killJumpBaitOn_ = true;         // v8.45: KO attempt in a bait opening also with a jump-entry air move
    int koMissPicks_ = 0, koPicksInRange_ = 0;
    bool recWallOn_ = true;              // v8.43: during recovery, hold the main ground's side wall
    double recWallMaxGap_ = 450.0, recWallBelow_ = 100.0;
    bool recWallPrev_ = false;
    int recWallHolds_ = 0;
    bool airEndGuardOn_ = true;          // v8.43: return check at the end position of an air attack
    int airEndSkips_ = 0;
    bool hornOn_ = true;                 // v8.42: try to play the horn (SpawnBotFlyby)
    std::string hornName_ = "SpawnBotFlyby";
    double hornCheckMs_ = 600.0;
    int hornKey_ = 0;                    // 0 light, 1 heavy, 2 neither worked (throw)
    bool hornPending_ = false, hornWorks_ = false;
    bool hornPendingSaid_ = false;       // v8.44: waiting line once per key press (2026-12-07: 155 lines in 600 ms)
    double hornPressMs_ = -1.0e12;
    std::uint32_t hornPrevAttack_ = 0;
    int hornTries_[2] = {0, 0}, hornOk_[2] = {0, 0};
    bool recDodgeWaitPrev_ = false;
    int travelEdgeSkips_ = 0;
    double recOutsideClear_ = 60.0;
    long long recOutsideHolds_ = 0;
    // v8.34 recovery direction simulation (recoverDir); counters are ticks.
    bool recSimOn_ = true;
    int recDirPrev_ = 0;
    long long recSimFlips_ = 0, recSimNone_ = 0;
    // nullptr if the target is suitable, otherwise the reason (same conditions as edgeTarget).
    const char* edgeReject(const Body& me, const Body& opp, const World& w) const;
    // From this state (pressed toward the stage), can we land on the stage with the given number of air jumps (recovery / air
    // dodge / wall not counted: reserve).
public:
    static bool canReturn(const World& w, PState s, int jumpsLeft);
    // v8.34: time to land on the stage (ms, -1 = cannot land). fixedHold 0: pressed toward the stage center in every jump phase;
    // -1/+1: always pressed in that direction. Recovery direction: both directions are tried, the one that lands (the previous one if tied); 0 if neither lands.
    static double returnMs(const World& w, PState s, int jumpsLeft, int fixedHold);
    // v8.46 transition to a target (item on a separate ground / island)
    static double reachSegMs(const World& w, PState s, int airJumps, bool jumpNow, double goalX, const Segment& tg,
                             double lvlMargin = 30.0, std::vector<PathPt>* trace = nullptr);
    static int transitHoldRule(double x, double y, double goalX, const Segment& tg, double lvlMargin);
    // v8.46 transition rule (shared by sim and application): no horizontal direction below the level; while falling below the level and
    // not about to land on the target, do not jump.
    static bool transitJumpRule(double x, double y, double vy, const Segment& tg, double lvlMargin);
    bool transitStep(double now, const Body& me, const Body& opp, const World& w, int jumpsLeft, Pad& pad);
    void pickProgress(double now, const Body& me);
    static int recoverDir(const World& w, const PState& s, int jumpsLeft, int prev, double* landMs = nullptr);

private:
    // Whether it is a suitable target for the opponent edge guard (offstage, near the edge, not too far below / above).
    bool edgeTarget(const Body& me, const Body& opp, const World& w) const;
    // v8.17 empty dodge measurement (trackDodgeUse).
    bool emptyOn_ = true;
    double emptyMargin_ = 40.0;
    std::uint32_t obsInst_ = 0, obsPower_ = 0;
    double obsGap_ = 1.0e9, obsGapT_ = -1.0, obsDodgeAt_ = -1.0, obsDodgeX_ = 0.0, obsDodgeY_ = 0.0;
    int obsFrames_ = 0;
    bool obsDodged_ = false, obsSdPrev_ = false;
    int dodgeNeeded_ = 0, dodgeEmpty_ = 0, dodgeUnmeasured_ = 0;
    double emptyGapSum_ = 0.0;
    void closeDodgeObs();
    // v8.16: fast landing (no aimless floating in the air) + air / ground time measurement.
    bool landOn_ = true;
    double landMinHeight_ = 60.0, landOppAbove_ = 80.0, landClearDx_ = 220.0;
    bool landPrev_ = false;
    int landFasts_ = 0;
    double landFastMs_ = 0.0, airMs_ = 0.0, groundMs_ = 0.0, lastStepMs_ = -1.0e12, stepDt_ = 0.0;
    int wallStale_ = 0;
    bool wallStalePrev_ = false;
    // v8.16 KO hunt: while the opponent's dodge is on cooldown (time since start + hit < the shortest measured
    // cooldown), a longer hit ceiling only for moves that cross the KO threshold.
    bool killFishOn_ = true, killFishNeedsDodge_ = false;
    double killFishMaxMs_ = 420.0, oppCdMinMs_ = 1200.0;
    int killFish_ = 0;
    // v8.15 combo: hit advantage book + combo starter priority.
    AdvBook adv_;
    bool advOn_ = true;
    bool starterOn_ = true;
    double starterSlackMs_ = 48.0;
    int starterMinN_ = 2;
    int starterPicks_ = 0, starterHits_ = 0, advSamples_ = 0;
    // Quick repeat lock: if a (previous power, next power) pair pressed as soon as the previous attack ended was never processed,
    // that move is not chosen for quick_lock_ms. The (processed, not processed) counters are kept within the session.
    bool quickOn_ = true;
    double quickWinMs_ = 80.0, quickLockMs_ = 250.0;
    int quickMinFail_ = 2;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<int, int>> quick_;
    double ownEndMs_ = -1.0e12;
    std::uint32_t ownEndPower_ = 0;
    int quickLockSkips_ = 0;
    bool quickLockPrev_ = false;
    // Opponent dodge diagnosis (derived state): start / cooldown end, in game clock.
    std::uintptr_t oppDodgeObj_ = 0;
    std::uint32_t oppDodgeStartSeen_ = 0;
    bool oppDodgeFresh_ = false;
    double oppDodgeRiseMs_ = 0.0;
    int oppDodges_ = 0, oppCdN_ = 0;
    double oppCdMin_ = 1.0e9, oppCdMax_ = 0.0;
    bool pickDropOn_ = true;       // if the weapon is on a lower level, drop from the platform / off the edge
    int killSlow_ = 0;
    double killNeed(const Move& m, const Body& opp, const MoveTable& mt, int face) const;

    // Learned combos (bot.combo_*): in a combo context (the opponent stunned by our last hit), among the fitting moves the one with the
    // highest success rate + exploration bonus is chosen; a follow-up that has hit many times at the same position is tried even if the
    // geometry does not fit.
    ComboBook book_;
    // v8.41 guide combo prior (config/bot_guide_combos.csv, tools/guide_combos.py, research/rehber/): weapon +
    // previous type + next type -> true (no dodge window in the source) / string. Pseudo tries are added to the book score.
    struct GuideCombo { bool isTrue = false; int src = 0; double maxDmg = -1.0; };
    std::map<std::tuple<std::string, std::string, std::string>, GuideCombo> guide_;
    bool guideOn_ = true;
    double guidePrior_ = 4.0, guideTrueRate_ = 0.85, guideStringRate_ = 0.35;
    int guideTries_ = 0, guideHits_ = 0, guideTrueTries_ = 0, guideTrueHits_ = 0;
    const GuideCombo* guideFor(const std::string& weapon, const std::string& prevKind, const std::string& nextKind,
                               double oppDmg) const {
        const auto it = guide_.find(std::make_tuple(weapon, prevKind, nextKind));
        if (it == guide_.end()) return nullptr;
        if (it->second.maxDmg >= 0.0 && oppDmg > it->second.maxDmg) return nullptr;
        return &it->second;
    }
    bool comboOn_;
    double comboExplore_;    // exploration bonus: explore / sqrt(n + 1)
    double comboCpuWeight_;  // how many of our own hits a follow-up seen on the CPU counts as
    double comboPosTol_;     // at most this far from the learned position (units)
    double lastComboSaveMs_ = -1.0e9;
    std::uint32_t lastOwnHitInst_ = 0, lastOwnHitPower_ = 0;
    std::string lastOwnHitKind_;
    int comboTries_ = 0, comboHits_ = 0, comboLearned_ = 0, cpuCombos_ = 0;
    // CPU follow-up observation: the opponent attack that last hit us and whether we were stunned at that moment.
    std::uint32_t meHitBy_ = 0;
    bool meWasStunned_ = false;
    std::uint32_t cpuHitPower_ = 0;
    std::string cpuHitKind_, cpuHitWeapon_;
    double cpuHitMs_ = -1.0e9;
    double oppStartFx_ = 0.0, oppStartRy_ = 0.0;  // our position when the opponent's attack started (relative to its facing)
    // The opponent's state when its attack started (escape simulation: the attacker's frame table is relative to this point).
    double oppAtkX_ = 0.0, oppAtkY_ = 0.0, oppAtkVx_ = 0.0, oppAtkVy_ = 0.0;
    bool oppAtkAir_ = false;
    int oppAtkFace_ = 1;
    // Escape simulation (v8.5): against an attack coming when there is no dodge, candidate paths (direction / fast fall / jump / dash)
    // are tried against the opponent's frame-by-frame hitbox; the largest gap (minus cost) is chosen.
    bool escSimOn_ = true;
    double escDriftRate_ = 0.35;   // units/ms: slack for the attacker's drift during the attack, since the start
    double escDriftCap_ = 150.0;   // cap of the slack
    double escJumpCost_ = 40.0;    // cost of spending an air jump (units of gap)
    double escTowardCost_ = 25.0;  // cost of moving toward the opponent
    double escHorizonMs_ = 700.0;  // hitbox frames this many ms from now
    std::uint32_t escInst_ = 0;    // opponent attack instance of the last escape decision (for the counter)
    int escSims_ = 0, escPicks_[4] = {0, 0, 0, 0};  // number of decisions; choices: direction, fast fall, jump, dash
    bool escapeSim(double now, const Body& me, const Body& opp, const World& w, bool offstage, int side, Pad& pad,
                   std::string& why);
    // Hit ceiling (v8.5): by opening, the longest from press to hit (ms). <= 0 off.
    double maxHitStunMs_ = 0.0;
    double maxHitFreeMs_ = 200.0;
    bool capSkipPrev_ = false;
    int capSkips_ = 0;
    // Picking up weapons (v8.6). Source: v8 + v8.1 + v8.2 logs; 25% / 44% / 31% of the match time unarmed, longest 26.5 s
    // (the old rule did not go for the weapon when the opponent was closer than 350). Crate -> weapon 10/10, non-crate item -> gadget 5/6.
    bool pickupPriority_ = true;        // go for the weapon even when the opponent is close (if it is not attacking, not in the way)
    double pickupFreeDx_ = 350.0;       // if the opponent is farther than this (|dx|), always go for the weapon (v8.5 rule)
    double pickupPassDx_ = 80.0;        // if the weapon is this far in front of / behind the opponent, "opponent in the way"
    double pickupNonCrateCost_ = 600.0; // distance cost added to a non-crate item (mostly gadgets)
    bool pickupInEscape_ = true;        // when escaping, pick up the weapon if we are over it
    double escPickBonus_ = 20.0;        // gap bonus for the candidate toward the weapon in the escape simulation
    bool unarmedStrict_ = true;         // when unarmed (while a weapon exists), do not attack in weak openings
    bool pickOk_ = false, pickCrate_ = false;
    int pickCount_ = 0;  // v8.38 number of items on the stage (choosePickup)
    // v8.46 transition to a target + ban on stuck items
    bool transitOn_ = true, transitPrev_ = false;
    double transitLevel_ = 30.0;  // bot.transit_level_margin
    int transits_ = 0, transitJumps_ = 0, transitGround_ = 0, transitNoReach_ = 0;
    double pickStuckMs_ = 3500.0, pickBanMs_ = 9000.0;
    double pickTrackX_ = 0.0, pickTrackY_ = 0.0, pickTrackMs_ = -1.0e12, pickBest_ = 1.0e18, pickBestMs_ = 0.0;
    double pickBanX_ = 0.0, pickBanY_ = 0.0, pickBanUntil_ = -1.0e12;
    int pickBans_ = 0;
    // v8.38 drop from a platform + weapon refusal
    bool dropOn_ = true, dropPrev_ = false;
    double dropMinDy_ = 100.0, dropHotDx_ = 400.0;
    int drops_ = 0;
    // v8.39 KO on bait + local combo book + opponent read
    bool killBaitOn_ = true, comboLocalOn_ = true, readOn_ = true, readStunPrev_ = false;
    int killBaitPicks_ = 0, comboLocalMin_ = 2, readMinN_ = 5;
    double comboLocalWeight_ = 10.0, readExitMs_ = 350.0, readDodgeRate_ = 0.4, readTailMs_ = 0.0, readWatchUntil_ = -1.0;
    std::map<std::tuple<std::string, std::uint32_t, std::uint32_t>, std::pair<int, int>> localCombo_;
    // v8.48 move book: move filter while the human opponent is free + live record (Bot.cpp tryAttack / finishOwn).
    MoveBook moveBook_;
    bool moveBookOn_ = true, moveBookLearn_ = true;
    int moveBookMinN_ = 3;
    double moveBookPunW_ = 2.0, moveBookMinNet_ = 0.05, moveBookPriorK_ = 2.0, moveBookPunMs_ = 700.0;
    double moveBookPopHit_ = 0.47, moveBookPopWpun_ = 0.13;  // prior: population rate of free tries
    double meHitMs_ = -1.0e12, moveBookLogMs_ = -1.0e12;
    struct MovePend {
        std::string weapon, kind, cls, dist;
        double atMs = 0.0, untilMs = 0.0;
        bool hit = false;
    };
    std::vector<MovePend> movePend_;
    std::map<std::tuple<std::string, std::string, std::string, std::string>, MoveStat> moveLocal_;  // this opponent
    int moveBookAdds_ = 0, moveBookWpun_ = 0, moveBookBlockAtk_ = 0, moveBookBlockNoAtk_ = 0;
    std::map<std::string, std::pair<int, double>> moveBookBlockBy_;  // "weapon move distance" -> (events, last ms)
    void moveBookResolve(double now, bool flushAll);
    void moveBookCommit(const MovePend& p, bool pun);
    std::uintptr_t readObj_ = 0;
    int readExit_[4] = {0, 0, 0, 0};
    mutable int readTailUses_ = 0;
    bool climbOn_ = true, climbing_ = false, climbAbove_ = false;
    double climbMinDy_ = 300.0, climbMaxDx_ = 900.0, climbStartDx_ = 300.0, climbApexVy_ = 150.0, climbClear_ = 10.0;
    double climbMaxMs_ = 2500.0, climbStartMs_ = -1.0e9;
    int climbs_ = 0, climbReached_ = 0, climbAirJumps_ = 0, climbAirTotal_ = 0;
    bool denyOn_ = true, denyPrev_ = false, denySkipPrev_ = false;
    double denyDeadMs_ = 4700.0, denyRunSpeed_ = 1100.0, denyEdgeIn_ = 60.0, denyThrowMs_ = 400.0;
    double oppDeadSinceMs_ = -1.0, lastDenyThrowMs_ = -1.0e9, denyCheckMs_ = -1.0;
    int denyGotAt_ = 0;
    int denyCountAt_ = 0, denyRuns_ = 0, denyThrows_ = 0, denyStayed_ = 0, denyNoTime_ = 0;
    double pickX_ = 0.0, pickY_ = 0.0;
    double unarmedSinceMs_ = -1.0, unarmedTotalMs_ = 0.0, unarmedLongestMs_ = 0.0;
    int unarmedStints_ = 0, pickPresses_ = 0, pickGot_ = 0, pickBlocked_ = 0, unarmedWeakSkips_ = 0;
    bool pickBlockedPrev_ = false, unarmedWeakPrev_ = false;
    double pickPressMs_ = -1.0e9;
    void choosePickup(const Body& me, const World& w, const std::vector<Item>& items);
    // End-of-dodge escape (v8.7). Source: v8 + v8.1 + v8.2 logs, in 9 of the 82 verified dodges the same attack hit after the
    // dodge ended (ground 5/21, air 4/61); the hit came 0-70 ms after the dodge end. At step 3 the bot decided to escape ~30 ms before the
    // dodge ended, but the next tick set the "dodge in progress" direction to (0,0): the escape direction
    // disappeared until the dodge ended. Now the decision is held until the end of the dodge.
    bool endEscOn_ = true;
    double endEscUntil_ = -1.0e9;
    int endEscDx_ = 0, endEscDy_ = 0;
    std::string endEscWhy_;
    int endEscHolds_ = 0;
    double escDelayMs_ = 0.0;  // escape() / escapeSim: path and jump press after this long (dodge in progress)
    void trackUnarmed(double now, const Body& me);
    bool learnedFits(const Move& m, const Body& me, const Body& opp, int face) const;

    // Frame-by-frame simulation (bot.sim*; research/hitbox.md, research/fizik_tahmin.md): the opponent's path is predicted with physics
    // (Predict: stunned / in the air; on the ground while free, constant velocity + max_predict_ms, better in measurement), every hitbox
    // tick of the move is tested with a capsule test against the opponent's body at that moment; the first hit tick within the window is
    // chosen. Moves not in the table (projectiles) use the old fits().
    HitboxTable hit_;
    bool simOn_ = false;
    double simShrink_ = 10.0;   // margin subtracted from the capsule radius sum (prediction error)
    double simFreeAirMs_ = 300.0;  // horizon within which the path prediction is trusted for a free (not stunned) airborne opponent
    int simAttacks_ = 0, simHits_ = 0, simLateAttacks_ = 0, simLateHits_ = 0;
    const World* world_ = nullptr;
    double pathNow_ = -1.0e9;
    std::vector<PathPt> oppPath_, mePath_;
    bool oppPathTrust_ = false;  // opponent stunned / dodging: the path prediction is fully trusted
    PState toPState(const Body& b) const;
    void buildPaths(double now, const Body& me, const Body& opp);
    static void pathAt(const std::vector<PathPt>& path, const Body& b, double tMs, double& x, double& y, double& vx,
                       double& vy);
    void oppAt(double tMs, const Body& opp, double& x, double& y) const;
    void oppAtAlt(double tMs, const Body& opp, double& x, double& y) const;  // v8.21 second opponent model

    // Entry paths (Phase 2; research/giris_yollari.md, config/bot_entry_paths.csv). Direct: plain press. Dash: ground
    // dash + ground attack. Jump: on the ground Dir+Jump+Light on the same tick (air attack T0+48). JumpLate: Jump, air
    // attack T0+T_atk. AirJump: in the air Dir+Jump+Light (T0+48). DashJump: Dodge, Jump T0+16, air attack
    // T0+48. FastFall: Down held in the air, DAir T0+64. T0 = the tick at which the first press is seen in the game (press + 16 ms).
    enum class Entry { Direct = 0, Dash, Jump, JumpLate, AirJump, DashJump, FastFall, Count };
    static const char* entryName(Entry e);
    // Our body at the moment the attack starts (according to the path).
    struct Approach {
        Entry entry = Entry::Direct;
        double tA = 0.0;                     // attack start (ms, from now)
        double x = 0.0, y = 0.0, vx = 0.0, vy = 0.0;  // foot and velocity at that moment (units/s)
        bool air = false;
        double landMs = 1.0e9;               // the air attack lands and ends at this moment (ms, from now)
        double h = 0.0;                      // depth of the ground below the foot at the attack press (0 on the ground, 1e5 if none)
        const std::vector<PathPt>* slide = nullptr;  // body path without the attack for a ground attack (dash slide)
        int dir = 0;                         // path direction (dash / held horizontal direction), 0 = none
        double tAtkRel = 0.0;                // JumpLate: moment of the attack press relative to T0
        bool clipFloor = false;              // v8.30: the attack ends when the body (table oy) exceeds the ground depth (h)
    };
    Approach directApproach(double tA, const Body& me) const;
    // First hitbox tick that hits within [tMin, tMax] (ms, from now) or -1. rx, ry: where the target's foot is relative
    // to the attacker's foot at that moment. late: not the first hitbox tick.
    double simHitFrom(const std::vector<HitFrame>& fr, const Approach& ap, const Body& opp, int face, bool run,
                      double tMin, double tMax, double& rx, double& ry, bool& late) const;
    EntryTable entries_;
    bool entryOn_ = false;  // dash / dash-jump body tables loaded
    bool jumpOn_ = false;   // jump / air jump / fast fall paths (with Predict)
    std::vector<double> jumpLateMs_;  // JumpLate T_atk options (relative to T0)
    int entryTries_[static_cast<int>(Entry::Count)] = {};
    int entryHits_[static_cast<int>(Entry::Count)] = {};
    std::vector<PathPt> slideTmp_;   // for the Dash path (recomputed per tryAttack)
};

class Controller {
public:
    Controller(Process& proc, const Config& cfg);
    bool configured() const { return configured_; }
    const std::string& keyNote() const { return keyNote_; }
    bool on() const { return on_; }
    void setOn(bool on, double now);
    // v8.55 botless auto attack: while the bot is off the user plays, and the attack key is pressed at a suitable moment.
    bool assist() const { return assist_; }
    void setAssist(bool on, double now);
    // v8.55 --assist-test: assist decision with synthetic bodies (no key is sent). The chosen attack note or "-".
    std::string assistProbe(double now, const Body& me, const Body& opp, const World& w, int hx, int hy);
    void assistEval(double now, const Body& me, const Body& opp, const World& w, const std::vector<PathPt>& meTrue,
                    const std::vector<PathPt>& oppTrue, const std::vector<std::uint8_t>& oppDodge, std::string& out) {
        world_ = w;
        brain_.assistEval(now, me, opp, world_, moves_, meTrue, oppTrue, oppDodge, out);
    }
    // Every round in the main loop (after the detector poll). foreground: whether the game is in the foreground.
    void update(double now, EntityAttackDetector* ent, const MatchTracker& match, bool foreground);
    // Right before auto-dodge presses the dodge: release the bot's direction keys (direction + dodge must not become a dash).
    // v8.22: if it returns true, the bot is holding the direction itself for a directional dodge (direction guard does not release the keys).
    bool beforeDodge(double now, double holdMs);
    void shutdown() {
        pad_.releaseAll();
        brain_.saveCombos(0.0, true);
        rec_.close();
    }
    // Asked before auto-dodge presses (every poll, on the first press). Press = press, Veto = this attack does not
    // reach us (hold the dodge back), Hold = the first phase does not reach but a later phase of the whiff chain may hit (delay).
    // why is always filled in (geometry: logged at the press). keepAliveMs: keep the threat alive this long.
    // The values are the same as EntityAttackDetector::FireCall.
    // PressNow: the hit time planned by the opponent CPU (brain D5O.v5w) was read, the learned timing is not waited for.
    // Wait: our own stun (hitstun / knockback): the game does not process a dodge, it is pressed when the stun ends (no delay ceiling).
    // hitInMs: if it is known how many ms from now the hit will come (CPU plan / first damage of the table), otherwise -1.
    // HoldCharge: delay until the charge is released (or until the first damage of the release phase); the learned delay
    // ceiling is not applied (the opponent chooses the charge time).
    enum class DodgeCall { Press = 0, Veto = 1, Hold = 2, PressNow = 3, Wait = 4, HoldCharge = 5 };
    DodgeCall dodgeCall(double now, std::uint32_t power, std::uintptr_t obj, double sinceMs, double learnedMaxDist,
                        std::string& why, double& keepAliveMs, double& hitInMs) const;
    // According to the power table, the latest this power can first hit after the attack start (charge time + release /
    // whiff chain included); -1 if unknown. The detector keeps the pending threat alive for this duration.
    double hitHorizonMs(std::uint32_t power) const;
    // v8.24: the detector's learned hit interval (see Brain::HitSpan); also given to Brain.
    void setHitSpan(Brain::HitSpan f) {
        hitSpan_ = f;
        brain_.setHitSpan(std::move(f));
    }
    // Dry run: decisions are made and logged but no key is sent (probe botdry).
    void setDry(bool d) { dry_ = d; }
    // v8.26: visual layer window (if absent nothing is published).
    void setView(vis::View* v) { view_ = v; }
    void setEsp(vis::Esp* e) { esp_ = e; }
    void setDirectionGuard(::DirectionGuard* g) { brain_.setGuard(g); }  // v8.61 assist automatic turn-around
    void closeRecord() { rec_.close(); }

private:
    static double gapOf(const Config& cfg) { return cfg.f64Or("bot.release_gap_ms", 35.0); }
    bool readBody(EntityAttackDetector* ent, std::uintptr_t obj, Body& b);
    bool gateAllows(double now, EntityAttackDetector* ent, const MatchTracker& match);
    std::string readString(std::uintptr_t strObj) const;
    std::optional<std::uintptr_t> ptr(std::uintptr_t a) const;
    void readItems(double now, std::uintptr_t game);

    Process& proc_;
    KeyMap keys_;
    Pad pad_;
    Brain brain_;
    WorldReader worldReader_;
    MoveTable moves_;
    bool configured_ = false;
    std::string keyNote_;
    bool on_ = false;
    bool assist_ = false;  // v8.55 auto attack (while the bot is off)
    // v8.58: the physical keys the assist reads: bhKeybinds.sol slot 1 / 2 / 3 (+ mouse: left click light, right click heavy).
    // The bot presses only slot 1; the user mostly plays with slot 2 (WASD).
    std::vector<std::uint16_t> assistVks_[kActCount];
    int assistMismatch_ = 0, assistMatch_ = 0;
    bool active_ = false;  // gate + focus + match: is it really playing
    bool dry_ = false;
    std::string blockWhy_;
    double gateCheckedMs_ = -1.0e9;
    bool gateOk_ = false;
    std::string gateWhy_;
    World world_;
    std::string worldWhy_;
    std::vector<Item> items_;
    double itemsMs_ = -1.0e9;
    Recorder rec_;  // v8.33 frame recording
    void recordRow(double now, const Body& me, const Body& opp, int nOpp);
    mutable std::map<std::uintptr_t, std::string> strCache_;
    double velScale_ = 24.0;
    std::uint32_t loggedHero_ = 0;
    // v8.27 game clock: if the primary field (off_game_clock) reads 0, the first non-zero of the off_game_clock_alt candidates is
    // used. Verified with our own dodge start (rising edge of start): |clock - start| is logged.
    std::vector<std::uint64_t> clockAlt_;
    int clockSrc_ = -2;  // -2 not yet, -1 primary, >= 0 fallback index
    int clockChecks_ = 0, clockOk_ = 0;
    double clockErrMax_ = 0.0;
    std::uint32_t clockPrevMyStart_ = 0;
    std::string loggedWeapon_;
    // The bodies of the last step (the dodge-hold decision is given in the detector poll, before the bot step).
    Body lastMe_, lastOpp_;
    bool lastOk_ = false;
    bool vetoOn_ = true;
    double hurtHalfW_ = 35.0;
    double hurtH_ = 150.0;
    double hitboxDy_ = -80.0;
    // Hold-back / delay margins (config bot.veto_*; [INFERENCE]: until the impulse model arrives, wide margins by
    // move type). x: horizontal, up/down: how far up / down the attacker can go.
    struct VetoSlack {
        double x = 90.0, back = 60.0, up = 120.0, down = 120.0;
    };
    static VetoSlack slackOf(const Config& cfg, const char* key, VetoSlack def);
    VetoSlack slackBase_, slackRecovery_, slackGroundPound_, slackDownAir_, slackHeavy_;
    double chainSlackX_ = 350.0;    // extra horizontal margin for the later phase of the whiff chain (not in the hitbox table, it is thrown)
    double pressLeadMs_ = 110.0;    // press this long before the delayed phase (the dodge starts ~20 ms later, lasts 288 ms)
    // v8.17 frame-by-frame threat test in the dodge decision (bot.dodge_sim*).
    bool dodgeSimOn_ = true;
    double dodgeSimMargin_ = 40.0;     // if the effective gap is larger than this the attack counts as not hitting
    double dodgeSimProjExtra_ = 40.0;  // extra margin for projectile rows
    bool dodgeSimProj_ = true;         // the sim also decides for powers containing a projectile row
    // v8.21: if I keep running it hits, if I stop it does not -> brake instead of dodging (bot.dodge_brake*); if the opponent state
    // has not been updated yet (first round of the attack) the decision is left to the next round (bot.dodge_stale_wait_ms).
    bool dodgeBrakeOn_ = true;
    double dodgeBrakeMargin_ = 80.0;
    double dodgeStaleWaitMs_ = 24.0;
    mutable int brakeVetoes_ = 0, staleWaits_ = 0;
    // v8.34: the learned far-hit exception only within the learned hit time window (bot.veto_learned_window).
    bool learnedWindowOn_ = true;
    mutable int learnedLateVetoes_ = 0;
    bool tableEndOn_ = true;
    double tableEndSlackMs_ = 0.0;
    mutable int tableEndVetoes_ = 0;
    // v8.43 dodge timing for a dash (long active move without a table)
    bool dashTimingOn_ = true;
    int dashMinActiveFr_ = 18;
    double dashContact_ = 150.0, dashMinClose_ = 600.0;
    mutable int dashHolds_ = 0;
    mutable std::uint32_t lastDashHoldPower_ = 0;
    mutable double lastDashHoldMs_ = -1.0e12;
    // v8.36 target selection (2v2)
    bool tgtSmartOn_ = true;
    double tgtKeepBonus_ = 150.0, tgtStunBonus_ = 200.0, tgtMateBonus_ = 100.0, tgtMateRange_ = 500.0;
    std::uintptr_t tgtObj_ = 0;
    double tgtSinceMs_ = 0.0;
    int tgtSwitches_ = 0, tgtQuickSwitches_ = 0;
    // v8.22: the last call of dodgeCall (for beforeDodge direction selection) and the adapted press time.
    mutable std::uint32_t lastCallPower_ = 0;
    mutable double lastCallSince_ = 0.0, lastCallMs_ = -1.0e9;
    // v8.26 visual layer: publishVis publishes a frame at most every 16 ms; watchVis reads the bodies while the bot is off.
    void publishVis(double now, const Body& me, const Body& opp, const SelfDodge& sd, const Threat& th, bool botOn,
                    const std::string& note);
    void publishIdle(double now, const std::string& why);
    void watchVis(double now, EntityAttackDetector* ent, const MatchTracker& match, const std::string& note);
    vis::View* view_ = nullptr;
    double visMs_ = -1.0e9, visWatchMs_ = -1.0e9;
    // v8.31 in-game ESP
    vis::Esp* esp_ = nullptr;
    std::optional<std::uint64_t> offGameCam_, offCamView_;
    std::vector<Body> visFoes_;  // all the opponents read last (damage included)
    bool visWanted() const;
    bool readGameCam(std::uintptr_t game, vis::Frame& f) const;
    void visFighterExtra(const Body& b, vis::Fighter& o) const;
    Brain::HitSpan hitSpan_;         // v8.24
    mutable int chainLeads_ = 0;     // v8.24: number of attacks extended with the learned late hit press time
    mutable double chainLeadAtMs_ = -1.0e9;
    bool leadAdaptOn_ = true;
    double pressLeadMinMs_ = 56.0, leadTailMs_ = 32.0;
    double pressLeadMinHumanMs_ = 0.0;  // v8.47: adapted press floor against a non-CPU opponent (0 = pressLeadMinMs_)
    mutable int leadHumanFloors_ = 0;
    mutable int leadAdapts_ = 0;
    mutable double leadAdaptMs_ = -1.0e9;
    mutable double brakeVetoMs_ = -1.0e9, staleWaitMs_ = -1.0e9;
    bool stunWaitOn_ = true;        // the dodge is delayed while we are stunned (bot.dodge_wait_in_stun)
    double stunWaitMinMs_ = 24.0;   // if the remaining stun is shorter than this, do not wait (the press is processed when the stun ends)
    const EntityAttackDetector* entSeen_ = nullptr;  // for the defense summary (same thread: poll -> update)
    void logDefense(const char* why) const;
    // v8.49b legit taunt/emote
    std::uint16_t legitTauntStartVk_ = 0;   // match start greeting key (0=off)
    std::uint16_t legitTauntEndVk_ = 0;      // match end gg key (0=off)
    std::uint16_t legitTauntKillVk_ = 0;     // taunt key after a kill (0=off)
    double legitTauntKillRate_ = 0.0;         // kill taunt probability (0.0-1.0)
    double legitTauntPendMs_ = -1.0;          // scheduled taunt fire time (ms), -1 = none
    std::uint16_t legitTauntPendVk_ = 0;      // key to fire
    double legitTauntHeldUntil_ = -1.0;       // time until which the key is held
    bool legitTauntResultSent_ = false;       // whether gg was sent in this match
    bool legitTauntStartSent_ = false;        // whether the greeting was sent in this match
    bool legitTauntLastOppDead_ = false;      // tracking the opponent's death
    int legitTaunts_ = 0;                     // total taunt counter
    std::uint32_t tauntRng_ = 0xB5297A4Du;    // LCG specific to Controller
    int tauntRnd(int lo, int hi) {
        tauntRng_ = tauntRng_ * 1664525u + 1013904223u;
        if (hi <= lo) return lo;
        return lo + static_cast<int>((tauntRng_ >> 8) % static_cast<std::uint32_t>(hi - lo + 1));
    }
    void legitTauntSchedule(double atMs, std::uint16_t vk);
    void legitTauntTick(double now);
    bool respawnWaitOn_ = true;     // the dodge is delayed in the respawn / KO state (other than state 0/5/6) (bot.dodge_wait_in_respawn)
    double holdExtraMs_ = 120.0;    // wait if the first damage is farther than pressLead + this (late-frame heavy attacks)
    double learnedSlack_ = 80.0;    // margin added to the farthest measured hit start
    int chargeMinFrames_ = 5;       // if the first damage after the charge release is at least this many frames, wait during the charge
    double releaseLeadMs_ = 50.0;   // in the release phase press this long before the first damage
    bool chargeHoldCap_ = false;    // true: the learned ceiling is also applied to the charge delay (v8.13 behavior)
    bool chargeFastTable_ = true;   // charge released quickly: press by the uncharged first damage time (false: +0 ms)
    bool noMoveTiming_ = true;      // power not in the move table: time it with the power table frames
    bool phaseLog_ = true;          // log the opponent's attack phase transitions and the phase at the moment we are hit
    std::optional<std::uint32_t> lastHitBySeen_;
    // v8.15: when off_dodge_active is UNSET the dodge state is derived from the start + len fields.
    bool oppDodgeDerive_ = true;
    std::optional<std::uint64_t> offDodgeLen_;
    // Rising edge of the start field per body (local clock): if the game clock is not on the same base as start
    // (offline) the elapsed time is counted from here.
    struct DodgeEdge {
        std::uint32_t start = 0;
        double riseMs = -1.0e12;
        double lastMs = -1.0e12;
        bool seen = false;
    };
    std::map<std::uintptr_t, DodgeEdge> dodgeEdge_;
    int dodgeClockUsed_ = 0, dodgeEdgeUsed_ = 0;
    // The opponent's current attack phase (the power id changes phase by phase): whether the charge was released, where in the chain.
    std::uintptr_t phObj_ = 0;
    std::uint32_t phInst_ = 0, phPower_ = 0;
    double phSinceMs_ = -1.0e9;
    // The hit the opponent CPU planned for this attack (captured from D5O on the tick the attack starts).
    std::uint32_t cpuInst_ = 0;
    std::uint32_t cpuHitGame_ = 0;
    std::uint32_t cpuPower_ = 0, cpuSub_ = 0;
    std::uint32_t seenInst_ = 0, seenRoot_ = 0;  // the opponent's last attack instance and its first seen power
    double seenInstMs_ = -1.0e9;
    bool seenDone_ = true;
    int cpuLogged_ = 0;
    bool usePlan_ = true;
    int planStats_[3] = {0, 0, 0};  // plan captured, no plan (human / late), plan power did not match
    // In the hitbox window [t0, t1] (ms from now), can the attacker's hitbox (+margin) cut my body?
    // Along the attacker's facing axis, assuming constant relative velocity. If it cannot, the reason is written to why.
    bool canReach(const Move& m, const Body& me, const Body& opp, double t0, double t1, const VetoSlack& s,
                  std::string& why) const;
    const VetoSlack& slackFor(const Move& m) const;
    // Effective reach decision: position / direction / forward velocity at the moment the attack started (the current ones if not captured).
    struct Ref {
        double x = 0.0, y = 0.0, fwdV = 0.0;
        double vy = 0.0;   // the attacker's vertical velocity (units/s, down +) at the reference moment
        double age = 0.0;  // ms from the reference to now (start reference: since the attack press)
        int face = 1;
        bool start = false;
    };
    Ref refOf(double now, const Body& opp, const Body& me) const;
    // The farthest tip up to the first damage or the last damage, by the attacker's forward velocity (standing / running / dash).
    static double fwdReach(const EffReach& R, double fwdV, bool first);
    // During [t0, t1] (ms from now), can my body (145x160) enter the effective hitbox coverage?
    bool effReachOk(const EffReach& R, const Move* m, const Body& me, const Ref& ref, double t0, double t1,
                    double reachFwd, std::string& why) const;
    bool useEff_ = true;
    double vetoHurtHalfW_ = 72.5, vetoHurtH_ = 160.0;  // hurtboxTypes.csv DEFAULT 145x160
    double effMarginX_ = 40.0, effMarginY_ = 40.0;
    std::uint32_t atkInst_ = 0;
    double atkX_ = 0.0, atkY_ = 0.0, atkFwdV_ = 0.0, atkVy_ = 0.0, atkMs_ = 0.0;
    int atkFace_ = 1;

    // memory.* offsets (config; if UNSET the related field is treated as unknown)
    std::optional<std::uint64_t> offRegVx_, offRegVy_, offRegImpX_, offRegImpY_, offFacing_, offGroundSeg_, offSegType_, offJumpsA_, offJumpsB_,
        offPowerState_, offRecoveryUsed_, offWall_, offHitstun_, offWeapon_, offWeaponType_, offTypeName_,
        offHero_, offHeroId_, offGameItems_, offItemsVec_, offItemX_, offItemY_, offItemSkip_, offItemState_,
        offItemType_, offTypeCrate_, offDodgeActive_, offDodgeCooldown_, offDodgeStart_, offStunEnd_, offStunStart_, offStunDur_,
        offGameClock_, offGameNetDelay_, offBrain_, offBrainPlan_, offPlanHit_, offPlanPower_, offPlanSub_, offDamage_;
};

}  // namespace bot
