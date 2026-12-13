#include "EntityAttackDetector.hpp"

#include <share.h>
#include <cstring>
#include <cstdio>

#include <algorithm>
#include <cmath>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <chrono>

#include "Log.hpp"
#include "Strings.hpp"

namespace {

const std::vector<std::string> kRequiredKeys = {
    "memory.off_power_state",
    "memory.off_power_current",
    "memory.off_power_instance",
};

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) out += ", ";
        out += v[i];
    }
    return out;
}

constexpr double kRescanIntervalMs = 1500.0;

// Press measurement: the Entity holds 282 slots (~0x8D0), we take the whole body.
constexpr std::size_t kPressBodyBytes = 0x900;

} // namespace

EntityAttackDetector::EntityAttackDetector(Process& proc, const Config& cfg)
    : proc_(proc), cfg_(cfg) {
    missing_ = cfg_.missing(kRequiredKeys);
    airModuleName_ = strs::widen(cfg_.str("memory.air_module").value_or("Adobe AIR.dll"));
    if (const auto v = cfg_.u64("memory.air_module_size")) expectedAirSize_ = *v;
    if (const auto v = cfg_.i64("memory.local_entity_id")) {
        localEntityId_ = static_cast<std::int32_t>(*v);
    }
    if (const auto v = cfg_.u64("memory.off_local_entity")) offLocalEntity_ = *v;
    offDodgeStart_ = cfg_.u64("memory.off_dodge_start");
    offDodgeActive_ = cfg_.u64("memory.off_dodge_active");
    offDodgeCooldown_ = cfg_.u64("memory.off_dodge_cooldown");
    offDodgeLen_ = cfg_.u64("memory.off_dodge_len");
    offDodgeCdLen_ = cfg_.u64("memory.off_dodge_cd_len");
    offDodgeLocked_ = cfg_.u64("memory.off_dodge_locked");
    if (const auto v = cfg_.u64("memory.off_state_id")) entOffs_.stateId = *v;
    if (const auto v = cfg_.u64("memory.off_entity_id")) entOffs_.entityId = *v;
    LOGI("dodge lock: %s | state field +0x%llX (0 normal, 3 KO, 4 respawn, 5 invulnerable, 6 stunned)",
         offDodgeLocked_ ? "being read (hidden bool)" : "UNSET (a press at the end of an attack may be wasted)",
         static_cast<unsigned long long>(entOffs_.stateId));
    pressProbeFile_ = cfg_.str("debug.press_probe_file").value_or("");
    if (!pressProbeFile_.empty()) {
        LOGI("press measurement: on -> %s (one line per press, body labelled OK/FAIL)",
             pressProbeFile_.c_str());
    }
    offDashStart_ = cfg_.u64("memory.off_dash_start");
    maxWaitMs_ = cfg_.f64Or("trigger.max_wait_ms", 500.0);
    horizonOn_ = cfg_.boolOr("trigger.table_horizon", true);
    horizonCapMs_ = cfg_.f64Or("trigger.table_horizon_cap_ms", 2000.0);
    nearDistance_ = cfg_.f64Or("trigger.near_distance", -1.0);
    farDelayMs_ = cfg_.f64Or("trigger.far_delay_ms", 0.0);
    if (farDelayMs_ < 0.0) farDelayMs_ = 0.0;
    hitLeadMs_ = cfg_.f64Or("trigger.hit_lead_ms", 100.0);
    timingFile_ = cfg_.str("trigger.timing_file").value_or("");
    loadTiming();
    maxRetries_ = static_cast<int>(cfg_.i64Or("trigger.max_retries", 2));
    verifyMs_ = cfg_.f64Or("timing.verify_ms", 100.0);
    if (maxRetries_ < 0) maxRetries_ = 0;
    if (verifyMs_ < 20.0) verifyMs_ = 20.0;
    if (const auto v = cfg_.u64("memory.off_power_state")) offPowerState_ = *v;
    if (const auto v = cfg_.u64("memory.off_power_current")) offPowerCurrent_ = *v;
    if (const auto v = cfg_.u64("memory.off_power_instance")) offPowerInstance_ = *v;
    offPowerType_ = cfg_.u64("memory.off_power_type");
    offPowerTypeId_ = cfg_.u64("memory.off_power_type_id");
    offHitBy_ = cfg_.u64("memory.off_hit_by");
    maxDistance_ = cfg_.f64Or("trigger.max_distance", -1.0);
    farSlack_ = cfg_.f64Or("trigger.far_slack", 60.0);
    holdCap_ = cfg_.boolOr("trigger.hold_cap", true);
    lateShift_ = cfg_.boolOr("trigger.late_chain_shift", true);
    safeLeadMs_ = cfg_.f64Or("trigger.safe_lead_ms", 50.0);
    dodgeLenMinMs_ = cfg_.f64Or("bot.dodge_ms_ground", 288.0);
    LOGI("chain shift: %s (safe_lead %.0f ms, dodge %.0f ms)", lateShift_ ? "on" : "off", safeLeadMs_,
         dodgeLenMinMs_);
    LOGI("hold cap: %s", holdCap_ ? "on (even if the bot holds, press according to the earliest hit learned from >= the same distance)"
                                         : "off (trigger.hold_cap = false, v8.2 behavior)");
    dodgeCooldownMs_ = cfg_.f64Or("timing.game_dodge_cooldown_ms", 1400.0);

    if (!offDodgeStart_) {
        LOGI("dodge state: UNREADABLE (memory.off_dodge_start UNSET) -> time estimate only, "
             "verification and end-of-dodge escape are off");
    } else if (offDodgeActive_ && offDodgeCooldown_ && !offDodgeLen_) {
        LOGI("dodge state: from hidden bools (active +0x%llX, cooldown +0x%llX)",
             static_cast<unsigned long long>(*offDodgeActive_),
             static_cast<unsigned long long>(*offDodgeCooldown_));
    } else if (offDodgeLen_) {
        LOGI("dodge state: derived (start +0x%llX != 0 -> cooldown; time since start "
             "< duration field +0x%llX -> active, %.0f ms if the field is empty)%s%s",
             static_cast<unsigned long long>(*offDodgeStart_),
             static_cast<unsigned long long>(*offDodgeLen_), dodgeLenMinMs_,
             offDodgeCooldown_ ? " + cooldown hidden bool OR" : "",
             offDodgeActive_ ? " + active hidden bool OR" : "");
    } else {
        LOGI("dodge state: UNREADABLE (off_dodge_active/cooldown and off_dodge_len UNSET) -> "
             "time estimate only");
    }

    teamFilter_ = cfg_.boolOr("bot.team_filter", true);
    offTeamId_ = cfg_.u64("memory.off_team_id");
    if (offTeamId_) entOffs_.teamId = *offTeamId_;
    if (!teamFilter_) {
        LOGI("team filter: off (bot.team_filter = false, everyone is an opponent)");
    } else if (!offTeamId_) {
        teamFilter_ = false;
        LOGI("team filter: off (memory.off_team_id UNSET -> the team field cannot be read)");
    } else {
        LOGI("team filter: on (team field +0x%llX; the same team is not counted as an opponent, "
             "if the filter would remove everyone it turns itself off)",
             static_cast<unsigned long long>(entOffs_.teamId));
    }

    configured_ = missing_.empty();
}

std::vector<std::string> EntityAttackDetector::missingKeys() const { return missing_; }

bool EntityAttackDetector::ensureReader() {
    if (reader_) return true;
    if (!airResolved_) {
        ModuleInfo m{};
        if (!proc_.findModule(airModuleName_, m)) return false;
        if (expectedAirSize_ != 0 && m.size != static_cast<std::size_t>(expectedAirSize_)) {
            if (!airWarned_) {
                LOGE("AIR module size mismatch: running %zu, config %llu -> the offsets do not "
                     "belong to this build",
                     m.size, static_cast<unsigned long long>(expectedAirSize_));
                airWarned_ = true;
            }
            return false;
        }
        air_ = m;
        airResolved_ = true;
    }
    reader_ = std::make_unique<entscan::EntityReader>(proc_, air_, entscan::AirLayout{}, entOffs_,
                                                      entscan::VectorOffsets{});
    if (!reader_->ready()) {
        LOGE("AVM2 reader not ready: %s", reader_->error().c_str());
        reader_.reset();
        return false;
    }
    return true;
}

EntityAttackDetector::~EntityAttackDetector() { stopScanner(); }

void EntityAttackDetector::stopScanner() {
    if (!scanThread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(scanMu_);
        stopScan_ = true;
    }
    scanCv_.notify_all();
    scanThread_.join();
}

void EntityAttackDetector::requestScan() {
    {
        std::lock_guard<std::mutex> lk(scanMu_);
        scanNow_ = true;
    }
    scanCv_.notify_all();
}

// Background thread: the 2+ GB heap scan is done here so that it does not freeze the main loop (dodge and
// keyboard forwarding). The result is published under a lock.
void EntityAttackDetector::scanLoop() {
    // So the heavy heap scan does not compete for CPU with the main loop (detector + dodge).
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(scanMu_);
            scanCv_.wait_for(lk, std::chrono::milliseconds(4000),
                             [this] { return stopScan_ || scanNow_; });
            if (stopScan_) return;
            scanNow_ = false;
        }
        Selection sel{};
        scanAndSelect(sel);
        {
            std::lock_guard<std::mutex> lk(selMu_);
            published_ = std::move(sel);
            publishedSeq_++;
        }
    }
}

bool EntityAttackDetector::scanAndSelect(Selection& out) {
    out = Selection{};
    std::vector<entscan::EntitySnapshot> roster;
    entscan::ScanDiag diag{};
    const bool any = entscan::collectEntities(proc_, *reader_, roster, 64, &diag);
    out.rosterSize = roster.size();
    out.diagLine = diag.line();
    if (!any) return false;

    // Entities from matches that ended in memory can also pass verification. To pick the live match,
    // group by the game back-ref and pick the one that MOVES within a short interval.
    std::map<std::uintptr_t, std::vector<entscan::EntitySnapshot>> byGame;
    for (const auto& e : roster) byGame[e.game].push_back(e);
    std::uintptr_t game = roster.front().game;
    if (byGame.size() > 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        int bestMoved = -1;
        for (const auto& [g, members] : byGame) {
            int moved = 0;
            for (const auto& m : members) {
                entscan::EntitySnapshot now{};
                if (!reader_->read(m.object, now)) continue;
                if (std::fabs(now.x - m.x) > 0.5 || std::fabs(now.y - m.y) > 0.5) ++moved;
            }
            if (moved > bestMoved) {
                bestMoved = moved;
                game = g;
            }
        }
    }
    std::vector<entscan::EntitySnapshot> live;
    for (const auto& e : roster) {
        if (e.game == game) live.push_back(e);
    }

    // Own character: *(game + off_local_entity).
    std::uintptr_t local = 0;
    if (offLocalEntity_ != 0 && game != 0) {
        if (const auto p = proc_.read<std::uint64_t>(game + offLocalEntity_)) {
            for (const auto& e : live) {
                if (e.object == static_cast<std::uintptr_t>(*p)) {
                    local = e.object;
                    out.localId = e.entityId;
                    break;
                }
            }
        }
    }
    if (local == 0 && localEntityId_ != 0) {
        for (const auto& e : live) {
            if (e.entityId == localEntityId_) {
                local = e.object;
                out.localId = e.entityId;
                break;
            }
        }
    }
    if (local == 0) return false;

    out.local = local;

    std::int32_t myTeam = 0;
    bool myTeamOk = false;
    for (const auto& e : live) {
        if (e.object == local) {
            myTeam = e.teamId;
            myTeamOk = true;
            break;
        }
    }
    const bool filter = teamFilter_ && myTeamOk;
    for (const auto& e : live) {
        if (e.object == local) continue;
        if (filter && e.teamId == myTeam) {
            out.mates.push_back(e.object);
        } else {
            out.opponents.push_back(e.object);
        }
    }
    // Fail-open: if the filter left not even a single opponent, the team reading is wrong; count everyone as an opponent.
    if (out.opponents.empty() && !out.mates.empty()) {
        out.opponents = out.mates;
        out.mates.clear();
        out.teamFellBack = true;
    }
    if (teamFilter_) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "own team=%d", myTeamOk ? myTeam : -1);
        out.teamLine = buf;
        for (const auto& e : live) {
            if (e.object == local) continue;
            const bool mate = std::find(out.mates.begin(), out.mates.end(), e.object) != out.mates.end();
            std::snprintf(buf, sizeof(buf), " | id=%d team=%d %s", e.entityId, e.teamId,
                          mate ? "MATE" : "opponent");
            out.teamLine += buf;
        }
        if (out.teamFellBack) out.teamLine += " | FILTER TURNED OFF (all read as the same team)";
    }

    out.games = byGame.size();
    out.valid = !out.opponents.empty();
    return out.valid;
}

std::optional<double> EntityAttackDetector::entityX(std::uintptr_t object) const {
    if (!reader_) return std::nullopt;
    entscan::EntitySnapshot s{};
    if (!reader_->read(object, s)) return std::nullopt;
    return s.x;
}

EntityAttackDetector::PowerNow EntityAttackDetector::readPower(std::uintptr_t obj, bool wantType) const {
    PowerNow p;
    auto ptr = [&](std::uintptr_t a) -> std::optional<std::uintptr_t> {
        const auto v = proc_.read<std::uint64_t>(a);
        if (!v) return std::nullopt;
        return static_cast<std::uintptr_t>(*v & ~std::uint64_t{7});
    };
    const auto t2e = ptr(obj + offPowerState_);
    if (!t2e) return p;
    if (*t2e == 0) {
        p.ok = true;
        return p;
    }
    const auto o4h = ptr(*t2e + offPowerCurrent_);
    if (!o4h) return p;
    p.ok = true;
    if (*o4h == 0) return p;
    const auto inst = proc_.read<std::uint32_t>(*o4h + offPowerInstance_);
    if (!inst) {
        p.ok = false;
        return p;
    }
    p.inst = *inst;
    if (wantType && offPowerType_ && offPowerTypeId_) {
        if (const auto pt = ptr(*o4h + *offPowerType_); pt && *pt) {
            p.power = proc_.read<std::uint32_t>(*pt + *offPowerTypeId_).value_or(0);
        }
    }
    return p;
}

// Learned hit times: each line is "power;delay_ms;start_distance;source".
void EntityAttackDetector::loadTiming() {
    if (timingFile_.empty()) return;
    std::FILE* f = ::_fsopen(timingFile_.c_str(), "r", _SH_DENYNO);
    if (f == nullptr) {
        LOGI("hit times: %s not found, will be learned from scratch", timingFile_.c_str());
        return;
    }
    char line[256];
    int rows = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned power = 0;
        double delay = 0.0, dist = 0.0;
        char tag[32] = "";
        const int got = std::sscanf(line, "%u;%lf;%lf;%31[^;\r\n]", &power, &delay, &dist, tag);
        if (got >= 3 && power != 0) {
            addTimingSample(power, delay, dist, std::strncmp(tag, "late", 4) == 0, false);
            ++rows;
        }
    }
    std::fclose(f);
    std::string list;
    for (const auto& [pw, t] : timing_) {
        char b[64];
        if (t.n > 0) {
            std::snprintf(b, sizeof(b), "%s%u:%.0f-%.0f(%d)", list.empty() ? "" : " ", pw, t.minMs, t.maxMs, t.n);
        } else {
            std::snprintf(b, sizeof(b), "%s%u:late>=%.0f(%d)", list.empty() ? "" : " ", pw, t.lateMin, t.lateN);
        }
        list += b;
    }
    LOGI("hit times: %d samples, %zu powers loaded (%s): %s", rows, timing_.size(), timingFile_.c_str(),
         list.c_str());
}

void EntityAttackDetector::addTimingSample(std::uint32_t power, double delayMs, double startDist, bool late,
                                           bool save) {
    auto& t = timing_[power];
    if (startDist > t.maxStartDist) t.maxStartDist = startDist;
    if (late) {
        ++t.lateN;
        if (delayMs < t.lateMin) t.lateMin = delayMs;
        if (delayMs > t.lateMax) t.lateMax = delayMs;
    } else {
        ++t.n;
        if (delayMs < t.minMs) t.minMs = delayMs;
        if (delayMs > t.maxMs) t.maxMs = delayMs;
        t.clean.emplace_back(delayMs, startDist);
    }
    if (!save || timingFile_.empty()) return;
    std::FILE* f = ::_fsopen(timingFile_.c_str(), "a", _SH_DENYNO);
    if (f == nullptr) return;
    std::fprintf(f, "%u;%.0f;%.0f;%s\n", power, delayMs, startDist, late ? "late" : "live");
    std::fclose(f);
}

// If there is a clean sample: hit_lead_ms before the earliest hit. If there are only late samples:
// 150 ms before the earliest late hit, so that the hit falls in the middle of the dodge window
// (dodge starts 12-36 ms after the press and lasts 288 ms).
double EntityAttackDetector::pressAtFor(std::uint32_t power, std::string* how, bool* lateShifted) const {
    if (lateShifted) *lateShifted = false;
    const auto it = timing_.find(power);
    if (it == timing_.end()) return -1.0;
    const auto& t = it->second;
    char b[200];
    if (t.n > 0) {
        double at = std::max(0.0, t.minMs - hitLeadMs_);
        // Chain shift: also cover the late-hit samples (the dodge should start safe_lead before the earliest hit
        // and last until the late hit; if both are not possible, the early hit takes priority).
        if (lateShift_ && t.lateN > 0) {
            const double safe = t.minMs - safeLeadMs_;
            const double cover = t.lateMax - dodgeLenMinMs_ - 8.0;
            const double shifted = std::min(safe, cover);
            if (shifted > at + 1.0) {
                if (how) {
                    std::snprintf(b, sizeof(b),
                                  "power %u earliest +%.0f ms (%d samples), late hit +%.0f ms (%d samples): for the chain "
                                  "at +%.0f ms",
                                  power, t.minMs, t.n, t.lateMax, t.lateN, shifted);
                    *how = b;
                }
                if (lateShifted) *lateShifted = true;
                return shifted;
            }
        }
        if (how) {
            std::snprintf(b, sizeof(b), "power %u hits earliest at +%.0f ms (%d samples)", power, t.minMs, t.n);
            *how = b;
        }
        return at;
    }
    if (t.lateN > 0) {
        if (how) {
            std::snprintf(b, sizeof(b), "power %u hit after the dodge at +%.0f ms (%d samples)", power, t.lateMin,
                          t.lateN);
            *how = b;
        }
        return std::max(0.0, t.lateMin - 150.0);
    }
    return -1.0;
}

// Hold cap: the earliest time this power hit cleanly when starting from at least (startDist - far_slack) away - hit_lead_ms.
// The times of closer samples are not used (an attack coming from far hits later; an early press wastes the dodge).
double EntityAttackDetector::holdCapFor(std::uint32_t power, double startDist, std::string* how) const {
    const auto it = timing_.find(power);
    if (it == timing_.end() || startDist < 0.0) return -1.0;
    double best = 1.0e9, bestDist = -1.0;
    int n = 0;
    for (const auto& [ms, dist] : it->second.clean) {
        if (dist < startDist - farSlack_) continue;
        ++n;
        if (ms < best) {
            best = ms;
            bestDist = dist;
        }
    }
    if (n == 0) return -1.0;
    if (how) {
        char b[128];
        std::snprintf(b, sizeof(b), "power %u hit at +%.0f ms from %.0f (>= %.0f away, %d samples)", power, bestDist, best,
                      startDist - farSlack_, n);
        *how = b;
    }
    return std::max(0.0, best - hitLeadMs_);
}

// Hidden bool: the bit index is in the top byte of the value (same decoding as Entity._-a10 / _-b5j).
static bool obfBool(std::uint32_t x) { return (x & (1u << ((x >> 24) & 31u))) != 0; }

EntityAttackDetector::LocalDodge EntityAttackDetector::readLocalDodge() const {
    LocalDodge d;
    if (local_ == 0 || !offDodgeStart_) return d;
    const auto a = proc_.read<std::uint32_t>(local_ + *offDodgeStart_);
    if (!a) return d;

    if (offDodgeActive_ && offDodgeCooldown_ && !offDodgeLen_) {
        const auto b = proc_.read<std::uint32_t>(local_ + *offDodgeActive_);
        const auto c = proc_.read<std::uint32_t>(local_ + *offDodgeCooldown_);
        if (!b || !c) return d;
        d.ok = true;
        d.start = *a;
        d.active = obfBool(*b);
        d.cooldown = obfBool(*c);
    } else if (offDodgeLen_) {
        // Derivation: off_dodge_start is written with the game clock when dodge begins and returns to 0
        // when the cooldown ends (measured on 8/8 dodges) -> cooldown = (start != 0).
        // The dodge itself lasts only off_dodge_len ms; the time elapsed since the rising edge
        // is counted with our own clock.
        const double now = lg::elapsed_ms();
        if (*a == 0) {
            if (derivedSeen_ && derivedStart_ != 0) derivedFallMs_ = now;  // falling edge
            derivedStartMs_ = -1.0e12;
        } else if (!derivedSeen_) {
            // We may have caught the first sample in the middle of a dodge: do not count it as active.
            derivedStartMs_ = -1.0e12;
        } else if (derivedStart_ == 0) {
            derivedStartMs_ = now;
        }
        derivedStart_ = *a;
        derivedSeen_ = true;

        double len = static_cast<double>(proc_.read<std::uint32_t>(local_ + *offDodgeLen_).value_or(0));
        if (!(len > 1.0) || len > 2000.0) len = dodgeLenMinMs_;  // if the field is nonsense, the config duration
        d.ok = true;
        d.start = *a;
        d.len = static_cast<std::uint32_t>(len);
        d.cooldown = (*a != 0);
        d.active = (*a != 0) && (now - derivedStartMs_) < len;
        d.derived = true;
        // v8.11: whichever hidden bool is SET is ORed with the derived value. The cooldown bool
        // can stay 1 even after start returns to 0 (186 presses: 19 of 22 were not processed while it was 1).
        if (offDodgeCooldown_) {
            if (const auto c = proc_.read<std::uint32_t>(local_ + *offDodgeCooldown_)) {
                d.cooldown = d.cooldown || obfBool(*c);
            }
        }
        if (offDodgeActive_) {
            if (const auto b = proc_.read<std::uint32_t>(local_ + *offDodgeActive_)) {
                d.active = d.active || obfBool(*b);
            }
        }
        // Diagnostics: the cooldown duration the game wrote and "how long it has been ready" (since start returned to 0).
        if (offDodgeCdLen_) {
            d.cdLen = proc_.read<std::uint32_t>(local_ + *offDodgeCdLen_).value_or(0);
        }
        if (*a == 0 && derivedFallMs_ > -1.0e11) d.readyAgeMs = now - derivedFallMs_;
    } else {
        return d;
    }

    if (offDodgeLocked_) {
        if (const auto k = proc_.read<std::uint32_t>(local_ + *offDodgeLocked_)) d.locked = obfBool(*k);
    }
    if (const auto s = proc_.read<std::int32_t>(local_ + entOffs_.stateId)) d.state = *s;
    d.ownInst = readPower(local_, false).inst;
    d.ownPower = d.ownInst != 0;
    if (offDashStart_) d.dashStart = proc_.read<std::uint32_t>(local_ + *offDashStart_).value_or(0);
    return d;
}

// For logging only: why was it not processed? (offsets from the Entity slot order, layout.py)
std::string EntityAttackDetector::selfStateText() const {
    if (local_ == 0) return "no own character";
    const LocalDodge d = readLocalDodge();
    const PowerNow own = readPower(local_, true);
    char b[200];
    // state: measured for build cf3f40cb (stateId). The stun fields have still not been measured, not pressed.
    std::snprintf(b, sizeof(b),
                  "read=%d%s dodge_active=%d cooldown=%d lock=%d state=%d start=%u len=%u own_power=%u",
                  d.ok ? 1 : 0, d.derived ? " (derived)" : "", d.active ? 1 : 0, d.cooldown ? 1 : 0,
                  d.locked ? 1 : 0, static_cast<int>(d.state), d.start, d.len, own.inst ? own.power : 0u);
    return b;
}

// Labels the body at the moment of the press with its result and appends it to the file (one line = one press).
// Analysis: the offset that always has one value on OK lines and always a different value on FAIL lines
// is the game's "dodge is not processed" field.
void EntityAttackDetector::writePressProbe(const char* label) {
    if (pressProbeFile_.empty() || !pressBodyOk_) return;
    pressBodyOk_ = false;
    std::FILE* f = std::fopen(pressProbeFile_.c_str(), "ab");
    if (!f) return;
    std::fprintf(f, "%s %.1f", label, lg::elapsed_ms());
    const std::size_t n = pressBody_.size() / 4;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t w = 0;
        std::memcpy(&w, pressBody_.data() + 4 * i, 4);
        std::fprintf(f, " %08X", w);
    }
    std::fputc('\n', f);
    std::fclose(f);
}

void EntityAttackDetector::noteDodgeSent(double now_ms) {
    dodgeSentMs_ = now_ms;
    {   // Diagnostics: readiness age at the moment of the press + the game's cooldown duration (on the verification lines).
        const LocalDodge dbgNow = readLocalDodge();
        dodgeReadyAgeAtSend_ = dbgNow.readyAgeMs;
        dodgeCdLenAtSend_ = dbgNow.cdLen;
    }
    if (!pressProbeFile_.empty() && local_ != 0) {
        pressBody_.assign(kPressBodyBytes, 0);
        pressBodyOk_ = proc_.readRaw(local_, pressBody_.data(), pressBody_.size());
    }
    if (threatObj_ != 0) {
        ++threatPresses_;
        pressedInst_ = threatInst_;
        auto it = seen_.find(threatInst_);
        if (it != seen_.end()) {
            it->second.pressed = true;
            it->second.pressMs = now_ms;
        }
    }
    if (decisionValid_) {
        // Value at the moment of the decision: when read after the press, the game may already have
        // accepted the dodge and the change would never be seen.
        startAtSend_ = startAtDecision_;
        dashAtSend_ = dashAtDecision_;
        decisionValid_ = false;
        awaitingDodge_ = true;
        return;
    }
    const LocalDodge d = readLocalDodge();
    if (!d.ok) {
        awaitingDodge_ = false;
        return;
    }
    startAtSend_ = d.start;
    dashAtSend_ = d.dashStart;
    awaitingDodge_ = true;
}

DetectResult EntityAttackDetector::poll(double now_ms) {
    DetectResult r{};
    r.snap.t_ms = now_ms;
    threatView_ = ThreatView{};

    if (!configured_) {
        r.status = DetectorStatus::NotConfigured;
        r.reason = "missing config: " + join(missing_);
        return r;
    }

    if (!proc_.attached() || !proc_.alive()) {
        stopScanner();
        opponent_ = 0;
        opponents_.clear();
        local_ = 0;
        reader_.reset();
        airResolved_ = false;
        haveLastAttack_ = false;
        r.status = DetectorStatus::NoProcess;
        r.reason = "no process";
        return r;
    }

    if (!ensureReader()) {
        r.status = DetectorStatus::NoTarget;
        r.reason = "AVM2 reader not ready";
        return r;
    }
    if (!scanThread_.joinable()) {
        stopScan_ = false;
        scanNow_ = true;
        scanThread_ = std::thread(&EntityAttackDetector::scanLoop, this);
    }

    // Get the latest result of the background scan (non-blocking).
    {
        std::lock_guard<std::mutex> lk(selMu_);
        if (publishedSeq_ != consumedSeq_) {
            consumedSeq_ = publishedSeq_;
            lastRosterSize_ = published_.rosterSize;
            lastDiagLine_ = published_.diagLine;
            if (published_.valid) {
                const bool changed = (published_.local != local_) ||
                                     (published_.opponents != opponents_);
                local_ = published_.local;
                opponents_ = published_.opponents;
                mates_ = published_.mates;
                std::map<std::uintptr_t, std::uint32_t> kept;
                for (const auto o : opponents_) {
                    const auto it = lastInstBy_.find(o);
                    if (it != lastInstBy_.end()) kept[o] = it->second;
                }
                lastInstBy_.swap(kept);
                opponent_ = opponents_.front();
                if (changed) {
                    LOGI("targets: own id=%d, %zu opponents, %zu teammates (%zu entities, %zu matches)",
                         published_.localId, opponents_.size(), mates_.size(),
                         published_.rosterSize, published_.games);
                    if (!published_.teamLine.empty()) {
                        LOGI("team reading: %s", published_.teamLine.c_str());
                    }
                    if (!published_.diagLine.empty()) {
                        LOGI("[scan] %s", published_.diagLine.c_str());
                        diagLoggedMs_ = now_ms;
                    }
                }
            }
        }
    }

    if (opponents_.empty()) {
        requestScan();
        // When no entity passes, write once every 15 seconds at which step of the scan they were eliminated:
        // "aday=0" (candidates=0) means there is no Entity in the heap at all (really not in a match); "aday>0" means
        // there are candidates but one verification step does not hold -> that step's ASSUMPTION is wrong.
        if (lastRosterSize_ == 0 && !lastDiagLine_.empty() &&
            now_ms - diagLoggedMs_ > 15000.0) {
            diagLoggedMs_ = now_ms;
            LOGI("[scan] no entity | %s", lastDiagLine_.c_str());
        }
        r.status = DetectorStatus::NoTarget;
        r.reason = (lastRosterSize_ == 0) ? "no entity found (not in a match?)" : "could not select an opponent";
        return r;
    }

    // Our own position (for the distance gate).
    double selfX = 0.0, selfY = 0.0;
    bool haveSelf = false;
    if (local_ != 0 && reader_) {
        entscan::EntitySnapshot meSnap{};
        if (reader_->read(local_, meSnap)) {
            selfX = meSnap.x;
            selfY = meSnap.y;
            haveSelf = true;
        }
    }

    // Scan all opponents: pick the nearest one inside the gate that started a new attack instance (d6R).
    bool anyValid = false;
    bool triggered = false;
    bool edgeOutside = false;
    double bestDist = 1.0e18;
    std::uintptr_t bestObj = 0;
    double nearestDist = 1.0e18;
    entscan::EntitySnapshot nearestSnap{};
    std::int32_t nearestAttack = 0;
    std::vector<std::uintptr_t> stillValid;
    std::map<std::uintptr_t, double> distNow;              // opponent -> distance
    std::map<std::uintptr_t, std::uint32_t> attackingNow;  // opponent -> current attack instance (0 = none)
    std::uint32_t bestInst = 0;
    std::vector<std::uint32_t> freshNow;                   // attacks started this round (for the log)
    // The nearest attack that started outside the gate: tracked if there is no threat; the distance is checked at press time.
    std::uintptr_t outObj = 0;
    std::uint32_t outInst = 0;
    double outDist = 1.0e18;
    // Did this power start from this far away and hit (guc_zamanlari.csv start distance)?
    auto farLimit = [&](std::uint32_t power) {
        const auto it = timing_.find(power);
        return (it != timing_.end() && it->second.maxStartDist > 0.0) ? it->second.maxStartDist + farSlack_ : -1.0;
    };

    for (const auto obj : opponents_) {
        entscan::EntitySnapshot opp{};
        if (!reader_ || !reader_->read(obj, opp)) continue;
        const PowerNow pw = readPower(obj, false);
        if (!pw.ok) continue;
        stillValid.push_back(obj);
        anyValid = true;

        // Distance: two-dimensional (the measurements were made this way, probe attackwatch).
        const double dist = haveSelf ? distance2D(selfX, selfY, opp.x, opp.y) : -1.0;
        if (dist >= 0.0 && dist < nearestDist) {
            nearestDist = dist;
            nearestSnap = opp;
            nearestAttack = static_cast<std::int32_t>(pw.inst);
        }

        // Attack start = a new attack instance (d6R). The phases of the same attack
        // (startup -> active -> recovery) carry the same d6R and do not trigger again.
        const auto prevIt = lastInstBy_.find(obj);
        const bool havePrev = prevIt != lastInstBy_.end();
        const bool fresh = havePrev && pw.inst != 0 && pw.inst != prevIt->second;
        lastInstBy_[obj] = pw.inst;
        distNow[obj] = dist;
        attackingNow[obj] = pw.inst;
        if (!fresh) continue;

        AttackRec rec;
        rec.obj = obj;
        rec.power = readPower(obj, true).power;
        rec.startMs = now_ms;
        rec.startDist = dist;
        bool gateOk = (maxDistance_ < 0.0) || (dist >= 0.0 && dist <= maxDistance_);
        if (!gateOk && dist >= 0.0 && dist <= farLimit(rec.power)) {
            gateOk = true;
            rec.farKnown = true;
        }
        rec.gateOk = gateOk;
        seen_[pw.inst] = rec;
        freshNow.push_back(pw.inst);
        if (!gateOk) {
            edgeOutside = true;
            if (dist >= 0.0 && dist < outDist) {
                outDist = dist;
                outObj = obj;
                outInst = pw.inst;
            }
            continue;
        }
        if (dist < bestDist || bestObj == 0) {
            bestDist = dist;
            bestObj = obj;
            bestInst = pw.inst;
        }
        triggered = true;
    }

    if (!anyValid) {
        opponent_ = 0;
        opponents_.clear();
        requestScan();
        r.status = DetectorStatus::NoTarget;
        r.reason = "opponent objects became invalid";
        return r;
    }
    opponents_.swap(stillValid);
    opponent_ = opponents_.front();

    // Discard old records (a few seconds are enough for hit classification).
    for (auto it = seen_.begin(); it != seen_.end();) {
        if (now_ms - it->second.startMs > 5000.0) {
            it = seen_.erase(it);
        } else {
            ++it;
        }
    }

    r.snap.valid = true;
    r.snap.haveState = true;
    r.snap.opponentState = nearestAttack;
    r.snap.opponentObject = opponent_;
    r.snap.oppX = nearestSnap.x;
    r.snap.oppY = nearestSnap.y;
    if (haveSelf) {
        r.snap.havePositions = true;
        r.snap.selfX = selfX;
        r.snap.selfY = selfY;
        r.snap.distance = triggered ? bestDist : nearestDist;
    }

    const LocalDodge me = readLocalDodge();
    // A hit cuts our own attack on the same tick: the previous reading's instance also counts in the label (v8.7).
    ownInstPrevPoll_ = ownInstSeen_;
    if (me.ownInst != 0 && me.ownInst != ownInstSeen_) ownStartMs_ = now_ms;
    ownInstSeen_ = me.ownInst;
    const char* meText = !me.ok          ? "dodge state unreadable"
                         : awaitingDodge_ ? "waiting for the pressed dodge"
                         : !me.stateOk()  ? "KO / waiting to respawn"
                         : me.active      ? "dodge in progress"
                         : me.cooldown    ? "dodge on cooldown"
                         : me.ownPower    ? "your own attack is in progress"
                         : me.locked      ? "dodge locked (attack end)"
                                          : "dodge ready";

    // Every attack start (including those outside the gate): to match with a hit later.
    for (const auto inst : freshNow) {
        AttackRec& a = seen_[inst];
        a.startState = meText;  // v8.47: for the hit label
        LOGI("  [attack] %u power=%u distance=%.0f%s | %s", inst, a.power, a.startDist,
             a.farKnown ? " (outside the gate but this power hit from this distance)" : (a.gateOk ? "" : " OUTSIDE GATE: tracking"),
             meText);
    }

    // 1) Was the sent dodge processed? When the game accepts the dodge it writes the current game time
    //    to Entity._-a1k (Entity.Dodge); it returns to 0 when the cooldown ends.
    if (awaitingDodge_) {
        const double dt = now_ms - dodgeSentMs_;
        // Diagnostics (v8.10): readiness age at the moment of the press and the game's cooldown duration. NOT PROCESSED
        // presses are collected here; if the readiness age is small, the real cooldown is longer than the time since start
        // returned to zero (the derivation will be fixed).
        char dbg[96] = "";
        if (dodgeReadyAgeAtSend_ >= 0.0) {
            std::snprintf(dbg, sizeof(dbg), " [ready %.0f ms, game cd %u ms]", dodgeReadyAgeAtSend_,
                          dodgeCdLenAtSend_);
        } else if (dodgeCdLenAtSend_ != 0) {
            std::snprintf(dbg, sizeof(dbg), " [ready ?, game cd %u ms]", dodgeCdLenAtSend_);
        }
        if (me.ok && me.start != 0 && me.start != startAtSend_) {
            const double since = (lastVerifiedDodgeMs_ < -1.0e8) ? -1.0 : (dodgeSentMs_ - lastVerifiedDodgeMs_);
            if (since < 0.0) {
                LOGI("  dodge VERIFIED (+%.1f ms) [first]%s", dt, dbg);
            } else {
                LOGI("  dodge VERIFIED (+%.1f ms) [%.0f ms after the previous success]%s", dt, since, dbg);
            }
            writePressProbe("OK");
            lastVerifiedDodgeMs_ = dodgeSentMs_;
            awaitingDodge_ = false;
            if (threatInst_ == pressedInst_) threatObj_ = 0;  // the threat we pressed for was answered
            ++vstats_.verified;
            vstats_.lastOk = true;
            vstats_.lastLatencyMs = dt;
            vstats_.lastAtMs = now_ms;
        } else if (!me.ok) {
            if (dt > verifyMs_) awaitingDodge_ = false;  // cannot be verified (character disappeared)
        } else if (dt > verifyMs_ && me.active) {
            // a1k did not change but the dodge is in progress: the dodge started before the press (the player's own press).
            LOGI("  dodge was already in progress (started before the press), not counted as failed | %s",
                 selfStateText().c_str());
            awaitingDodge_ = false;
            if (threatInst_ == pressedInst_) threatObj_ = 0;
            ++vstats_.alreadyActive;
        } else if (dt > verifyMs_) {
            const bool canRetry = threatObj_ != 0 && threatPresses_ <= maxRetries_;
            const bool dashed = offDashStart_ && me.dashStart != 0 && me.dashStart != dashAtSend_;
            LOGW("  dodge NOT PROCESSED (%.0f ms)%s%s%s | %s", verifyMs_,
                 dashed ? ": the game did a DASH (a direction key was held)" : "", canRetry ? ", will retry" : "",
                 dbg, selfStateText().c_str());
            writePressProbe("FAIL");
            awaitingDodge_ = false;
            ++vstats_.failed;
            vstats_.lastOk = false;
            vstats_.lastLatencyMs = -1.0;
            vstats_.lastAtMs = now_ms;
        }
    }

    // 1b) Was I hit? On the victim side _-m1D = the instance of the attack that hit (_-72h._-I2a).
    if (offHitBy_ && local_ != 0) {
        if (const auto hb = proc_.read<std::uint32_t>(local_ + *offHitBy_)) {
            if (haveLastHit_ && *hb != lastHitBy_ && *hb != 0) {
                ++vstats_.hitsTaken;
                const auto it = seen_.find(*hb);
                const AttackRec* a = (it != seen_.end()) ? &it->second : nullptr;
                const char* ctx = "no trigger";
                if (a != nullptr && a->pressed) {
                    ctx = me.active     ? "DURING the dodge (invulnerability was not enough)"
                          : me.cooldown ? "dodge was done, it hit AFTER it ended"
                                        : "dodge was pressed but did not start";
                } else if (a != nullptr && a->stunWait) {
                    ctx = "hit while stunned (the game would not process the dodge, it was held)";
                } else if (a != nullptr && a->vetoed) {
                    ctx = "dodge was WITHHELD (bot: will not reach) but it HIT";
                } else if (a != nullptr && a->held) {
                    ctx = "dodge was HELD (bot: a later phase hits) but it HIT EARLY";
                } else if (a != nullptr && !a->gateOk) {
                    ctx = (*hb == threatInst_ && threatObj_ != 0)
                              ? "started outside the gate, was being tracked, hit without entering the gate"
                              : "no trigger: started outside the distance gate";
                } else if (*hb == threatInst_ && threatObj_ != 0) {
                    // v8.47: me is read AFTER the hit and the lock bit (memory.off_dodge_locked 0x3C = off_hitstun) becomes 1 as stun
                    // on the tick of the hit: in the v8.41..v8.44 online logs, lock=1 in 262 of 286 hits, and "trigger
                    // existed, not pressed" was never written. The label is chosen from the state at the attack start (the "[attack]" line).
                    const char* ss = a != nullptr ? a->startState : nullptr;
                    if (ss != nullptr && std::strcmp(ss, "dodge on cooldown") == 0) {
                        ctx = "trigger existed, dodge was on cooldown at the attack start";
                    } else if (ss != nullptr && std::strcmp(ss, "your own attack is in progress") == 0) {
                        ctx = "trigger existed, your own attack was in progress at the attack start";
                    } else if (ss != nullptr && std::strcmp(ss, "dodge in progress") == 0) {
                        ctx = "trigger existed, dodge was in progress at the attack start";
                    } else if (ss != nullptr && std::strcmp(ss, "dodge locked (attack end)") == 0) {
                        ctx = "trigger existed, dodge was locked at the attack start (attack end)";
                    } else if (ss != nullptr && std::strcmp(ss, "dodge ready") == 0) {
                        ctx = "trigger existed, dodge was ready at the attack start, not pressed";
                    } else {
                        ctx = me.ready() ? "trigger existed, not pressed" : "trigger existed, dodge was not ready";
                    }
                } else if (a == nullptr) {
                    ctx = "no trigger: attack start was not seen";
                } else if (a->becameThreat) {
                    ctx = "trigger existed, the wait dropped or a new attack came";
                }
                char info[200] = "";
                if (a != nullptr) {
                    const auto dn = distNow.find(a->obj);
                    const int n = std::snprintf(info, sizeof(info), "power=%u +%.0f ms since start, distance %.0f -> %.0f",
                                                a->power, now_ms - a->startMs, a->startDist,
                                                dn != distNow.end() ? dn->second : -1.0);
                    if (a->pressMs >= 0.0 && n > 0 && n < static_cast<int>(sizeof(info))) {
                        std::snprintf(info + n, sizeof(info) - n, ", +%.0f ms since the press", now_ms - a->pressMs);
                    }
                } else {
                    std::snprintf(info, sizeof(info), "no start");
                }
                // While our own attack is in progress (v8.6): the game locks the dodge (IsDodgeLocked), a separate label instead of "dodge was not ready" /
                // "no trigger". Labels for a pressed dodge (dodge duration / cooldown) stay as they are.
                // Source: v8 + v8.1 + v8.2 logs, own_power != 0 in 37 of 86 hits (29 of them "dodge was not ready").
                std::string hitLabel = ctx;
                if ((me.ownInst != 0 || ownInstPrevPoll_ != 0) && !(a != nullptr && a->pressed)) {
                    const double rel = (a != nullptr && ownStartMs_ >= 0.0) ? ownStartMs_ - a->startMs : 0.0;
                    hitLabel = a == nullptr || ownStartMs_ < 0.0
                              ? "hit while your own attack was in progress"
                              : (rel <= 0.0 ? "hit while your own attack was in progress (you started first)"
                                            : "hit while your own attack was in progress (you attacked after the opponent's attack started)");
                    char ob[120];
                    if (a != nullptr && ownStartMs_ >= 0.0) {
                        std::snprintf(ob, sizeof(ob), ", your attack %+.0f ms from the opponent's", rel);
                    } else {
                        ob[0] = 0;
                    }
                    LOGW("  YOU WERE HIT (attack %u): %s | %s%s | dodge label: %s | %s", *hb, hitLabel.c_str(), info, ob, ctx,
                         selfStateText().c_str());
                } else {
                    LOGW("  YOU WERE HIT (attack %u): %s | %s | %s", *hb, ctx, info, selfStateText().c_str());
                }
                ++vstats_.hitWhy[hitLabel];
                // Learn. Clean: no dodge during the attack (neither in progress nor on cooldown at the hit) -> the time is real.
                // Late: this attack was pressed for, the dodge ended (cooldown) and then it hit -> must be pressed later.
                if (a != nullptr && a->power != 0 && me.ok && !me.active) {
                    const double delay = now_ms - a->startMs;
                    const bool clean = !me.cooldown;
                    const bool late = a->pressed && me.cooldown;
                    if (delay > 0.0 && delay < 1200.0 && (clean || late)) {
                        addTimingSample(a->power, delay, a->startDist, late, true);
                        std::string how;
                        const double at = pressAtFor(a->power, &how);
                        LOGI("  [timing] power=%u +%.0f ms %s learned -> %s, will now be pressed at +%.0f ms", a->power,
                             delay, late ? "(LATE: after the dodge ended)" : "(clean)", how.c_str(), at);
                    }
                }
                if (*hb == threatInst_) threatObj_ = 0;  // pressing is pointless for this attack now
            }
            lastHitBy_ = *hb;
            haveLastHit_ = true;
        }
    }

    // 2) If a new attack started, it becomes the threat. It is also recorded while a pressed dodge is on its way
    //    (it used to be ignored); the press decision is made once the dodge is ready.
    if (triggered) {
        const auto& a = seen_[bestInst];
        if (a.power != 0) lastMoveId_ = static_cast<std::int32_t>(a.power);
        seen_[bestInst].becameThreat = true;
        threatObj_ = bestObj;
        threatInst_ = bestInst;
        threatSinceMs_ = now_ms;
        threatStartDist_ = bestDist;
        threatPresses_ = 0;
        threatWaitLogged_ = false;
        threatFarLogged_ = false;
        threatTimingLogged_ = false;
        threatGateLogged_ = false;
        threatVetoed_ = false;
        threatHeld_ = false;
        threatKeepAliveMs_ = -1.0;
        threatGateDist_ = maxDistance_;
        if (a.farKnown) threatGateDist_ = std::max(maxDistance_, farLimit(a.power));
    } else if (outObj != 0 && threatObj_ == 0) {
        // Started outside the gate: tracked as a threat, pressed if the opponent enters the gate.
        seen_[outInst].becameThreat = true;
        threatObj_ = outObj;
        threatInst_ = outInst;
        threatSinceMs_ = now_ms;
        threatStartDist_ = outDist;
        threatPresses_ = 0;
        threatWaitLogged_ = false;
        threatFarLogged_ = false;
        threatTimingLogged_ = false;
        threatGateLogged_ = false;
        threatVetoed_ = false;
        threatHeld_ = false;
        threatKeepAliveMs_ = -1.0;
        threatGateDist_ = maxDistance_;
    }

    // 3) Is the threat still valid? (the opponent is still in the same attack, within distance, the wait time has not expired)
    bool alive = false;
    bool gateNow = false;  // distance gate at press time: with the current distance
    double threatDist = -1.0;
    if (threatObj_ != 0) {
        const auto ai = attackingNow.find(threatObj_);
        const auto di = distNow.find(threatObj_);
        threatDist = (di != distNow.end()) ? di->second : -1.0;
        gateNow = (maxDistance_ < 0.0) || (threatDist >= 0.0 && threatDist <= threatGateDist_);
        double deadline = maxWaitMs_;
        if (const double at = pressAtFor(seen_[threatInst_].power, nullptr); at >= 0.0) {
            deadline = std::max(deadline, at + 150.0);
        }
        if (threatKeepAliveMs_ > 0.0) deadline = std::max(deadline, threatKeepAliveMs_);
        // Power table horizon (v8.14): a charged / long attack is not dropped while it can still hit. Source: 2026-12-05
        // offline match, power 707 (charge 75 frames) started from 764 and 1112, the threat dropped at 846 ms, it hit at +1125 / +951 ms
        // (the second was the last stock).
        if (horizonOn_ && hitHorizon_) {
            const double hz = hitHorizon_(seen_[threatInst_].power);
            if (hz > 0.0) deadline = std::max(deadline, std::min(hz, horizonCapMs_));
        }
        alive = ai != attackingNow.end() && ai->second == threatInst_ && (now_ms - threatSinceMs_) <= deadline;
        if (!alive && !awaitingDodge_) {
            if (threatWaitLogged_ || threatFarLogged_ || threatTimingLogged_) {
                LOGI("  pending attack dropped (%.0f ms): %s", now_ms - threatSinceMs_,
                     (now_ms - threatSinceMs_) > maxWaitMs_ ? "wait time expired" : "attack ended / out of range");
            }
            threatObj_ = 0;
        }
    }

    // 4) Press?
    bool fire = false;
    std::string why;
    if (threatObj_ != 0 && alive && !awaitingDodge_) {
        const double elapsed = now_ms - threatSinceMs_;
        if (!gateNow) {
            why = "attack out of range, will press if it approaches";
            if (!threatGateLogged_) {
                threatGateLogged_ = true;
                LOGI("  attack out of range (%.0f > %.0f): will press if it enters the gate", threatDist,
                     threatGateDist_);
            }
        } else if (!me.ok) {
            // Dodge state unreadable: old behavior (only the new-attack edge + time estimate).
            if (triggered && (now_ms - dodgeSentMs_) >= dodgeCooldownMs_) {
                fire = true;
                why = "attack started (power " + std::to_string(lastMoveId_) + ", " +
                      std::to_string(opponents_.size()) + " opponents) [dodge state unreadable]";
            } else if (triggered) {
                why = "attack but dodge on cooldown (estimate)";
            }
            if (!fire) threatObj_ = 0;
        } else if (threatPresses_ > maxRetries_) {
            threatObj_ = 0;
        } else if (me.ready()) {
            // An attack that starts far away: a dodge pressed early (288 ms) used to end before the hit.
            // Press when the opponent approaches near_distance or when far_delay_ms elapses.
            bool timeOk = true;
            char tb[224] = "";
            const std::uint32_t tp = seen_[threatInst_].power;
            std::string how;
            bool shifted = false;
            const double pressAt = pressAtFor(tp, &how, &shifted);
            if (pressAt >= 0.0 && threatPresses_ == 0) {
                // Known power: press according to the learned hit time.
                if (elapsed >= pressAt) {
                    std::snprintf(tb, sizeof(tb), ", %s, pressed at +%.0f ms", how.c_str(), elapsed);
                } else {
                    timeOk = false;
                    why = "known power, waiting for the press time";
                    if (!threatTimingLogged_) {
                        threatTimingLogged_ = true;
                        LOGI("  %s: will press at +%.0f ms", how.c_str(), pressAt);
                    }
                }
            } else if (nearDistance_ > 0.0 && threatStartDist_ > nearDistance_ && threatPresses_ == 0) {
                if (threatDist >= 0.0 && threatDist <= nearDistance_) {
                    std::snprintf(tb, sizeof(tb), ", approached %.0f -> %.0f (%.0f ms)", threatStartDist_, threatDist,
                                  elapsed);
                } else if (elapsed >= farDelayMs_) {
                    std::snprintf(tb, sizeof(tb), ", far attack (%.0f), after %.0f ms", threatDist, elapsed);
                } else {
                    timeOk = false;
                    why = "far attack, waiting for it to approach";
                    if (!threatFarLogged_) {
                        threatFarLogged_ = true;
                        LOGI("  far attack (distance %.0f > %.0f): will press when it approaches or after %.0f ms",
                             threatStartDist_, nearDistance_, farDelayMs_);
                    }
                }
            }
            // If the bot says "this attack will not reach", the dodge is withheld (so it does not go on cooldown); if it says "the hit is in a later phase"
            // it is held; if it says "press now" (the hit time planned by the opponent CPU was read from memory)
            // the learned timing is not waited for. Asked again every round. Only on the first press.
            std::string botNote;
            if (fireVeto_ && threatPresses_ == 0) {
                std::string vw;
                double keep = -1.0;
                double hitIn = -1.0;
                auto& a0 = seen_[threatInst_];
                const FireCall call = fireVeto_(a0.power, threatObj_, threatSinceMs_, learnedMaxStartDist(a0.power),
                                                vw, keep, hitIn);
                if (keep > 0.0) threatKeepAliveMs_ = std::max(threatKeepAliveMs_, keep);
                // If, while waiting for the chain shift, the bot knows the first hit is near (CPU plan / table):
                // press safe_lead before the latest hit.
                const double latestOk = hitIn >= 0.0 ? elapsed + hitIn - safeLeadMs_ : 1.0e9;
                if (!timeOk && (call == FireCall::Press || call == FireCall::PressNow) && shifted) {
                    if (elapsed >= std::min(pressAt, latestOk)) {
                        std::snprintf(tb, sizeof(tb), ", %s; bot hit in +%.0f ms, pressed at +%.0f ms",
                                      how.c_str(), hitIn, elapsed);
                        timeOk = true;
                    } else {
                        why = "chain shift: waiting for the press time";
                    }
                } else if (call == FireCall::PressNow && !timeOk) {
                    std::snprintf(tb, sizeof(tb), ", bot timing (+%.0f ms, the learned time was not waited for)", elapsed);
                    timeOk = true;
                }
                if (call == FireCall::Wait) {
                    timeOk = false;
                    why = "dodge is being held (the game would not process it): " + vw;
                    a0.stunWait = true;
                    if (!threatHeld_) {
                        threatHeld_ = true;
                        ++vstats_.waits;
                        LOGI("  dodge HELD (power %u, distance %.0f, +%.0f ms): %s", a0.power, threatDist, elapsed,
                             vw.c_str());
                    }
                } else if (call == FireCall::Veto) {
                    timeOk = false;
                    why = "dodge withheld: " + vw;
                    a0.vetoed = true;
                    threatHeld_ = false;
                    if (!threatVetoed_) {
                        threatVetoed_ = true;
                        ++vstats_.vetoes;
                        LOGI("  dodge WITHHELD (power %u, distance %.0f, +%.0f ms): %s", a0.power, threatDist, elapsed,
                             vw.c_str());
                    }
                } else if (call == FireCall::Hold || call == FireCall::HoldCharge) {
                    std::string capHow;
                    const double cap =
                        (holdCap_ && call == FireCall::Hold) ? holdCapFor(a0.power, a0.startDist, &capHow) : -1.0;
                    // The fixed part of the reason (up to the first number): logged if the reason changes while holding.
                    const std::string holdKey = vw.substr(0, vw.find_first_of("+-0123456789"));
                    if (cap >= 0.0 && elapsed >= cap) {
                        // The bot wants to hold but this power has hit earlier from this distance: press at the cap.
                        LOGI("  hold CUT (power %u, distance %.0f, +%.0f ms): %s; bot: %s", a0.power, threatDist,
                             elapsed, capHow.c_str(), vw.c_str());
                        std::snprintf(tb, sizeof(tb), ", hold cap: %s, pressed at +%.0f ms", capHow.c_str(),
                                      elapsed);
                        a0.held = true;
                        threatVetoed_ = false;
                        threatHeld_ = false;
                        timeOk = true;
                        ++vstats_.holdCuts;
                        botNote = vw;
                    } else {
                        timeOk = false;
                        why = "dodge is being held: " + vw;
                        a0.held = true;
                        threatVetoed_ = false;
                        if (threatHeld_ && holdKey != threatHoldKey_) {
                            threatHoldKey_ = holdKey;
                            LOGI("  hold reason changed (power %u, distance %.0f, +%.0f ms): %s", a0.power, threatDist,
                                 elapsed, vw.c_str());
                        }
                        if (!threatHeld_) {
                            threatHeld_ = true;
                            threatHoldKey_ = holdKey;
                            ++vstats_.holds;
                            if (cap >= 0.0) {
                                LOGI("  dodge HELD (power %u, distance %.0f, +%.0f ms): %s | cap +%.0f ms (%s)",
                                     a0.power, threatDist, elapsed, vw.c_str(), cap, capHow.c_str());
                            } else {
                                LOGI("  dodge HELD (power %u, distance %.0f, +%.0f ms): %s", a0.power, threatDist,
                                     elapsed, vw.c_str());
                            }
                        }
                    }
                } else {
                    const char* next = timeOk ? "pressing" : "waiting for timing";
                    if (threatVetoed_) LOGI("  withhold lifted (distance %.0f, +%.0f ms): %s", threatDist, elapsed, next);
                    if (threatHeld_) LOGI("  hold ended (distance %.0f, +%.0f ms): %s", threatDist, elapsed, next);
                    threatVetoed_ = false;
                    threatHeld_ = false;
                    botNote = vw;
                }
            }
            if (timeOk) {
                fire = true;
                const auto& a = seen_[threatInst_];
                if (threatPresses_ > 0) {
                    why = "retry " + std::to_string(threatPresses_) + "/" + std::to_string(maxRetries_) +
                          ": the previous press was not processed";
                } else if (threatWaitLogged_) {
                    char b[96];
                    std::snprintf(b, sizeof(b), "dodge became ready, pressing for the pending attack (waited %.0f ms)",
                                  elapsed);
                    why = b;
                } else {
                    why = "attack started (power " + std::to_string(a.power) + ", " +
                          std::to_string(opponents_.size()) + " opponents)";
                }
                why += tb;
                if (!botNote.empty()) why += " | bot: " + botNote;
            }
        } else {
            why = !me.stateOk() ? "attack but KO / waiting to respawn"
                  : me.active   ? "attack but dodge in progress"
                  : me.cooldown ? "attack but dodge on cooldown"
                  : me.ownPower ? "attack but your own attack is in progress"
                                : "attack but dodge locked (attack end)";
            if (!threatWaitLogged_) {
                threatWaitLogged_ = true;
                LOGI("  %s, will wait up to %.0f ms for it to become ready", why.c_str(), maxWaitMs_);
            }
        }
    }

    if (threatObj_ != 0) {
        threatView_.pending = true;
        threatView_.inGate = gateNow;
        threatView_.obj = threatObj_;
        threatView_.power = seen_[threatInst_].power;
        threatView_.sinceMs = threatSinceMs_;
        threatView_.pressAtMs = pressAtFor(threatView_.power, nullptr);
        threatView_.distance = threatDist;
        threatView_.vetoed = threatVetoed_ && !fire;
        threatView_.held = threatHeld_ && !fire;
    }
    threatView_.awaiting = awaitingDodge_ || fire;

    if (fire) {
        // Dodge fields at the moment of the decision, for verification (reading after the press may be too late).
        decisionValid_ = me.ok;
        startAtDecision_ = me.start;
        dashAtDecision_ = me.dashStart;
        if (threatDist >= 0.0) r.snap.distance = threatDist;
        r.status = DetectorStatus::AttackDetected;
        r.reason = why;
    } else {
        decisionValid_ = false;
        r.status = DetectorStatus::Idle;
        if (!why.empty()) {
            r.reason = why;
        } else if (edgeOutside) {
            r.reason = "attack but out of range";
        }
    }
    return r;
}

std::string EntityAttackDetector::defenseSummary() const {
    const auto& v = vstats_;
    char b[320];
    std::snprintf(b, sizeof(b),
                  "dodge %llu verified, %llu not processed, %llu already in progress | bot: hold %llu (cut at cap %llu), "
                  "withhold %llu, game-would-not-process hold %llu | hits taken %llu",
                  static_cast<unsigned long long>(v.verified), static_cast<unsigned long long>(v.failed),
                  static_cast<unsigned long long>(v.alreadyActive), static_cast<unsigned long long>(v.holds),
                  static_cast<unsigned long long>(v.holdCuts), static_cast<unsigned long long>(v.vetoes),
                  static_cast<unsigned long long>(v.waits), static_cast<unsigned long long>(v.hitsTaken));
    std::string out = b;
    if (!v.hitWhy.empty()) {
        std::vector<std::pair<std::uint64_t, std::string>> w;
        for (const auto& [k, n] : v.hitWhy) w.emplace_back(n, k);
        std::sort(w.begin(), w.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        out += ":";
        for (std::size_t i = 0; i < w.size(); ++i) {
            out += (i == 0 ? " " : ", ") + w[i].second + " " + std::to_string(w[i].first);
        }
    }
    return out;
}
