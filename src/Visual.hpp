#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Visual layer (v8.26): a click-through top-most window that draws what the bot currently sees and decides.
// The game camera's live position / zoom is NOT read (its offset is unknown), so drawing is not on top of the game
// but at its own scale ("radar"): the world unit -> window pixel transform follows the two fighters.
// Coordinates: same as bot::Body (x right, y down +, foot level).
namespace vis {

enum CapKind : int { kMyHurt = 0, kOppHurt = 1, kOppHit = 2, kMyHit = 3 };

struct Cap {
    double ax = 0, ay = 0, bx = 0, by = 0, r = 0;  // capsule: segment + radius (bot::Capsule)
    int kind = kMyHurt;
    double tMs = 0;      // how many ms from now it becomes active (<= 0: now)
    bool reach = false;  // frame sim: this frame reaches my body (effective gap <= margin)
};

struct Seg {
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    bool soft = false;
};

struct Pt {
    double x = 0, y = 0;
    bool stunned = false;
};

struct Fighter {
    bool ok = false;
    double x = 0, y = 0, vx = 0, vy = 0;
    int facing = 1;
    bool grounded = false, hitstun = false, dodging = false, dodgeCd = false;
    double damage = -1.0;
    std::uint32_t attack = 0;
    std::string weapon;
    // v8.31 ESP
    double stunLeftMs = 0.0;   // remaining stun (ms), 0 = none
    double dodgeLeftMs = 0.0;  // remaining active dodge (ms; 0 if unknown)
    int state = 0;             // _-13d (0 normal, 3 KO, 4/5 respawn, 7/8 eliminated)
    bool cpu = false;
    // v8.32 ESP sources (same source as bot::Body: memory.off_air_jumps_a/b, off_recovery_used)
    int airJumpsUsed = -1;     // -1 = unknown
    int recoveryUsed = -1;     // -1 = unknown
};

struct ItemPt {
    double x = 0, y = 0;
    bool crate = false;
    std::string name;
};

struct KillRow {
    std::string name;
    double need = -1.0;  // damage needed to KO the opponent with this move (position-dependent, model)
};

struct Frame {
    bool live = false;   // bodies were read
    bool botOn = false;  // bot is playing (decision fields are filled)
    std::string idle;    // reason if not live
    double now = 0.0;

    bool worldOk = false;
    std::vector<Seg> segs;
    double camL = 0, camT = 0, camR = 0, camB = 0;  // CameraBounds (fixed stage box)
    double dL = 0, dR = 0, dT = 0, dB = 0;          // KO lines

    Fighter me, opp;
    std::vector<Cap> caps;
    std::vector<Pt> mePath, oppPath;  // predicted path in 16 ms steps

    // Threat (auto-dodge detector + frame sim)
    bool thPending = false, thGate = false, thVeto = false, thHeld = false, thAwait = false;
    std::uint32_t thPower = 0;
    bool simKnown = false;
    double tFirst = -1.0, tLast = -1.0, tEnd = -1.0;  // ms from now; -1 = none
    double gap = 1.0e9, raw = 1.0e9;

    // My own dodge
    bool sdOk = false, sdActive = false, sdCd = false, sdOwnAtk = false;
    double dodgeLeftMs = 0.0;               // remaining active dodge
    double dodgeLenGround = 0.0, dodgeLenAir = 0.0;

    // Decision
    std::string state, why, open, own;
    int attacks = 0, hits = 0;
    std::vector<KillRow> kills;

    // v8.31 ESP: the game's live camera view (world units; game+off_game_camera -> +off_camera_view Rectangle).
    bool gcamOk = false;
    double gcx = 0, gcy = 0, gcw = 0, gch = 0;
    std::vector<Fighter> foes;   // all opponents (2v2 / FFA)
    std::vector<ItemPt> items;   // weapons / crates on the ground
};

class View {
public:
    View() = default;
    ~View();
    View(const View&) = delete;
    View& operator=(const View&) = delete;

    bool start(int x, int y, int w, int h, int alpha, bool visible);
    void stop();
    void toggle();
    void setVisible(bool show);
    bool visible() const { return visible_.load(); }
    void publish(Frame&& f);
    // Single frame: draws the given state into a w x h buffer and writes a 24-bit BMP (without opening a window; self-test).
    static bool renderToBmp(const Frame& f, int w, int h, const std::wstring& path);

private:
    void threadMain(int x, int y, int w, int h, int alpha, bool visible);
    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    LRESULT handle(HWND h, UINT m, WPARAM w, LPARAM l);

    std::thread thread_;
    std::atomic<HWND> hwnd_{nullptr};
    std::atomic<bool> visible_{false};
    std::atomic<bool> ready_{false};
    std::mutex mu_;
    Frame frame_;
    double frameAtMs_ = -1.0e9;  // GetTickCount64 at publish time
    // Tracking camera (smoothed): center + horizontal span (world units).
    double camX_ = 0.0, camY_ = 0.0, camSpan_ = 0.0;
};

}  // namespace vis
