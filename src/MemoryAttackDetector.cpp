#include "MemoryAttackDetector.hpp"

#include <windows.h>

#include "Log.hpp"
#include "Strings.hpp"

namespace {

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) out += ", ";
        out += v[i];
    }
    return out;
}

const std::vector<std::string> kRequiredKeys = {
    "memory.module",
    "memory.module_size",
    "memory.static_rva",
    "memory.chain_opponent",
    "memory.off_state",
    "memory.attack_states",
};

} // namespace

MemoryAttackDetector::MemoryAttackDetector(Process& proc, const Config& cfg)
    : proc_(proc), cfg_(cfg) {
    configured_ = resolveLayout();
    coordLimit_ = cfg_.f64Or("memory.coord_abs_limit", 1.0e7);
    maxDistance_ = cfg_.f64Or("trigger.max_distance", -1.0);
}

std::vector<std::string> MemoryAttackDetector::missingKeys() const { return missing_; }

bool MemoryAttackDetector::resolveLayout() {
    missing_ = cfg_.missing(kRequiredKeys);
    if (!missing_.empty()) return false;

    layout_.moduleName = strs::widen(*cfg_.str("memory.module"));
    layout_.moduleSize = cfg_.u64("memory.module_size");
    layout_.staticRva = *cfg_.u64("memory.static_rva");
    layout_.chainOpponent = *cfg_.u64List("memory.chain_opponent");
    layout_.offState = *cfg_.u64("memory.off_state");
    layout_.attackStates = *cfg_.i64List("memory.attack_states");

    if (const auto self = cfg_.u64List("memory.chain_self")) layout_.chainSelf = *self;
    layout_.offPosX = cfg_.u64("memory.off_pos_x");
    layout_.offPosY = cfg_.u64("memory.off_pos_y");
    layout_.posIsDouble = cfg_.boolOr("memory.pos_is_double", true);

    if (layout_.moduleName.empty() || layout_.chainOpponent.empty() || layout_.attackStates.empty()) {
        missing_.push_back("memory.* (empty/invalid value)");
        return false;
    }
    return true;
}

std::optional<double> MemoryAttackDetector::readCoord(std::uintptr_t addr) const {
    if (layout_.posIsDouble) {
        const auto v = proc_.read<double>(addr);
        if (!v) return std::nullopt;
        if (!plausibleCoord(*v, coordLimit_)) return std::nullopt;
        return *v;
    }
    const auto v = proc_.read<float>(addr);
    if (!v) return std::nullopt;
    const double d = static_cast<double>(*v);
    if (!plausibleCoord(d, coordLimit_)) return std::nullopt;
    return d;
}

std::optional<std::uintptr_t> MemoryAttackDetector::objectFor(
    const std::vector<std::uint64_t>& chain) const {
    if (chain.empty()) return std::nullopt;
    const std::uintptr_t base = module_.base + static_cast<std::uintptr_t>(layout_.staticRva);
    if (!proc_.inModule(module_, base, static_cast<std::size_t>(proc_.pointerSize()))) {
        return std::nullopt;  // static RVA is outside the module -> wrong build/config
    }
    return proc_.resolveChain(base, chain);
}

DetectResult MemoryAttackDetector::poll(double now_ms) {
    DetectResult r{};
    r.snap.t_ms = now_ms;

    if (!configured_) {
        r.status = DetectorStatus::NotConfigured;
        r.reason = "missing config: " + join(missing_);
        return r;
    }

    if (!proc_.attached() || !proc_.alive()) {
        haveLastState_ = false;
        lastObject_ = 0;
        moduleResolved_ = false;
        r.status = DetectorStatus::NoProcess;
        r.reason = "no process";
        return r;
    }

    if (!moduleResolved_) {
        ModuleInfo m{};
        if (!proc_.findModule(layout_.moduleName, m)) {
            r.status = DetectorStatus::NoTarget;
            r.reason = "module not found";
            return r;
        }
        if (layout_.moduleSize && m.size != static_cast<std::size_t>(*layout_.moduleSize)) {
            if (!moduleWarned_) {
                LOGE("module size mismatch: running %zu, config %llu -> the offsets do not belong to this build, "
                     "detector disabled",
                     m.size, static_cast<unsigned long long>(*layout_.moduleSize));
                moduleWarned_ = true;
            }
            r.status = DetectorStatus::NotConfigured;
            r.reason = "module size does not match the config (different build)";
            return r;
        }
        module_ = m;
        moduleResolved_ = true;
        LOGI("module resolved: base=0x%llx size=%zu ptr=%d bit",
             static_cast<unsigned long long>(m.base), m.size, proc_.pointerSize() * 8);
    }

    const auto opponent = objectFor(layout_.chainOpponent);
    if (!opponent) {
        haveLastState_ = false;
        lastObject_ = 0;
        r.status = DetectorStatus::NoTarget;
        r.reason = "opponent chain could not be resolved";
        return r;
    }

    // If the object changed (new match, new character, GC relocation), the old state is discarded.
    if (*opponent != lastObject_) {
        lastObject_ = *opponent;
        haveLastState_ = false;
    }
    r.snap.opponentObject = *opponent;

    const std::uintptr_t stateAddr = *opponent + static_cast<std::uintptr_t>(layout_.offState);
    const auto state = proc_.read<std::int32_t>(stateAddr);
    if (!state) {
        haveLastState_ = false;
        r.status = DetectorStatus::NoTarget;
        r.reason = "state could not be read";
        return r;
    }
    r.snap.haveState = true;
    r.snap.opponentState = *state;

    // Distance gate: if both chains and the position offsets exist.
    bool gateOk = true;
    if (maxDistance_ >= 0.0) {
        const bool canMeasure = !layout_.chainSelf.empty() && layout_.offPosX && layout_.offPosY;
        if (!canMeasure) {
            if (!distanceGateWarned_) {
                LOGW("trigger.max_distance is set but memory.chain_self / off_pos_x / off_pos_y "
                     "are unset -> distance gate disabled");
                distanceGateWarned_ = true;
            }
        } else {
            const auto self = objectFor(layout_.chainSelf);
            if (!self) {
                r.status = DetectorStatus::NoTarget;
                r.reason = "own chain could not be resolved";
                return r;
            }
            const auto sx = readCoord(*self + static_cast<std::uintptr_t>(*layout_.offPosX));
            const auto sy = readCoord(*self + static_cast<std::uintptr_t>(*layout_.offPosY));
            const auto ox = readCoord(*opponent + static_cast<std::uintptr_t>(*layout_.offPosX));
            const auto oy = readCoord(*opponent + static_cast<std::uintptr_t>(*layout_.offPosY));
            if (!sx || !sy || !ox || !oy) {
                r.status = DetectorStatus::NoTarget;
                r.reason = "position unreadable/implausible";
                return r;
            }
            r.snap.havePositions = true;
            r.snap.selfX = *sx;
            r.snap.selfY = *sy;
            r.snap.oppX = *ox;
            r.snap.oppY = *oy;
            r.snap.distance = distance2D(*sx, *sy, *ox, *oy);
            gateOk = r.snap.distance <= maxDistance_;
        }
    }

    r.snap.valid = true;

    const bool inAttack = isAttackState(*state, layout_.attackStates);
    const bool wasInAttack = haveLastState_ && isAttackState(lastState_, layout_.attackStates);
    const bool edge = haveLastState_ && inAttack && !wasInAttack;

    lastState_ = *state;
    haveLastState_ = true;

    if (edge && gateOk) {
        r.status = DetectorStatus::AttackDetected;
        r.reason = "attack started";
    } else {
        r.status = DetectorStatus::Idle;
        if (edge && !gateOk) r.reason = "attack but out of range";
    }
    return r;
}
