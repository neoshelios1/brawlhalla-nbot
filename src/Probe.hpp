#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Process.hpp"

// Calibration mode: to MEASURE the values that fill in the config.
// Writes nothing to the game and sends no keys; it only reads and prints.
namespace probe {

enum class ValueType { I32, U32, F32, F64, Ptr };

std::optional<ValueType> parseType(const std::string& s);
const char* typeName(ValueType t);
std::size_t typeSize(ValueType t, int pointerSize);

// Pure function: converts raw bytes to text according to the given type (testable).
std::string formatValue(ValueType t, const unsigned char* buf, int pointerSize);

// Key-sending test: exercises the input path independently of detection.
// Waits until the game is in the foreground, then presses the key count times.
int runKeyTest(const Process& proc, std::uint16_t vk, double holdMs, int count, double gapMs,
               bool useScancode);

// Creates the virtual pad and verifies that it is really visible through
// XInput (the API the game uses). Presses buttons and reads the XInput state.
int runPadCheck();

// Creates the virtual pad and keeps it alive for the given duration. If you restart
// the game meanwhile, Brawlhalla sees the pad at startup and assigns it to the player.
int runPadHold(double seconds, const std::string& pressButton, double everyMs);

// Lists loaded modules with base + size -> memory.module / memory.module_size
int runModules(const Process& proc);

// Decode the area around the address as i32/f32/f64/ptr: to find off_state / off_pos_x/y.
// Lines are written with offsets relative to the object base (go straight into the config).
int runDump(const Process& proc, std::uintptr_t address, std::size_t length);

// Watches an address, writes every CHANGE with a timestamp, and at the end gives a summary
// of the observed values -> memory.attack_states.
// F7 = print a MARK line to the log (e.g. "I just did a light attack"), F9 = finish.
int runWatch(const Process& proc, std::uintptr_t address, ValueType type, double hz,
             double durationSec);

// Entity object signature scan.
// NONE of the offsets are embedded in code: all come from the command line.
struct EntityLayout {
    std::uint64_t offStore = 0;   // position store (offset inside the object)
    std::uint64_t vecOff = 0;     // vector offset inside the store
    std::uint64_t offState = 0;   // state_id (int32)
    std::uint64_t offId = 0;      // entity_id (int32)
    std::uint64_t offTeam = 0;    // team_id  (int32)
};

int runEntityScan(const Process& proc, const EntityLayout& layout, std::size_t maxHits);

// Resolves the module + RVA + offset chain step by step and prints every hop:
// to verify the chain really works before it goes into the config.
int runChain(const Process& proc, const std::wstring& moduleName, std::uint64_t rva,
             const std::vector<std::uint64_t>& offsets);

} // namespace probe
