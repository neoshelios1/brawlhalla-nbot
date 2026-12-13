#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Detector.hpp"
#include "EntityScan.hpp"
#include "Process.hpp"

// Attack detector for Brawlhalla / AVM2.
//
// Does NOT use static pointer chains: since AVM2 objects are moved by the GC and
// the game does not allow a debugger to attach, Entities are found every time
// with a verified signature scan (ScriptObject vptr -> position store ->
// Vector.<Number> -> smash cookie). If the object disappears, it is rescanned.
//
// The trigger field and its values come from the config; no game values are embedded in code.
class EntityAttackDetector final : public IAttackDetector {
public:
    EntityAttackDetector(Process& proc, const Config& cfg);
    ~EntityAttackDetector() override;

    const char* name() const override { return "avm2-entity"; }
    DetectResult poll(double now_ms) override;
    std::vector<std::string> missingKeys() const override;

    // Called after a dodge is sent: watches our own character's dodge start
    // time (_-a1k) and reports whether the game really processed the key.
    void noteDodgeSent(double now_ms);

    // Live adjustment from the panel.
    void setMaxDistance(double d) { maxDistance_ = d; }
    std::size_t opponentCount() const { return opponents_.size(); }
    const std::vector<std::uintptr_t>& opponents() const { return opponents_; }
    // Teammates (those split off from the opponent list when bot.team_filter is on).
    // The bot does not target them, chase them, or count their attacks as threats.
    const std::vector<std::uintptr_t>& mates() const { return mates_; }
    bool teamFilterOn() const { return teamFilter_; }

    // Dodge verification counters (for the panel).
    struct VerifyStats {
        std::uint64_t verified = 0;
        std::uint64_t failed = 0;
        bool lastOk = false;
        double lastLatencyMs = -1.0;
        double lastAtMs = -1.0;
        std::uint64_t hitsTaken = 0;
        // For the summary (v8.4): bot decisions and reasons for being hit (explanation on the HIT line -> count).
        std::uint64_t holds = 0, holdCuts = 0, vetoes = 0, waits = 0, alreadyActive = 0;
        std::map<std::string, std::uint64_t> hitWhy;
    };
    // "[defense] summary" line: verified / unprocessed dodges, bot decisions, reasons for being hit.
    std::string defenseSummary() const;
    const VerifyStats& verifyStats() const { return vstats_; }
    // Entity address of our own character (0 outside a match).
    std::uintptr_t localEntity() const { return local_; }

    // Players seen in the last scan (for the status line).
    const std::vector<entscan::EntitySnapshot>& lastRoster() const { return roster_; }

    // Instant reads for the bot (from memory on every call, verified).
    bool readSnapshot(std::uintptr_t obj, entscan::EntitySnapshot& out) const {
        return reader_ && reader_->read(obj, out);
    }
    // Power id of the attack currently running; 0 = no attack, nullopt = could not be read.
    std::optional<std::uint32_t> attackPowerOf(std::uintptr_t obj) const {
        const PowerNow p = readPower(obj, true);
        if (!p.ok) return std::nullopt;
        return p.inst == 0 ? 0u : (p.power != 0 ? p.power : 0xFFFFFFFFu);
    }
    // A value in the register file: the index is at Entity+idxOff (u32), the value is in the Vector.<Number>.
    std::optional<double> regValue(std::uintptr_t obj, std::uint64_t idxOff) const {
        if (!reader_) return std::nullopt;
        // Online, the store is shuffled, so there is no plain indexing; readRegisterFile
        // resolves both classes (offline, the resolution is the identity transform).
        entscan::RegisterFile rf;
        if (!reader_->readRegisterFile(obj, rf)) return std::nullopt;
        const auto idx = proc_.read<std::uint32_t>(obj + idxOff);
        if (!idx) return std::nullopt;
        double v = 0.0;
        if (!rf.get(*idx, v)) return std::nullopt;
        return v;
    }
    struct SelfDodgeView {
        bool ok = false;
        bool active = false;
        bool cooldown = false;
        bool ownAttack = false;
    };
    SelfDodgeView selfDodge() const {
        const LocalDodge d = readLocalDodge();
        return {d.ok, d.active, d.cooldown, d.ownPower};
    }
    // A character's current attack instance (_-O4h._-d6R); 0 = no attack.
    std::optional<std::uint32_t> attackInstOf(std::uintptr_t obj) const {
        const PowerNow p = readPower(obj, false);
        if (!p.ok) return std::nullopt;
        return p.inst;
    }
    // Instance of the attack that last hit this character (Entity._-m1D); nullopt if UNSET or unreadable.
    std::optional<std::uint32_t> hitByOf(std::uintptr_t obj) const {
        if (!offHitBy_ || obj == 0) return std::nullopt;
        return proc_.read<std::uint32_t>(obj + *offHitBy_);
    }
    // v8.24: the earliest clean hit and the latest "after the dodge ended" hit (ms from attack start); true if both were
    // measured. Source: timing_ (learned-hit file + this session).
    bool learnedSpan(std::uint32_t power, double& minMs, double& lateMax) const {
        const auto it = timing_.find(power);
        if (it == timing_.end() || it->second.n <= 0 || it->second.lateN <= 0) return false;
        minMs = it->second.minMs;
        lateMax = it->second.lateMax;
        return true;
    }
    // Learned earliest hit time (ms from attack start); < 0 if unknown.
    double learnedHitMs(std::uint32_t power) const {
        const auto it = timing_.find(power);
        if (it == timing_.end()) return -1.0;
        if (it->second.n > 0) return it->second.minMs;
        if (it->second.lateN > 0) return it->second.lateMin;
        return -1.0;
    }
    // From what greatest starting distance this power hit (measured); < 0 if unknown.
    double learnedMaxStartDist(std::uint32_t power) const {
        const auto it = timing_.find(power);
        return it == timing_.end() ? -1.0 : it->second.maxStartDist;
    }
    // Bot: asked before dodge is pressed (on the first press, every poll). Arguments: power, opponent object, attack start
    // (poll clock), the measured farthest hit start. Returns: Press = press, Veto = hold back (the attack will not reach),
    // Hold = wait (the hit comes later: the next phase of a whiff chain). why: reason (also logged on press).
    // keepAliveMs > 0: the threat is kept alive for this many ms from attack start (to wait for the late phase).
    // PressNow = press, do not wait for the learned timing (the bot knows the hit time: the opponent CPU's plan).
    // Wait = the game will not process dodge right now (our own stun): wait, the hold cap does not apply.
    // hitInMs (output): if the bot knows how many ms from now the hit will land (CPU plan / table first damage), otherwise < 0.
    // HoldCharge: like Hold, but the learned hold cap (hold_cap) does not apply (the opponent chooses the charge time).
    enum class FireCall { Press = 0, Veto = 1, Hold = 2, PressNow = 3, Wait = 4, HoldCharge = 5 };
    using FireVeto = std::function<FireCall(std::uint32_t, std::uintptr_t, double, double, std::string&, double&,
                                            double&)>;
    void setFireVeto(FireVeto v) { fireVeto_ = std::move(v); }
    // Power table horizon: the latest, in ms from attack start, this power can hit (-1 = unknown). A pending threat
    // (tracked outside the gate or waiting for dodge to be ready) is not dropped before this time elapses.
    using HitHorizon = std::function<double(std::uint32_t)>;
    void setHitHorizon(HitHorizon h) { hitHorizon_ = std::move(h); }
    bool hasFireVeto() const { return static_cast<bool>(fireVeto_); }
    // Auto-dodge's pending threat (for working together with the bot). Updated at the end of every poll.
    struct ThreatView {
        bool pending = false;     // there is a tracked opponent attack
        bool inGate = false;      // current distance is inside the gate: dodge can be pressed
        bool awaiting = false;    // dodge was pressed, waiting for the game to accept it
        bool vetoed = false;      // the bot said "it will not reach", dodge was held back
        bool held = false;        // the bot said "the hit comes later", dodge is being held (threat continues)
        std::uintptr_t obj = 0;
        std::uint32_t power = 0;
        double sinceMs = 0.0;     // attack start (poll clock)
        double pressAtMs = -1.0;  // press moment from attack start; < 0 if unknown
        double distance = -1.0;
    };
    const ThreatView& threatView() const { return threatView_; }

private:
    bool ensureReader();
    struct Selection {
        bool valid = false;
        std::uintptr_t local = 0;
        std::int32_t localId = 0;
        std::vector<std::uintptr_t> opponents;
        std::vector<std::uintptr_t> mates;  // same team: not counted as an opponent
        bool teamFellBack = false;          // the filter would have removed everyone -> all were counted as opponents
        std::string teamLine;               // "own team=1 | id=2 team=2 opponent | ..." (verification log)
        std::size_t rosterSize = 0;
        std::size_t games = 0;
        std::string diagLine;  // scan funnel (shows the reason when no entity is found)
    };
    void scanLoop();
    bool scanAndSelect(Selection& out);
    void requestScan();
    void stopScanner();
    std::optional<double> entityX(std::uintptr_t object) const;

    Process& proc_;
    const Config& cfg_;

    bool configured_ = false;
    std::vector<std::string> missing_;

    std::wstring airModuleName_;
    std::uint64_t expectedAirSize_ = 0;
    std::int32_t localEntityId_ = 0;
    std::uint64_t offLocalEntity_ = 0;
    // The opponent's currently running power (attack). Chain: Entity -> _-t2E -> _-O4h -> d6R.
    std::uint64_t offPowerState_ = 0;     // Entity._-t4d
    std::uint64_t offPowerCurrent_ = 0;   // _-t2E._-W4y (null = no attack)
    std::uint64_t offPowerInstance_ = 0;  // _-O4h._-d6R (attack instance, same across the phases of a chain)
    std::optional<std::uint64_t> offPowerType_;    // _-O4h._-D6J (PowerType), log only
    std::optional<std::uint64_t> offPowerTypeId_;  // PowerType._-x5Y, log only
    std::optional<std::uint64_t> offHitBy_;        // Entity._-m1D: the attack instance that hit me
    struct PowerNow {
        bool ok = false;
        std::uint32_t inst = 0;   // 0 = no attack
        std::uint32_t power = 0;  // power id (if it could be read)
    };
    PowerNow readPower(std::uintptr_t obj, bool wantType) const;
    double maxDistance_ = -1.0;

    ModuleInfo air_{};
    bool airResolved_ = false;
    bool airWarned_ = false;
    std::unique_ptr<entscan::EntityReader> reader_;

    std::vector<entscan::EntitySnapshot> roster_;
    std::uintptr_t opponent_ = 0;
    // All opponents in the match (more than one in FFA). The last attack
    // flag is kept separately for each so that edge detection is done per opponent.
    std::vector<std::uintptr_t> opponents_;
    std::vector<std::uintptr_t> mates_;
    // bot.team_filter: characters with the same team value are removed from the opponent list.
    // Turns off (fail-open) if memory.off_team_id is UNSET or the filter would remove all opponents.
    bool teamFilter_ = true;
    std::optional<std::uint64_t> offTeamId_;
    entscan::EntityOffsets entOffs_{};
    std::map<std::uintptr_t, std::uint32_t> lastInstBy_;
    double lastRosterRefreshMs_ = -1.0e9;

    // Background scanner
    std::thread scanThread_;
    std::mutex scanMu_;
    std::condition_variable scanCv_;
    bool stopScan_ = false;
    bool scanNow_ = false;
    std::mutex selMu_;
    Selection published_{};
    std::uint64_t publishedSeq_ = 0;
    std::uint64_t consumedSeq_ = 0;
    std::size_t lastRosterSize_ = 0;
    std::string lastDiagLine_;
    double diagLoggedMs_ = -1.0e12;
    std::uintptr_t local_ = 0;
    double lastScanMs_ = -1.0e9;

    bool haveLastAttack_ = false;
    std::int32_t lastAttack_ = 0;
    std::int32_t lastMoveId_ = 0;

    // Our own dodge state (game memory). Offsets come from the config; if any is UNSET,
    // the state is treated as unknown and it falls back to the old time estimate (game_dodge_cooldown_ms).
    struct LocalDodge {
        bool ok = false;
        std::uint32_t start = 0;  // Entity._-a1k: dodge start time, 0 when the cooldown ends
        bool active = false;      // Entity._-N1J (hidden bool): dodge is in progress
        bool cooldown = false;    // Entity._-36g (hidden bool): dodge cooldown
        bool ownPower = false;    // our own attack is in progress (IsDodgeLocked: t4d.W4y != null)
        std::uint32_t ownInst = 0;  // our own attack instance (0 = none); used in the hit label
        std::uint32_t dashStart = 0;  // Entity._-Q60: game time when a Dash succeeds
        bool derived = false;         // active/cooldown were derived from start + the duration field, not from the hidden bool
        std::uint32_t len = 0;        // dodge duration used in the derivation (ms, Entity+off_dodge_len)
        std::uint32_t cdLen = 0;      // cooldown duration the game writes (ms, Entity+off_dodge_cd_len); 0 = unknown
        double readyAgeMs = -1.0;     // how many ms ago start returned to 0 (readiness age); < 0 = unknown / start != 0
        // Hidden bool (Entity+off_dodge_locked): while 1 the game does not process dodge. It stays 1 for a while
        // AFTER our own attack's power object is gone (attack end). FAIL on 14/14 presses.
        bool locked = false;
        std::int32_t state = 0;       // Entity+stateId: 0 normal, 3 KO, 4 respawn wait, 5 invulnerable, 6 stunned
        bool stateOk() const { return state == 0 || state == 5 || state == 6; }
        bool ready() const { return ok && !active && !cooldown && !ownPower && !locked && stateOk(); }
    };
    LocalDodge readLocalDodge() const;
    // The moment our own attack instance was first seen (v8.6): in the "hit while your own attack was in progress" label,
    // whether our attack started before or after the opponent's.
    std::uint32_t ownInstSeen_ = 0;
    std::uint32_t ownInstPrevPoll_ = 0;
    double ownStartMs_ = -1.0;
    std::string selfStateText() const;
    std::optional<std::uint64_t> offDodgeStart_;
    std::optional<std::uint64_t> offDodgeActive_;
    std::optional<std::uint64_t> offDodgeCooldown_;
    std::optional<std::uint64_t> offDashStart_;
    // Derivation path (v8.10): when the hidden bools could not be measured, the dodge state
    // is derived from off_dodge_start + off_dodge_len. The rising edge (0 -> value)
    // is timed with our own clock, because the field can also change during dodge.
    std::optional<std::uint64_t> offDodgeLen_;
    std::optional<std::uint64_t> offDodgeCdLen_;
    std::optional<std::uint64_t> offDodgeLocked_;
    mutable std::uint32_t derivedStart_ = 0;
    mutable bool derivedSeen_ = false;
    mutable double derivedStartMs_ = -1.0e12;
    mutable double derivedFallMs_ = -1.0e12;
    double dodgeReadyAgeAtSend_ = -1.0;
    std::uint32_t dodgeCdLenAtSend_ = 0;
    // v8.10 measurement: the Entity body at the moment of the press is written to a file, labelled with its result (OK/FAIL).
    // Purpose: to find the "the game will not process dodge right now" field (_-13d / stateId in the old build) for this build:
    // the offset whose value range separates between the OK and FAIL sets is that field.
    std::string pressProbeFile_;
    std::vector<std::uint8_t> pressBody_;
    bool pressBodyOk_ = false;
    void writePressProbe(const char* label);
    std::uint32_t dashAtSend_ = 0;

    // Pending threat: an attack was seen; pressed again when dodge is ready / if it was not processed.
    std::uintptr_t threatObj_ = 0;
    std::uint32_t threatInst_ = 0;
    std::uint32_t pressedInst_ = 0;
    std::uint32_t lastHitBy_ = 0;
    bool haveLastHit_ = false;
    double threatSinceMs_ = -1.0e9;
    int threatPresses_ = 0;
    bool threatWaitLogged_ = false;
    double maxWaitMs_ = 500.0;
    int maxRetries_ = 2;

    // Every attack instance seen (for hit classification and timing).
    struct AttackRec {
        std::uintptr_t obj = 0;
        std::uint32_t power = 0;
        double startMs = 0.0;
        double startDist = -1.0;
        bool gateOk = false;
        bool becameThreat = false;
        bool farKnown = false;  // started outside the gate but this power was measured to hit from that distance
        bool vetoed = false;    // the bot said "it will not reach", dodge was held back
        bool held = false;      // the bot said "the next phase hits", dodge was held
        bool stunWait = false;  // our own stun: the game will not process dodge, it was held
        bool pressed = false;
        double pressMs = -1.0;
        // v8.47: our own dodge state at attack start (the text on the "[attack]" line, a string literal). The hit label
        // uses it: in the state read after the hit, the lock bit (0x3C = stun bool) is almost always 1.
        const char* startState = nullptr;
    };
    std::map<std::uint32_t, AttackRec> seen_;
    // Learned hit time per power (from attack start to the first hit, ms).
    // Only "clean" samples: at the moment of the hit dodge is neither active nor on cooldown
    // (i.e. there was no dodge during the attack) and the time is < 1200 ms.
    struct HitTiming {
        int n = 0;               // clean sample: no dodge during the attack, the time is the real first hit
        double minMs = 1.0e9;
        double maxMs = 0.0;
        int lateN = 0;           // late sample: dodge was thrown at this attack, and it hit AFTER the dodge ENDED
        double lateMin = 1.0e9;  // (the real first contact is unknown; it was still active at the moment of the hit)
        double lateMax = 0.0;    // latest "after the dodge ended" hit (the next phase of the chain)
        double maxStartDist = -1.0;  // from what greatest starting distance this power hit (measured)
        std::vector<std::pair<double, double>> clean;  // clean samples (delay ms, start distance)
    };
    // How many ms after attack start to press for this power (< 0 if unknown). lateShifted (output): shifted forward according to late-hit
    // samples (chain coverage, trigger.late_chain_shift).
    double pressAtFor(std::uint32_t power, std::string* how, bool* lateShifted = nullptr) const;
    // Chain shift: if a power hit both early (clean) and late (after the dodge ended), the dodge is shifted to the latest moment between safe_lead before the earliest hit
    // and the moment that still covers the late hit. Source: 2026-12-03 logs, 13
    // "dodge thrown, hit AFTER it ENDED" cases (power 30 SwordNeutral: clean +92..101 ms, late +297..373 ms; it was being pressed at +0).
    bool lateShift_ = true;
    double safeLeadMs_ = 50.0;      // press at least this much before the earliest hit (press -> dodge 8-32 ms)
    double dodgeLenMinMs_ = 288.0;  // dodge duration on the ground (352 in the air; the shorter one is what matters)
    // Hold cap (trigger.hold_cap): even if the bot says "wait", if this power started from at least this far (startDist - far_slack)
    // and hit cleanly, press hit_lead_ms before the earliest time. If there is no sample, < 0 (no cap).
    // Source: 2026-12-03 Chosen match, power 603 (SwordSmashDownKnight) from 695: the CPU plan said +510 ms, it hit at +382 (KO).
    double holdCapFor(std::uint32_t power, double startDist, std::string* how) const;
    bool holdCap_ = true;
    std::map<std::uint32_t, HitTiming> timing_;
    std::string timingFile_;
    double hitLeadMs_ = 100.0;
    void loadTiming();
    void addTimingSample(std::uint32_t power, double delayMs, double startDist, bool late, bool save);
    bool threatTimingLogged_ = false;

    // Attack that starts far away: pressed when the distance drops to near_distance or when far_delay_ms
    // elapses (UNSET = press immediately on every attack).
    double nearDistance_ = -1.0;
    double farDelayMs_ = 0.0;
    double threatStartDist_ = -1.0;
    bool threatFarLogged_ = false;
    // The distance gate is checked at press time: an attack that starts outside the gate is also tracked,
    // and pressed when the opponent enters the gate (or if this power was measured to hit from that distance).
    double threatGateDist_ = -1.0;  // this threat's gate: max_distance or the measured far start + margin
    bool threatGateLogged_ = false;
    double farSlack_ = 60.0;        // margin added to the measured farthest start distance
    ThreatView threatView_{};
    FireVeto fireVeto_;
    HitHorizon hitHorizon_;
    bool horizonOn_ = true;
    double horizonCapMs_ = 2000.0;
    bool threatVetoed_ = false;
    bool threatHeld_ = false;
    std::string threatHoldKey_;  // the fixed part of the last logged hold reason (logged again if the reason changes)
    double threatKeepAliveMs_ = -1.0;  // requested by the bot: the threat stays alive this many ms from attack start
    // Dodge fields at the moment of the press decision (verification compares against these;
    // reading after the press can be too late: acceptance can happen within 12 ms).
    bool decisionValid_ = false;
    std::uint32_t startAtDecision_ = 0;
    std::uint32_t dashAtDecision_ = 0;

    // Dodge verification
    double verifyMs_ = 100.0;
    double dodgeSentMs_ = -1.0e9;
    std::uint32_t startAtSend_ = 0;
    bool awaitingDodge_ = false;
    double lastVerifiedDodgeMs_ = -1.0e9;
    VerifyStats vstats_{};
    double dodgeCooldownMs_ = 1400.0;
};
