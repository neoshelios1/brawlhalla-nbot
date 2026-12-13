#pragma once

#include <cstdint>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "Process.hpp"

// Brawlhalla / Adobe AIR (Tamarin AVM2) Entity reader.
//
// PROVENANCE.
//
// AirLayout (RVAs): comes from the Adobe AIR.dll runtime, DOES NOT CHANGE WITH GAME PATCHES.
// Source: github.com/nvdlove/brawlhalla-dumper (third-party claim), verified on this
// machine (the ScriptObject vptr and smash secret can be read).
//
// EntityOffsets: specific to the game's gameplay ABC, CHANGES WITH EVERY PATCH. The game was
// updated on 2026-12-03 at 18:12: gameplay ABC SHA-256 8771a971... -> cf3f40cb..., Entity's
// 282 slots were re-obfuscated and reordered, and all of the old offsets became invalid
// (the tool found no entities at all).
//
// The values below were MEASURED LIVE on 2026-12-03 for build "cf3f40cb"
// (probe entfind, 1v1 match, moving the character):
//   positionStore  0x2E0 -> 0x3E0  [MEASURED] chain: Entity+0x3E0 -> store+0x20 -> Vector.<Number>(32)
//   storeVector    0x20            [UNCHANGED, measured: agreement 2/3]
//   gameBackref    0x518           [UNCHANGED, measured: single candidate, holds the local Entity at +0x620]
//   posXRegister   0x19C -> 0x138  [MEASURED] value 4; register[4] = x (stable on both Entities)
//   posYRegister   0x3C  -> 0x4C   [MEASURED] value 5; register[5] = y (1849.0 on the ground, same as old logs)
//                                  Note: register[6]/[7] give the same position, [18]/[19] are one frame behind.
//   entityId       0x258 -> 0x25C  [DERIVED v8.11, research/abc_remap.py: _-L5M -> _-91w, 264 votes]
//                                  The 0x1A4 that entfind found in v8.9 is actually the TEAM field (_-41B):
//                                  in 1v1, team 1/2 and id 1/2 look the same, so they got mixed up.
//                                  The old 0x258 reads 0 in this build (verification rejected every candidate).
//   expectedRegisters 32           [UNCHANGED, measured]
//   stateId        0x254 -> 0x258  [MEASURED] 44 labeled dodge presses (21 OK / 23 FAIL):
//                                  0 in 21 of the OKs; 3 and 4 in KO / on-hit FAILs, 6 when stunned
//                                  (one-to-one with the old _-13d meanings). The old 0x254 reads a constant
//                                  2 in 44/44 in this build (the bot would get stuck in "waiting for hit").
//                                  +0x2BC is a twin field carrying the same value 44/44 (backup candidate).
//
// v8.11 DERIVED values (research/abc_remap.py: the method bodies of the old/new gameplay ABC
// were matched and the hidden names translated old -> new, offsets from the avmplus slot layout
// model; the model reproduces the old build's known 11 offsets and this build's live-measured
// 9 offsets exactly):
//   teamId         0x198 -> 0x1A4  (_-41B -> _-x1z, 350 votes)
//   dodgeActive    0x58  -> 0x2CC  (_-N1J, from the getter+setter name)
//   dodgeType      0x268 -> 0x270  (_-c54 -> _-P5q; +0x270 showed 3/7/8/9 in the dodge measurement)
//   dodgeDirection 0x274 -> 0x27C  (_-U2w)
//   stunStart      0x1A0 -> 0x1B4  (_-46g -> _-p4d)
//   stunDuration   0x1A4 -> 0x1B8  (_-D3z -> _-P6n; live values are multiples of 16, start+dur = _-j41)
// read() does not require these: if they do not hold, only the related field becomes
// meaningless, finding the entity is not prevented.
//
// The values are still verified step by step on every read: if the vptr match, vector
// length, smash cookie and register indices do not hold, the candidate is rejected.
namespace entscan {

struct AirLayout {
    std::uint64_t rvaScriptObjectVptr = 0xD43BE0;   // avmplus::ScriptObject C++ vptr
    std::uint64_t rvaNumberVectorVptr = 0xD657B0;   // Vector.<Number> C++ vptr
    std::uint64_t rvaSmashSecret = 0x120B710;       // u32, cookie = secret ^ length
};

struct EntityOffsets {
    // measured for build cf3f40cb (2026-12-03)
    std::uint64_t positionStore = 0x3E0;
    std::uint64_t storeVector = 0x20;
    std::uint64_t posXRegister = 0x138;
    std::uint64_t posYRegister = 0x4C;
    // ONLINE STORE (from source, build 27096396 Entity.as 1170-1208). The Entity's register
    // store (_-z4H) can be one of two distinct CLASSES; the match type picks which one:
    //   offline / training / local   -> _-C0 : +0x20 Vector.<Number>(32), value = vec[reg]
    //   online (if the gate passes)  -> _-85P and derivatives:
    //        +0x20 Vector.<uint>(32)   = T5N, shuffled index table
    //        +0x28 Vector.<Number>(128) = f5Q, value file
    //        value = f5Q[(T5N[reg] + K) % 128]
    //   K: _-85P 0 · _-f2L mOffset1 · _-17 mOffset1+mOffset2 · _-D5b W2P._-V2q
    //      _-vT mOffset1+V2q · _-l3R mOffset1+mOffset2+V2q   (chosen by ELO)
    //   K is CONSTANT per store OBJECT (determined in the constructor: mOffset1/mOffset2/
    //   W2P._-V2q are all written in the constructor, they do not change per frame). So it is
    //   solved once and stored (see readRegisterFile + kCache_); re-solving it from the body
    //   every frame is WRONG: since the body copy is one frame behind, no exact match is found
    //   while moving and the register file is considered unsolved
    //   (measured 2026-12-05: speed always read 0 in online 1v1).
    std::uint64_t storeIndexVector = 0x20;  // online: T5N
    std::uint64_t storeValueVector = 0x28;  // online: f5Q
    // Body (_-J5f). x/y here are PLAIN Number fields, they do NOT go through the shuffled store:
    // in the source it is written every frame with `_-32U = entity._-z4H._-lD(entity._-61S)`.
    // Even when the store cannot be solved online, the position is read from here.
    std::uint64_t bodyRef = 0x4C8;
    std::uint64_t bodyX = 0x148;
    std::uint64_t bodyY = 0x140;
    // Appearance (appear) register indices: these are the values copied into the body.
    // Compared against the body copy to solve K.
    std::uint64_t appearXRegister = 0x28;
    std::uint64_t appearYRegister = 0x44;
    std::uint64_t entityId = 0x25C;  // derived v8.11, config: memory.off_entity_id
    std::uint64_t gameBackref = 0x518;
    // Sim clock (ms). In the game's own source, game time is computed as
    //   (_-63d._-36y(+0x16C) & ~15) + _-71w(+0x1FC)
    // here it is only used as a "did the frame change" stamp, so the raw +0x16C is enough.
    // The register file does NOT change within the same frame, so it is
    // solved once per frame and reused.
    std::uint64_t gameClockMs = 0x16C;
    std::uint64_t stateId = 0x258;  // measured (labeled presses), config: memory.off_state_id
    // Derived (v8.11, abc_remap). read() does not use these for verification, reads them as info fields.
    std::uint64_t teamId = 0x1A4;   // config: memory.off_team_id
    std::uint64_t dodgeActive = 0x2CC;
    std::uint64_t dodgeType = 0x270;
    std::uint64_t dodgeDirection = 0x27C;
    std::uint64_t stunStart = 0x1B4;
    std::uint64_t stunDuration = 0x1B8;
};

// Vector.<Number> internal layout (same build).
struct VectorOffsets {
    std::uint64_t length = 0x48;         // u32, must be 32
    std::uint64_t backing = 0x38;        // data buffer pointer
    std::uint64_t backingCookie = 0x00;  // u32, secret ^ length
    std::uint64_t backingValues = 0x08;  // the doubles start here
    std::uint32_t expectedRegisters = 32;
};

struct EntitySnapshot {
    std::uintptr_t object = 0;
    std::int32_t entityId = 0;
    std::int32_t teamId = 0;
    std::int32_t stateId = 0;
    std::int32_t dodgeActive = 0;
    std::int32_t dodgeType = 0;
    std::int32_t dodgeDirection = 0;
    std::int32_t stunStart = 0;
    std::int32_t stunDuration = 0;
    double x = 0.0;
    double y = 0.0;
    std::uint32_t registerCount = 0;
    std::uintptr_t game = 0;
    // Where x/y came from and which class the store was.
    bool onlineStore = false;      // true = _-85P family (shuffled)
    bool registersKnown = false;   // true = register file solved (K found)
    bool posFromBody = false;      // true = x/y from the body copy (store could not be solved)
    std::uint32_t storeShift = 0;  // solved K
    double bodyX = 0.0;
    double bodyY = 0.0;
};

// Scan funnel: at which verification step candidate Entities get eliminated. Used to tell,
// when the bot finds no entity at all, whether the cause is being outside a match or a wrong
// field/assumption.
struct ScanDiag {
    std::size_t vptrHits = 0;   // 8-aligned addresses carrying the ScriptObject vptr
    std::size_t idOk = 0;       // entity_id readable and != 0
    std::size_t storeOk = 0;    // positionStore -> ScriptObject
    std::size_t vecOk = 0;      // store+storeVector -> Vector.<Number>
    std::size_t lenOk = 0;      // vector length in a plausible range
    std::size_t cookieOk = 0;   // smash cookie (secret ^ length) correct
    std::size_t regOk = 0;      // posX/posY register indices within bounds
    std::size_t pass = 0;       // x/y finite: fully passing Entity
    std::size_t onlineVec = 0;  // store+0x28 -> Vector.<Number>(128): online store class
    std::size_t shiftOk = 0;    // online K solved
    std::size_t numVec = 0;     // number of Vector.<Number> objects on the heap (independent of Entity)
    std::uint32_t expectLen = 0;  // expected register count (reported separately in the histogram)
    std::map<std::uint32_t, std::size_t> lenHist;     // vector lengths coming from the Entity chain
    std::map<std::uint32_t, std::size_t> numVecHist;  // lengths of ALL Number vectors on the heap
    void add(const ScanDiag& o);
    std::string line() const;
};

// A solved register file of an Entity. Offline, solving is the identity transform
// (value[i] = vec[i]); online, the shuffling is undone. This way the code above
// does not have to tell the two modes apart.
struct RegisterFile {
    bool online = false;        // is the store of the _-85P family
    bool shiftKnown = false;    // is K solved (always true offline)
    std::uint32_t shift = 0;    // solved K
    std::uint32_t count = 0;    // logical register count (32)
    double value[128]{};        // solved values, index = the Entity's register number
    bool get(std::uint32_t reg, double& out) const {
        if (!shiftKnown || reg >= count) return false;
        out = value[reg];
        return true;
    }
};

class EntityReader {
public:
    EntityReader(const Process& proc, const ModuleInfo& air, AirLayout air_layout,
                 EntityOffsets offs, VectorOffsets vec);

    bool ready() const { return ready_; }
    const std::string& error() const { return error_; }

    // Tells whether the candidate address really is an Entity by verifying every
    // step of the chain. If a single step does not hold, false.
    bool read(std::uintptr_t object, EntitySnapshot& out, ScanDiag* diag = nullptr) const;

    std::uintptr_t scriptObjectVptr() const { return scriptVptr_; }
    std::uintptr_t numberVectorVptr() const { return numberVectorVptr_; }
    std::uint32_t expectedRegisters() const { return vec_.expectedRegisters; }

    // If the address is a Vector.<Number>, gives its length. The vptr + smash cookie are verified,
    // so it answers "is there a Number vector in this mode" INDEPENDENTLY of the Entity chain:
    // when the chain breaks, it separates whether the fault is in the Entity path or the vector.
    bool numberVectorLen(std::uintptr_t object, std::uint32_t& len) const;

    // Value array address + length of a verified Number vector. Independent of the Entity chain
    // (online the chain is broken but the register vectors still exist).
    bool vectorValues(std::uintptr_t object, std::uintptr_t& valuesAddr, std::uint32_t& len) const;

    // Address of the first value of the Entity's 32-slot Number register file.
    // Only meaningful for the offline store (_-C0); there is no plain indexing online.
    bool resolveRegisters(std::uintptr_t object, std::uintptr_t& valuesAddr,
                          std::uint32_t& count) const;

    // Solves the register file for both store classes. Online, the shuffle
    // table is read and K is found by matching against the body's plain x/y copy.
    bool readRegisterFile(std::uintptr_t object, RegisterFile& rf, ScanDiag* diag = nullptr) const;

    // The body's plain x/y copy (Entity -> _-J5f). Independent of the store, also readable online.
    bool readBodyPos(std::uintptr_t object, double& x, double& y) const;

private:
    const Process& proc_;
    ModuleInfo air_{};
    AirLayout layout_{};
    EntityOffsets offs_{};
    VectorOffsets vec_{};
    std::uintptr_t scriptVptr_ = 0;
    std::uintptr_t numberVectorVptr_ = 0;
    std::uint32_t smashSecret_ = 0;
    bool ready_ = false;
    std::string error_;
    // Per-object solved (index offset, K) + consecutive failed verification
    // counter. At on-hit time the position is a placeholder like (-10000, 0), so K
    // can match multiple candidates (measured, 2026-12-05); in that frame, if the previous K
    // is still among the candidates, it is used. A K solved once is KEPT and
    // in later frames is only verified LOOSELY against the body; if it fails
    // kMaxKFails times in a row it is dropped and re-solved.
    // read() is const and is called from two threads, hence the lock.
    struct KSolved {
        std::uint32_t off = 0;        // offset of the u32 data in the T5N buffer
        std::uint32_t k = 0;          // solved shift
        std::uint32_t fails = 0;      // consecutive failed loose verifications
        std::uint32_t idxCount = 0;   // mismatches if the address was reused
        std::uint32_t valLen = 0;
    };
    static constexpr std::uint32_t kMaxKFails = 8;
    // Loose verification margin: the position does not change by more than this in one frame
    // (stage width ~6000, the fastest per-frame impulse is far below that).
    // ASSUMPTION, not measured: it exists only to rule out a WRONG K (one of 128 random doubles),
    // chosen loose enough not to eliminate the correct K.
    static constexpr double kBodyTolerance = 2500.0;
    // Uncached solve; readRegisterFile calls this once per frame.
    bool readRegisterFileRaw(std::uintptr_t object, RegisterFile& rf, ScanDiag* diag) const;

    // Register file solved per frame. Key: Entity; value: (sim ms, file).
    // Only READ by calls that do not request diag (hot path); the scan calls
    // with diag so it does not corrupt the counters. WRITTEN on every successful solve.
    mutable std::mutex rfMu_;
    // When the online store cannot be solved (no K), speed/impulse are not read and the bot silently
    // goes blind. Report this as a warning every 5 s.
    mutable std::chrono::steady_clock::time_point lastUnsolvedWarn_{};
    mutable std::map<std::uintptr_t, std::pair<std::uint32_t, RegisterFile>> rfCache_;
    mutable std::map<std::uintptr_t, std::chrono::steady_clock::time_point> rfCacheAt_;
    mutable std::mutex kMu_;
    mutable std::map<std::uintptr_t, KSolved> kCache_;
    // v8.40 bodyless K: online opponent whose body reads (0,0) (measured 2026-12-06: in 3 matches the opponent
    // position was 100% (0,0), K=0). Candidate K: physics x/y and appearance x/y registers are close to each other,
    // finite, plausible, and neither is (0,0). ASSUMPTION (not measured): appearance ~ physics position.
    // Stored if the same single candidate comes up kGovdesizOy times in a row.
    struct KVote { std::uint32_t off = 0, k = 0, n = 0; };
    mutable std::map<std::uintptr_t, KVote> kVote_;
    mutable std::chrono::steady_clock::time_point lastBodylessLog_{};
    static constexpr std::uint32_t kGovdesizOy = 12;
    static constexpr double kAppearTol = 400.0;   // ASSUMPTION: physics-appearance difference margin
    static constexpr double kPosAbsMax = 9000.0;    // v8.40b: the on-hit placeholder 10000 stays outside
    // v8.40b: verification of the stored K against the body 2500 -> 400 (at 2500 a wrong K with x=0 stayed 'plausible' on every map).
    // The body is one frame behind; the fastest measured horizontal speed is ~2400/s = ~40 units/frame. If it fails 8 times in a row it is re-solved.
    static constexpr double kBodyTight = 400.0;
};

// For probes: your own character (game+off_local_entity) and the opponents in the same match.
bool findMatchEntities(const Process& proc, const std::wstring& airModule, std::uintptr_t& local,
                       std::vector<std::uintptr_t>& opps, std::string& why);

// Offset discovery (after a game update). Finds the Entity slot offsets by LIVE MEASUREMENT,
// independent of names and of the build: the anchor points come from the AIR runtime
// (ScriptObject vptr, Vector.<Number> vptr, smash secret, vector internal offsets)
// and do not change with game patches. The chain is built backwards:
//   N-long Vector.<Number> -> the store object holding it -> the Entity holding the store.
// Waits sampleSec between two samples (MOVE your character during this)
// so the changing fields (position registers, state) can be told apart.
// Must be called IN A MATCH: outside a match there is no Entity object.
int runFindOffsets(const Process& proc, const std::wstring& airModule, double sampleSec);

// Online position scanner (independent of the Entity chain, value-based). The user first walks
// right then stops; the double that changes with movement and stabilizes on stopping = X position. Called in a match.
int runPosScan(const Process& proc, const std::wstring& airModule, double moveSec,
               double stillSec, double lo, double hi);

// Scan that needs no sync/stopping: just move around while watching.
int runPosWatch(const Process& proc, const std::wstring& airModule, double watchSec,
                double lo, double hi);

// LIVE-verifies the online position read path: Entity+entOff -> buffer -> buffer+posOff.
int runPosOnline(const Process& proc, const std::wstring& airModule, double watchSec,
                 std::size_t entOff, std::size_t posOff);

// Watches verified Number vectors (register files) live; the moving index = position.
int runVecWatch(const Process& proc, const std::wstring& airModule, double watchSec,
                std::uint32_t wantLen);

// Input-correlated online position acquisition: with its own SendInput movement (right/left) narrows
// the moving double candidates down to your own X position, then probes live. The game must be in the foreground.
int runPosCorr(const Process& proc, const std::wstring& airModule, double lo, double hi,
               int vkLeft, int vkRight, int vkUp, double moveMs, int liveSec);

// Verifies the online read path rule: object(vptr)+objOff -> buffer, buffer+xOff/yOff = X/Y.
int runPosPath(const Process& proc, const std::wstring& airModule, std::size_t objOff,
               std::size_t xOff, std::size_t yOff, int vkLeft, int vkRight, double lo, double hi,
               int liveSec);

// Extracts the structure of the found X address: region/offset, whether the cells drift (fixed address or not),
// fields changing around it while walking/jumping (Y, speed, opponent), and the anchor pointing to the buffer.
int runPosMap(const Process& proc, const std::wstring& airModule, std::uintptr_t addr,
              int vkLeft, int vkRight, int vkUp, double moveMs, int liveSec);

// Iterative narrowing hunt: eliminates candidate doubles multiplicatively with STILL(unchanged) / RIGHT(increasing) /
// STILL(unchanged) / LEFT(decreasing) passes; what remains is the exact X position. Meant to be run in an
// opponent-free SINGLE-PLAYER PRIVATE ROOM (real online/rollback, no deaths).
int runPosHunt(const Process& proc, const std::wstring& airModule, double lo, double hi,
               int vkLeft, int vkRight, int vkUp, double moveMs, int passes);

// Ground-truth bridge: since the Entity chain works in a LOCAL match, our own x/y/id/team/state
// values are known EXACTLY. That exact value is searched for verbatim on the heap and tracked
// across rounds -> only the rollback record addresses that really hold my X remain.
// Then, with the same ground truth, the y/id/team/state/opponent offsets inside the record are matched
// and the pointer array pointing at the record + a static/AS3 anchor are searched for. Since the resulting
// layout is also valid online, it yields a stable read path. Must be called in a LOCAL match.
int runPosBridge(const Process& proc, const std::wstring& airModule, int rounds, double moveMs,
                 int vkLeft, int vkRight, double eps);

// Finds the dodge fields via event correlation: as the user presses dodge, the Entity
// body is sampled at high rate, then clean pulses clamped to 0 are analyzed.
// The ACTIVE (~288/352 ms) + COOLDOWN (~1248/1552 ms) + clock value triple
// that starts at the same moment is the dodge signature. Must be called IN A MATCH.
int runDodgeFind(const Process& proc, const std::wstring& airModule, double seconds, double hz);

// Measures the power (attack) chain: Entity -> container -> power object -> instance id.
// As the user attacks, searches for an offset in the persistent containers' body that toggles
// 0 <-> pointer, then finds a uint in the power object that stays constant during the attack.
// Must be called IN A MATCH.
int runPowerFind(const Process& proc, const std::wstring& airModule, double seconds, double hz);

// Scans the heap and fills in verified Entities (the detector uses this too).
bool collectEntities(const Process& proc, const EntityReader& reader,
                     std::vector<EntitySnapshot>& out, std::size_t maxHits,
                     ScanDiag* diag = nullptr);

// Scans the heap and finds verified Entity objects.
int runScan(const Process& proc, const std::wstring& airModule, std::size_t maxHits);

// Watches the Entity object's ENTIRE body at high rate and logs every changing 4-byte
// field with a timestamp. To find the field coinciding with the moment of an attack.
int runDiff(const Process& proc, const std::wstring& airModule, double seconds, double hz,
            std::size_t bodyBytes, std::int32_t wantEntityId,
            const std::vector<std::size_t>& logOffsets);

// Virtual gamepad sweep: presses each button in turn and logs what changes in the
// Entity body. Finds by itself which button is dodge.
// First plugs in the virtual pad, then waits waitSec (during this you
// restart the game so the pad is seen at startup), then RECONNECTS to the process and sweeps
// the buttons. Since it is all in a single process, the pad never drops.
int runPadSweep(const std::wstring& exeName, const std::wstring& airModule,
                std::int32_t wantEntityId, double holdMs, double gapMs, double waitSec);

// Dodge test: waits until the game is in the foreground, then presses the key and records what changes
// in the Entity body within 800 ms after each press.
// Since the press and the recording are in the same process, timing is exactly in sync.
// Does the injected key reach the game? Watches a field of your own character (default
// +0x2B8 attack flag), presses the key via SendInput, measures the change.
// Watches your own character's input object (+0x388) and the objects it points to;
// reports which field changes together with which physical key.
int runInputWatch(const Process& proc, const std::wstring& airModule, double seconds,
                  std::size_t inputOff);

// Measures the AS3 keyboard controller (_-x3N._-l11/_-T6f) from the user's dodge presses.
// If writePath is non-empty, writes the calibration; if testCount > 0, then tries
// dodge by writing to memory and counts whether the pointer changes.
int runAs3Map(const Process& proc, const std::wstring& airModule, double seconds, int vk,
              std::uint32_t mask, const std::string& writePath, int testCount,
              std::size_t markerOff, double holdMs);

// Writes the dodge bit with the saved AS3 calibration, watches subsequent changes.
int runAs3Poke(const Process& proc, const std::wstring& airModule, const std::string& calibPath,
               int count, double holdMs, double watchMs, bool writePressed);

// Measures at which stage the keyboard dodge disappears (read-only):
// l11 (AS3 keyboard mask) -> v3J (input accumulator) -> dodge pointer.
// First physical presses (reference), then SendInput presses.
int runKbTrace(const Process& proc, const std::wstring& airModule, const std::string& calibPath,
               int vk, std::uint32_t mask, double passiveSec, int count, double holdMs,
               double gapMs, bool useScancode, std::size_t v3jOff, std::size_t markerOff);

// Watches dodge acceptance (_-a1k change) and the lock fields (read-only, may press via SendInput):
// first physical presses, then SendInput presses with decreasing intervals. Field changes go to tracePath.
int runDodgeWatch(const Process& proc, const std::wstring& airModule, int vk, double passiveSec,
                  int physCount, bool inject, const std::string& tracePath);

// Measures the interval between the start of the opponent's attack (_-t2E._-W4y) and the moment we are hit (_-m1D).
int runAttackWatch(const Process& proc, const std::wstring& airModule, double seconds,
                   const std::string& tracePath);

int runInjTest(const Process& proc, const std::wstring& airModule, std::uint16_t vk,
               double holdMs, int count, double gapMs, std::size_t watchOff, bool useScancode);

int runDodgeTest(const Process& proc, const std::wstring& airModule, std::int32_t wantEntityId,
                 std::uint16_t vk, double holdMs, int rounds, double gapMs);

// Watches the 32-slot register file: which slot changed and when.
int runRegs(const Process& proc, const std::wstring& airModule, double seconds, double hz,
            std::int32_t wantEntityId);

// Watches the found Entities for a given duration; writes state_id changes.
// F7 = MARK line. For measuring memory.attack_states.
int runWatch(const Process& proc, const std::wstring& airModule, double seconds, double hz);

} // namespace entscan
