#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "Visual.hpp"

// In-game ESP (v8.31, rewritten in v8.32): a click-through layer that sits exactly on top of the game window's client area.
// v8.32: instead of GDI + color key, a Direct2D -> DirectComposition swap chain (GPU, anti-aliased,
// semi-transparent; draws only when new data arrives). World -> screen transform comes from the game's live camera
// rectangle (vis::Frame::gc*):
//   sx = (x - gcx) * scale + offset, scale = min(W / gcw, H / gch) (both axes are the same in a 16:9 window).
// Source: 2026-12-06 Small Brawlhaven training, game+0x660 -> +0x40 Rectangle (105, 1058.5, 2511.1, 1412.5);
// both characters' screen positions match this transform to within 0..4 pixels (1456-wide screenshot).
namespace vis {

struct EspOptions {
    bool paths = true;       // predicted paths
    bool segments = false;   // collision surfaces
    bool blast = true;       // KO lines (become prominent only when a fighter approaches)
    bool hitboxes = true;    // hit capsules
    bool hurtboxes = false;  // body capsules (the rectangular frame already shows the body)
    bool items = true;       // weapons / crates on the ground
    bool assist = true;      // the bot's decision (bottom-left panel)
    bool resources = true;   // under the feet: damage + air jump / recovery / dodge dots
    bool target = true;      // arrow above the bot's target
    // World size of the rectangular frame: hurtboxTypes.csv DEFAULT 145x160 (see bot.veto_hurt_*); upward from foot level.
    double boxHalfW = 72.5;
    double boxH = 160.0;
};

class Esp {
public:
    Esp();
    ~Esp();
    Esp(const Esp&) = delete;
    Esp& operator=(const Esp&) = delete;

    bool start(DWORD gamePid, const EspOptions& opt, bool visible);
    void stop();
    void toggle();
    void setVisible(bool show);
    // v8.54: drawing options change live (GUI).
    void setOptions(const EspOptions& o);
    EspOptions options();
    bool visible() const { return visible_.load(); }
    void publish(const Frame& f);
    void setPid(DWORD pid) { pid_.store(pid); }
    // Self-test: draws the frame to a W x H PNG (if a background PNG is given, on top of it, with its size).
    static bool renderTest(const Frame& f, const EspOptions& opt, const std::wstring& bgPath, int W, int H,
                           const std::wstring& outPath, std::string& err);

    struct Gfx;  // Direct2D / DirectComposition resources (Esp.cpp)

private:
    void threadMain(bool visible);
    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    LRESULT handle(HWND h, UINT m, WPARAM w, LPARAM l);
    bool placeOverGame(HWND h);  // move onto the game window's client area; false if the game is not visible

    std::atomic<DWORD> pid_{0};
    DWORD gamePid_ = 0;  // game_ belongs to this pid
    EspOptions opt_;
    std::thread thread_;
    std::atomic<HWND> hwnd_{nullptr};
    std::atomic<bool> visible_{false};
    std::atomic<bool> ready_{false};
    std::atomic<bool> quit_{false};
    std::mutex mu_;
    Frame frame_;
    double frameAtMs_ = -1.0e9;
    std::uint64_t seq_ = 0;  // publish counter (under mu_)
    HWND game_ = nullptr;
    RECT placed_{0, 0, 0, 0};
    bool gameShown_ = false;
    std::unique_ptr<Gfx> gfx_;
};

}  // namespace vis
