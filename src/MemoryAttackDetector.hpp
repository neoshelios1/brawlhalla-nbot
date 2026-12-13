#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Detector.hpp"
#include "Process.hpp"

// Reads the opponent's "state" field and catches the frame an attack starts.
// No offset is embedded in code: all of them come from the config and
// if any is missing the detector returns NotConfigured (no input is generated).
class MemoryAttackDetector final : public IAttackDetector {
public:
    MemoryAttackDetector(Process& proc, const Config& cfg);

    const char* name() const override { return "memory-state"; }
    DetectResult poll(double now_ms) override;
    std::vector<std::string> missingKeys() const override;

private:
    struct Layout {
        std::wstring moduleName;
        std::optional<std::uint64_t> moduleSize;     // for verification (0 = not "no check", it is unset)
        std::uint64_t staticRva = 0;                 // relative to the module base
        std::vector<std::uint64_t> chainSelf;        // optional (for the distance gate)
        std::vector<std::uint64_t> chainOpponent;
        std::uint64_t offState = 0;
        std::optional<std::uint64_t> offPosX;
        std::optional<std::uint64_t> offPosY;
        bool posIsDouble = true;                     // AS3 Number = IEEE754 double
        std::vector<std::int64_t> attackStates;
    };

    bool resolveLayout();                            // config -> Layout, false if anything is missing
    std::optional<double> readCoord(std::uintptr_t addr) const;
    std::optional<std::uintptr_t> objectFor(const std::vector<std::uint64_t>& chain) const;

    Process& proc_;
    const Config& cfg_;

    bool configured_ = false;
    std::vector<std::string> missing_;
    Layout layout_{};

    ModuleInfo module_{};
    bool moduleResolved_ = false;
    bool moduleWarned_ = false;

    // Edge detection. Reset if the object address changes (new match / GC relocation).
    std::uintptr_t lastObject_ = 0;
    bool haveLastState_ = false;
    std::int32_t lastState_ = 0;

    double coordLimit_ = 1.0e7;
    double maxDistance_ = -1.0;   // < 0 => no distance gate
    bool distanceGateWarned_ = false;
};
