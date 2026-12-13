#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

enum class DetectorStatus {
    NotConfigured,   // config missing -> feature off, no input sent
    NoProcess,       // no process / it closed
    NoTarget,        // chain could not be resolved (not in a match, no character, pointer moved)
    Idle,            // target is being read, no attack
    AttackDetected   // attack *start* seen (edge)
};

inline const char* toString(DetectorStatus s) {
    switch (s) {
        case DetectorStatus::NotConfigured:  return "NOT-CONFIGURED";
        case DetectorStatus::NoProcess:      return "NO-PROCESS";
        case DetectorStatus::NoTarget:       return "NO-TARGET";
        case DetectorStatus::Idle:           return "IDLE";
        case DetectorStatus::AttackDetected: return "ATTACK";
    }
    return "?";
}

// Raw state read in a single frame. A new snapshot is produced per frame;
// old/invalid snapshots are not carried over.
struct Snapshot {
    bool   valid = false;
    double t_ms = 0.0;

    bool          haveState = false;
    std::int32_t  opponentState = 0;

    bool   havePositions = false;
    double selfX = 0.0, selfY = 0.0;
    double oppX = 0.0, oppY = 0.0;
    double distance = -1.0;   // game units (the unit must be calibrated for Brawlhalla)

    std::uintptr_t opponentObject = 0;  // resolved object address (for stale detection)
};

struct DetectResult {
    DetectorStatus status = DetectorStatus::NotConfigured;
    Snapshot       snap{};
    std::string    reason;   // why Idle/NoTarget/NotConfigured
};

class IAttackDetector {
public:
    virtual ~IAttackDetector() = default;
    virtual const char* name() const = 0;
    virtual DetectResult poll(double now_ms) = 0;
    // Keys that are still unset in the config. If non-empty, the detector is disabled.
    virtual std::vector<std::string> missingKeys() const = 0;
};

// Pure function: testable without the game.
inline double distance2D(double ax, double ay, double bx, double by) {
    const double dx = ax - bx;
    const double dy = ay - by;
    return std::sqrt(dx * dx + dy * dy);
}

// Pure function: is the coordinate plausible? (rejects NaN/Inf and absurd values)
inline bool plausibleCoord(double v, double absLimit) {
    return std::isfinite(v) && std::fabs(v) <= absLimit;
}

// Pure function: is the state value in the attack set?
inline bool isAttackState(std::int32_t state, const std::vector<std::int64_t>& attackStates) {
    for (const auto s : attackStates) {
        if (static_cast<std::int64_t>(state) == s) return true;
    }
    return false;
}
