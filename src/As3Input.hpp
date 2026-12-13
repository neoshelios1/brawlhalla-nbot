#pragma once

#include <windows.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Process.hpp"

// Writes dodge into the game's own AS3 keyboard controller.
//
// The game code (BrawlhallaAir.swf, ABC #11, sha256 8771a971...) was analyzed:
//   Entity._-n3I                -> _-02v (player input), _-02v._-U55 == Entity
//   _-02v._-E4f                 -> _-x3N (keyboard controller), _-x3N._-n3I == _-02v
//   _-x3N._-l11 : uint  held command mask. KEY_DOWN -> _-u4t -> _-k2p():
//                       "_-l11 |= mask; _-T6f |= mask", KEY_UP -> "&= ~mask".
//                       NOT recomputed every frame.
//   _-x3N._-T6f : uint  pressed this frame; cleared when _-02v._-j2R (#6320) reads it.
//   _-02v._-j2R every frame: input = (_-E4f._-l11 | _-E4f._-T6f) & ~Commands._-B4k
//   _-x3N._-D2Y at frame end: _-TK = _-l11 (previous frame copy)
//   _-x3N.Dodge() = _-k2p(7); Commands._-T4C[7] = 0x100 (_-r5n.init #15504).
// So writing 0x100 to _-l11 is the same thing to the game as the physical dodge key.
//
// Offsets inside the object depend on the build. They are not guessed: during a match, while the user
// presses the dodge key, As3Calibrator measures them and writes them with their source to as3_calib.cfg.
// Before every write the back-pointers are verified; if they do not hold, nothing is written.

struct As3Offsets {
    bool set = false;                       // false = UNSET (not measured)
    std::uintptr_t entityInput = 0;         // Entity -> _-02v
    std::uintptr_t inputEntity = 0;         // _-02v._-U55 (back-pointer)
    std::uintptr_t inputCtrl = 0;           // _-02v._-E4f
    std::uintptr_t ctrlInput = 0;           // _-x3N._-n3I (back-pointer)
    std::vector<std::uintptr_t> ctrlDown;   // _-x3N._-l11 (and _-TK too if they cannot be told apart)
    std::optional<std::uintptr_t> ctrlPressed;  // _-x3N._-T6f, UNSET if not found
    std::uint32_t dodgeMask = 0;
};

// Game build identity: BrawlhallaAir.swf size + modification time.
std::string as3BuildTag(DWORD pid);

class As3Input {
public:
    As3Input() = default;
    ~As3Input();
    As3Input(const As3Input&) = delete;
    As3Input& operator=(const As3Input&) = delete;

    bool attach(DWORD pid, std::string& error);
    void detach();
    bool attached() const { return handle_ != nullptr; }

    void setOffsets(const As3Offsets& o) { off_ = o; }
    const As3Offsets& offsets() const { return off_; }
    void clearOffsets() { off_ = As3Offsets{}; }
    void setDodgeVk(std::uint32_t vk) { dodgeVk_ = vk; }

    // Calibration file: not loaded if the build tag does not match (stale measurement).
    static bool loadCalibration(const std::string& path, const std::string& buildTag,
                                As3Offsets& out, std::string& why);
    static bool saveCalibration(const std::string& path, const std::string& buildTag,
                                const As3Offsets& o, const std::string& provenance,
                                std::string& error);

    // Entity address of our own character (from the detector).
    void setLocalEntity(std::uintptr_t e) { local_ = e; }
    std::uintptr_t localEntity() const { return local_; }

    bool ready() const { return handle_ != nullptr && off_.set && local_ != 0; }

    // Resolves and verifies the chain; on failure the reason is in lastError().
    bool resolve(std::uintptr_t& ctrl);

    bool press();
    bool release();
    bool holding() const { return heldCtrl_ != 0; }
    const std::string& lastError() const { return lastError_; }

private:
    bool rd(std::uintptr_t a, void* dst, std::size_t n) const;
    bool wr(std::uintptr_t a, const void* src, std::size_t n) const;
    bool orBits(std::uintptr_t a, std::uint32_t mask) const;
    bool clearBits(std::uintptr_t a, std::uint32_t mask) const;

    HANDLE handle_ = nullptr;
    std::uintptr_t local_ = 0;
    std::uintptr_t heldCtrl_ = 0;
    std::string lastError_;
    As3Offsets off_{};
    std::uint32_t dodgeVk_ = 0;
};

// During a match, while the user presses the (physical) dodge key, finds the controller fields.
// Read-only.
//   1) Structural: objects pointed to from Entity's fields that point back to Entity (P);
//      objects pointed to from P's fields that point back to P (C) -> candidate chains.
//   2) Behavior: each C's 4-byte fields are read about every ~2 ms. The field that is filled
//      with 0x100 while the key is held and empty when released is the "held mask" (_-l11 / _-TK);
//      the field that fills together with the key and dies out within one frame is the "this frame" mask (_-T6f).
//      Since _-TK is the frame-end copy of _-l11, it never fills before it:
//      the first field to fill is _-l11.
class As3Calibrator {
public:
    As3Calibrator(const Process& proc, std::uint32_t mask, int vk) : proc_(proc), mask_(mask), vk_(vk) {}

    void reset();
    bool discover(std::uintptr_t local, std::string& error);
    void sample(double nowMs);

    bool active() const { return local_ != 0 && !finished_; }
    bool finished() const { return finished_; }
    bool ok() const { return ok_; }
    std::uintptr_t local() const { return local_; }
    std::size_t candidates() const { return ctrls_.size(); }
    int edges() const { return edges_; }
    int minEdges() const { return kMinEdges; }
    const As3Offsets& result() const { return result_; }
    const std::string& report() const { return report_; }
    // Statistics of the fields that respond to the key (for diagnosis).
    std::string dump() const;

private:
    static constexpr int kMinEdges = 4;
    static constexpr int kMaxEdges = 14;
    static constexpr std::size_t kCtrlBytes = 0x100;

    struct FieldStat {
        bool implausible = false;
        bool prevBit = false;
        int heldN = 0, heldSet = 0, freeN = 0, freeSet = 0;
        int armedEdges = 0, hits = 0, pulses = 0;
        bool armed = false;
        double riseAt = -1.0;
        bool pulseOpen = false;
        std::map<int, double> rise;  // edge no -> delay (ms)
    };
    struct Ctrl {
        std::uintptr_t addr = 0;
        std::uintptr_t eo = 0, ib = 0, ic = 0, cb = 0;
        bool dead = false;
        std::vector<unsigned char> buf;
        std::vector<FieldStat> f;
    };
    void evaluate(bool final);

    const Process& proc_;
    std::uint32_t mask_;
    int vk_;
    std::uintptr_t local_ = 0;
    std::vector<Ctrl> ctrls_;
    bool keyPrev_ = false;
    double lastEdgeMs_ = -1.0e9;
    double downAtMs_ = -1.0e9;
    int edges_ = 0;
    bool finished_ = false;
    bool ok_ = false;
    As3Offsets result_{};
    std::string report_;
};
