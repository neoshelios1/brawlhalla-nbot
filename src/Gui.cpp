// v8.54 external control window: Direct2D + DirectWrite, immediate-mode drawing.
// Replaces the old F7 panel (Overlay) and the visual layer (monitoring). Settings are written to
// nbot.user.cfg through SettingsStore; the main loop applies Bot / ESP changes live.
#include "Gui.hpp"

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "BotInput.hpp"
#include "DirectionGuard.hpp"
#include "Settings.hpp"

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT WM_APP_GUI_SHOW = WM_APP + 41;
constexpr UINT WM_APP_GUI_QUIT = WM_APP + 42;
constexpr wchar_t kGuiClass[] = L"NbotGui";

// --- theme (DIP) ---
constexpr float kW = 1120.f, kH = 720.f;
constexpr float kSide = 240.f;   // sidebar
constexpr float kTop = 44.f;     // drag area / window buttons
constexpr float kFoot = 38.f;    // footer
constexpr float kRowH = 64.f;

D2D1_COLOR_F rgb(std::uint32_t c, float a = 1.f) {
    return D2D1::ColorF(((c >> 16) & 0xFF) / 255.f, ((c >> 8) & 0xFF) / 255.f, (c & 0xFF) / 255.f, a);
}
namespace th {
const std::uint32_t bg = 0x0C0E13, side = 0x101219, card = 0x151820, cardHi = 0x1A1E28, border = 0x222735,
                    input = 0x0E1016, text = 0xEAECF2, text2 = 0x9DA4B5, text3 = 0x666D80, accent = 0x7C83FF,
                    accent2 = 0xA46BFF, ok = 0x3DD68C, warn = 0xF5A524, bad = 0xF5455C, track = 0x2A2F3D;
}
D2D1_COLOR_F lerpC(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}
D2D1_RECT_F R(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
bool inR(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

std::uint64_t hid(const char* s, std::uint64_t salt = 0) {
    std::uint64_t h = 1469598103934665603ull ^ (salt * 0x9E3779B97F4A7C15ull);
    for (; *s; ++s) h = (h ^ static_cast<unsigned char>(*s)) * 1099511628211ull;
    return h | 1;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring vkName(int vk) {
    if (vk <= 0) return L"Off";
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num " + std::to_wstring(vk - VK_NUMPAD0);
    switch (vk) {
        case VK_LBUTTON: return L"Left click";
        case VK_RBUTTON: return L"Right click";
        case VK_MBUTTON: return L"Middle click";
        case VK_XBUTTON1: return L"Mouse 4";
        case VK_XBUTTON2: return L"Mouse 5";
        case VK_SPACE: return L"Space";
        case VK_RETURN: return L"Enter";
        case VK_TAB: return L"Tab";
        case VK_ESCAPE: return L"Esc";
        case VK_BACK: return L"Backspace";
        case VK_SHIFT: return L"Shift";
        case VK_LSHIFT: return L"Left Shift";
        case VK_RSHIFT: return L"Right Shift";
        case VK_CONTROL: return L"Ctrl";
        case VK_LCONTROL: return L"Left Ctrl";
        case VK_RCONTROL: return L"Right Ctrl";
        case VK_MENU: return L"Alt";
        case VK_LMENU: return L"Left Alt";
        case VK_RMENU: return L"Right Alt";
        case VK_LEFT: return L"Left arrow";
        case VK_RIGHT: return L"Right arrow";
        case VK_UP: return L"Up arrow";
        case VK_DOWN: return L"Down arrow";
        case VK_INSERT: return L"Insert";
        case VK_DELETE: return L"Delete";
        case VK_HOME: return L"Home";
        case VK_END: return L"End";
        case VK_PRIOR: return L"Page Up";
        case VK_NEXT: return L"Page Down";
        case VK_CAPITAL: return L"Caps Lock";
        default: break;
    }
    wchar_t b[64] = {};
    const UINT sc = ::MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    if (sc != 0 && ::GetKeyNameTextW(static_cast<LONG>(sc << 16), b, 64) > 0) return b;
    std::swprintf(b, 64, L"0x%02X", vk);
    return b;
}

// --- page definitions ---
enum class Ctl { Toggle, Slider, Key };
enum Special {
    SP_NONE = 0,
    SP_AUTODODGE,  // GuiShared::autoDodge
    SP_DIST,       // auto-dodge distance (live)
    SP_HOLD,       // dodge hold time (live)
    SP_ESPVIS,     // ESP show / hide (live)
    SP_TOPMOST,    // window always on top
    SP_STARTVIS,   // show on startup
    SP_BOTKEY,     // bot game key (bot.key_*; the effective value may also come from bhKeybinds.sol)
    SP_ASSIST,     // v8.55 auto attack on / off (live)
};

struct RowDef {
    const char* key = nullptr;
    Ctl ctl = Ctl::Toggle;
    const wchar_t* label = L"";
    const wchar_t* desc = L"";
    double mn = 0, mx = 1, step = 1;
    const wchar_t* unit = L"";
    const char* dep = nullptr;  // row is disabled if this bool is off
    bool pct = false;           // show the 0..1 value as a percentage
    int special = SP_NONE;
    int fallbackVk = 0;   // Key: shown when there is no value
    bool allowMouse = false;
    bool allowZero = false;  // Key: right click = off (0)
    int act = -1;            // SP_BOTKEY: bot::Act
};
RowDef T(const char* k, const wchar_t* l, const wchar_t* d, const char* dep = nullptr) {
    RowDef r;
    r.key = k, r.ctl = Ctl::Toggle, r.label = l, r.desc = d, r.dep = dep;
    return r;
}
RowDef S(const char* k, const wchar_t* l, const wchar_t* d, double mn, double mx, double step, const wchar_t* unit,
         const char* dep = nullptr) {
    RowDef r;
    r.key = k, r.ctl = Ctl::Slider, r.label = l, r.desc = d, r.mn = mn, r.mx = mx, r.step = step, r.unit = unit;
    r.dep = dep;
    return r;
}
RowDef P(const char* k, const wchar_t* l, const wchar_t* d, double mx, const char* dep = nullptr) {
    RowDef r = S(k, l, d, 0.0, mx, 0.01, L"%", dep);
    r.pct = true;
    return r;
}
RowDef K(const char* k, const wchar_t* l, const wchar_t* d, int fallbackVk, bool mouse, bool zero = false) {
    RowDef r;
    r.key = k, r.ctl = Ctl::Key, r.label = l, r.desc = d, r.fallbackVk = fallbackVk, r.allowMouse = mouse;
    r.allowZero = zero;
    return r;
}
RowDef SP(RowDef r, int sp) {
    r.special = sp;
    return r;
}
RowDef BK(int act, const char* k, const wchar_t* l) {
    RowDef r = K(k, l, L"", 0, false);
    r.special = SP_BOTKEY;
    r.act = act;
    return r;
}

struct CardDef {
    const wchar_t* title;
    const wchar_t* sub;
    std::vector<RowDef> rows;
};
enum class PageKind { Home, Cards, All };
struct PageDef {
    const wchar_t* icon;
    const wchar_t* name;
    const wchar_t* title;
    const wchar_t* sub;
    PageKind kind;
    std::vector<CardDef> cards;
    const wchar_t* section = nullptr;  // sidebar heading placed before this page
};

const std::vector<PageDef>& pages() {
    static const std::vector<PageDef> p = [] {
        std::vector<PageDef> v;
        v.push_back({L"\xE80F", L"Overview", L"Overview", L"Manage the bot, auto-dodge and ESP from here.", PageKind::Home,
                     {}});
        v.push_back(
            {L"\xE945", L"Attack", L"Attack", L"Hit selection, KO, combos and learning.", PageKind::Cards,
             {{L"Auto attack (no bot)", L"You play; it presses attack when the direction you hold would land a hit.",
               {SP(T(nullptr, L"Auto attack", L"Hotkey F5. Never touches direction keys, only light / heavy attacks."),
                   SP_ASSIST),
                T("bot.assist_free", L"Attack without waiting for an opening",
                  L"If off, it only presses when the opponent is open (stunned, whiffed, dodge ended)."),
                S("bot.assist_max_hit_ms", L"Latest hit time", L"0 = unlimited. Skips the attack if it would land later than this.", 0, 1200, 10,
                  L"ms"),
                S("bot.assist_gap_ms", L"Gap between hits", L"0 = no wait. Minimum time between automatic hits.", 0, 800, 10,
                  L"ms"),
                T("bot.assist_sigs", L"Signatures (heavy)", L"Also uses heavy attacks."),
                T("bot.assist_model", L"Hit probability model",
                  L"Model learned from recorded matches; skips low-probability hits."),
                S("bot.assist_min_p", L"Min hit probability",
                  L"Higher = fewer but more accurate hits. 0.50 ≈ 62%, 0.60 ≈ 70% (bench test).", 0.0, 0.95, 0.05, L""),
                T("bot.assist_live_model", L"Live match model",
                  L"Model learned from hit / whiff outcomes in real matches; includes the opponent's reactions."),
                S("bot.assist_live_min_p", L"Min live hit probability",
                  L"Higher = fewer but more accurate hits. 0.40 ≈ 53%, 0.45 ≈ 55% (offline verification).", 0.0, 0.9, 0.05, L""),
                T("bot.assist_dodge_gate", L"Don't attack into a ready dodge",
                  L"While the opponent's dodge is ready, probability drops by their dodge rate; waits out the dodge, then hits."),
                T("bot.assist_turn", L"Auto turn-around attack",
                  L"If the opponent is behind you, turns the side attack toward them; your movement keys are ignored during the turn."),
                S("bot.assist_turn_hold_ms", L"Key lock on turn",
                  L"After the attack starts in game, your movement keys stay ignored for this long.", 0.0, 300.0, 10.0, L"ms"),
                S("bot.assist_turn_cap_ms", L"Turn lock cap",
                  L"Your keys are given back after this time no matter what.", 100.0, 800.0, 25.0, L"ms"),
                T("bot.assist_heavy_ko_only", L"Heavy only for KO",
                  L"Right click only when the opponent is at KO threshold; otherwise light attacks."),
                T("bot.assist_air_down", L"Aerial down attacks",
                  L"When no direction is held, down-light on an opponent below (ground pound on KO); it presses down itself."),
                T("bot.assist_specials", L"Recovery / ground pound", L"Also uses up-heavy and down-heavy in the air.")}},
              {L"Playstyle", L"How aggressively it plays.",
               {T("bot.rage", L"Rage mode", L"Constant pressure: approach, hit, chase. Off = balanced play."),
                S("bot.rage_range", L"Rage attack range", L"Attacks once this close to the opponent.", 40, 300, 5, L"px",
                  "bot.rage"),
                S("bot.rage_attack_gap_ms", L"Rage attack interval", L"Time between two attacks in rage mode.", 100, 800, 10,
                  L"ms", "bot.rage"),
                S("bot.attack_gap_ms", L"Attack interval", L"Wait between two attacks in normal mode.", 50, 600, 10,
                  L"ms"),
                S("bot.spacing", L"Spacing", L"Distance kept from the opponent when there is no attack opening.", 100, 500, 5,
                  L"px"),
                T("bot.bait_attack", L"Bait attack", L"Fast hits that force the opponent to react."),
                T("bot.dodge_bait", L"Dodge bait", L"Makes the opponent waste their dodge, then punishes the opening.")}},
              {L"KO and punish", L"Lethal hits and catching openings.",
               {T("bot.kill_open", L"KO on open opponent", L"Picks the lethal move while the opponent is defenseless."),
                T("bot.kill_in_bait", L"KO during bait", L"Uses a KO opportunity that appears during a bait.", "bot.kill_open"),
                T("bot.finisher_moves", L"Finisher moves", L"Prioritizes moves that kill at high damage."),
                T("bot.sig_kill_only", L"Signatures only for KO", L"Heavy (signature) attacks only to kill."),
                T("bot.kill_confirm", L"KO confirmation", L"Checks by simulation whether the hit will kill."),
                T("bot.kill_fish", L"KO fishing", L"Waits out the opponent's dodge and times the lethal hit."),
                T("bot.groundpound_punish", L"Ground pound punish", L"Punishes the opponent's ground pound."),
                T("bot.sig_punish", L"Punish with signature", L"Punishes a caught opening with a signature attack.")}},
              {L"Combos and learning", L"Follow-up hits and adapting to the opponent.",
               {T("bot.combo_buffer", L"Combo buffer", L"Queues the follow-up before the previous move ends."),
                T("bot.follow", L"Combo follow-up", L"Continues with a follow-up hit after a landed hit."),
                T("bot.combo_starter", L"Combo starter", L"Prefers moves that open combos."),
                T("bot.combo_learn", L"Combo learning", L"Combos that land are saved to a file and preferred later."),
                T("bot.combo_guide", L"Combo guide", L"Uses the known true combo table."),
                P("bot.combo_explore", L"Exploration rate", L"Probability of trying a new combo.", 1.0, "bot.combo_learn"),
                T("bot.move_book", L"Move book", L"Tracks how well each move lands and picks the best."),
                T("bot.move_book_learn", L"Update book", L"The book keeps learning during the match.",
                  "bot.move_book"),
                T("bot.read_opponent", L"Read opponent", L"Learns the opponent's dodge / attack habits."),
                P("bot.read_dodge_rate", L"Dodge read threshold", L"Starts reading once the opponent dodges at this rate.", 1.0,
                  "bot.read_opponent")}},
              {L"Weapons and items", L"",
               {T("bot.pickup_priority", L"Weapon pickup priority", L"Goes for a weapon first when unarmed."),
                T("bot.weapon_deny", L"Weapon denial", L"Grabs the weapon the opponent is about to pick up."),
                T("bot.gadget_throw", L"Gadget throw", L"Throws items such as bombs / mines."),
                T("bot.horn_use", L"Use horn", L"Uses the horn item on a nearby opponent."),
                T("bot.chase_dodge", L"Chase dodge", L"Catches up to a stunned opponent with a directional dodge.")}}}});
        v.back().section = L"BOT";
        v.push_back(
            {L"\xE805", L"Movement", L"Movement", L"Dash, dash jump, fast fall, edge play.", PageKind::Cards,
             {{L"Dash and dash jump", L"Fast repositioning.",
               {T("bot.dash", L"Dash", L"Dashes instead of walking over long distances."),
                T("bot.travel_dash", L"Travel dash", L"Uses dash chains while heading to a target.", "bot.dash"),
                S("bot.travel_dash_min", L"Min distance for dash", L"Walks to targets closer than this.", 100, 900, 10, L"px",
                  "bot.travel_dash"),
                T("bot.travel_dash_jump", L"Dash jump", L"Jumps right after the dash (horizontal speed kept).",
                  "bot.travel_dash"),
                S("bot.travel_dash_jump_delay_ms", L"Dash → jump delay", L"How many ms after the dash starts it jumps.",
                  16, 250, 4, L"ms", "bot.travel_dash_jump"),
                S("bot.travel_dash_jump_min_rem", L"Min distance for dash jump", L"Doesn't jump if the remaining distance is less.",
                  100, 1200, 10, L"px", "bot.travel_dash_jump"),
                T("bot.dash_jump_fast_fall", L"Fast fall (DJFF)", L"Presses down after a dash jump without waiting for the apex."),
                S("bot.dash_jump_fast_fall_delay_ms", L"Fast fall delay", L"How many ms after the jump down is pressed.", 0,
                  300, 4, L"ms", "bot.dash_jump_fast_fall"),
                S("bot.dash_jump_fast_fall_max_ms", L"Fast fall max", L"Down is held for at most this long.", 200,
                  3000, 50, L"ms", "bot.dash_jump_fast_fall")}},
              {L"Landing and air", L"",
               {T("bot.land_fast", L"Fast landing", L"Fast falls in the air when the target is below."),
                T("bot.land_fast_any_state", L"Fast landing in any state", L"In all states except escape / recovery.",
                  "bot.land_fast"),
                S("bot.land_fast_min_height", L"Fast landing min height", L"Doesn't press when closer to the ground than this.", 0, 400, 5,
                  L"px", "bot.land_fast"),
                T("bot.platform_drop", L"Drop from platform", L"Drops through the platform if the opponent is below."),
                T("bot.platform_climb", L"Climb to platform", L"Jumps up to the platform if the opponent is above."),
                T("bot.wall_jump", L"Wall jump", L"Jumps up the wall when stuck to it."),
                T("bot.chain_jump", L"Chain jump", L"Escapes a long attack chain by jumping.")}},
              {L"Idle and stuck", L"Human-like movement while waiting.",
               {T("bot.idle_move", L"Idle movement", L"Does a dash dance when there is no opponent or while waiting."),
                S("bot.idle_move_range", L"Dash dance range", L"Moves at most this far from the center.", 100, 900, 10,
                  L"px", "bot.idle_move"),
                S("bot.idle_move_flip_ms", L"Direction flip interval", L"Changes direction every this many ms.", 200, 2000, 10,
                  L"ms", "bot.idle_move"),
                T("bot.stall_fix", L"Unstick", L"Dashes back / jumps when tangled up with the opponent."),
                S("bot.stall_fix_min_dx", L"Stuck distance", L"Counts as stuck if the horizontal distance is below this.", 40, 400, 5,
                  L"px", "bot.stall_fix"),
                S("bot.stall_fix_ms", L"Stuck time", L"Unsticks after this long without attacking.", 200, 2000, 50, L"ms",
                  "bot.stall_fix")}},
              {L"Edge and recovery", L"",
               {T("bot.edge_guard", L"Edge guard", L"Meets an offstage opponent at the ledge."),
                T("bot.edge_guard_unarmed", L"Unarmed edge guard", L"Edge guards even when unarmed.", "bot.edge_guard"),
                T("bot.edge_guard_chase_jump", L"Chase at edge", L"Chases by jumping while edge guarding.", "bot.edge_guard"),
                S("bot.edge_margin", L"Edge margin", L"Doesn't get closer to the stage edge than this.", 0, 300, 5, L"px"),
                T("bot.recover_sim_dir", L"Smart recovery", L"Picks the recovery direction by simulation."),
                T("bot.recover_drift_first", L"Drift first", L"Drifts first when recovering, saving the jump."),
                T("bot.recover_wall_hold", L"Hold the wall", L"Clings to the wall when recovering to gain time.")}}}});
        v.push_back(
            {L"\xEA18", L"Defense", L"Defense", L"Auto-dodge and evasion decisions.", PageKind::Cards,
             {{L"Auto-dodge", L"Dodges incoming attacks automatically. Applies instantly.",
               {SP(T(nullptr, L"Auto-dodge", L"Hotkey F8. Defends with this while the bot is on."), SP_AUTODODGE),
                SP(S("trigger.max_distance", L"Reaction distance", L"No dodge if the opponent is farther than this. Far right = unlimited.",
                     100, 1600, 10, L"px"),
                   SP_DIST),
                SP(S("timing.hold_ms", L"Dodge hold time", L"The dodge key is held this long.", 20, 200, 5, L"ms"),
                   SP_HOLD)}},
              {L"Dodge decision", L"When and in which direction to dodge.",
               {T("bot.dodge_veto", L"Block needless dodges", L"Doesn't waste a dodge on an attack that won't connect."),
                T("bot.dodge_sim", L"Dodge simulation", L"Calculates whether the hit will really land."),
                T("bot.dodge_sim_projectile", L"Projectile simulation", L"Also for ranged attacks such as arrows / projectiles.",
                  "bot.dodge_sim"),
                T("bot.dodge_brake", L"Dodge brake", L"Prevents sliding off into the void after a dodge."),
                T("bot.dodge_dir", L"Directional dodge", L"Uses a directional dodge toward the safe side."),
                T("bot.dodge_dir_prefer", L"Prefer directional", L"Directional dodge instead of neutral when safe.", "bot.dodge_dir"),
                T("bot.dodge_down", L"Down dodge", L"Allows a downward directional dodge in the air."),
                T("bot.dodge_follow", L"Follow-up after dodge", L"Punish hit after the dodge."),
                T("bot.dodge_lead_adapt", L"Adapt timing", L"Learns the dodge press timing for each opponent."),
                T("bot.dodge_use_cpu_plan", L"Read CPU plan", L"The bot reads the hit moment the opponent has planned."),
                T("bot.dodge_wait_in_stun", L"Wait while stunned", L"Doesn't press while stunned; presses when the stun ends.")}},
              {L"Evasion", L"Escaping by movement instead of dodging.",
               {T("bot.evade_first", L"Evade first", L"Escapes by walking / dashing when possible, keeping the dodge in reserve."),
                T("bot.evade_dash", L"Evade with dash", L"Uses dash when evading.", "bot.evade_first"),
                T("bot.evade_air", L"Evade in air", L"Also tries to evade by movement while airborne.", "bot.evade_first"),
                T("bot.escape_sim", L"Escape simulation", L"Picks the escape path by collision simulation."),
                S("bot.dodge_press_lead_ms", L"Early dodge press", L"Presses this long before the hit.", 0, 300, 5, L"ms"),
                T("bot.counter_when_dodge_ready", L"Counter hit when dodge ready",
                  L"Tries to hit first even when the dodge is ready."),
                T("bot.nododge_attack", L"Attack without dodge", L"Attacks directly while the opponent has no dodge.")}}}});
        v.push_back(
            {L"\xE77B", L"Human-like", L"Human-like", L"Timing variation and taunts.", PageKind::Cards,
             {{L"Timing", L"Zero = fastest. Values are randomly distributed on every press.",
               {S("bot.legit_react_max_ms", L"Extra reaction delay", L"A delay between 0 and this value is added to every decision.", 0,
                  300, 5, L"ms"),
                P("bot.legit_dodge_miss_rate", L"Deliberate dodge misses", L"This fraction of dodges is skipped.", 0.5),
                S("bot.legit_tap_vary_ms", L"Press duration variation", L"Key hold duration varies by this much.", 0, 80, 1,
                  L"ms")}},
              {L"Taunt", L"Taunt keys must match the in-game emote keys. Right click = off.",
               {K("bot.legit_taunt_start_vk", L"Match start taunt", L"1.5–3.5 s after the match starts.", 0x31, false, true),
                K("bot.legit_taunt_end_vk", L"Match end taunt", L"On the results screen.", 0x32, false, true),
                K("bot.legit_taunt_kill_vk", L"KO taunt", L"When it kills the opponent.", 0x37, false, true),
                P("bot.legit_taunt_kill_rate", L"KO taunt probability", L"Chance to taunt on each KO.", 1.0)}}}});
        v.push_back(
            {L"\xE890", L"Visuals (ESP)", L"Visuals (ESP)", L"Drawings over the game. Applies instantly.", PageKind::Cards,
             {{L"Visibility", L"",
               {SP(T(nullptr, L"ESP layer", L"Hotkey F3. Draws over the game window."), SP_ESPVIS),
                T("esp.start_visible", L"Show on startup", L"ESP starts visible when the program starts."),
                T("esp.enabled", L"ESP enabled", L"If off, the ESP window is never opened.")}},
              {L"Drawings", L"",
               {T("esp.target", L"Target marker", L"The opponent the bot is targeting."),
                T("esp.hitboxes", L"Hitboxes", L"Hitboxes of active attacks."),
                T("esp.hurtboxes", L"Hurtboxes", L"The vulnerable area of characters."),
                T("esp.paths", L"Path predictions", L"Characters' upcoming movement paths."),
                T("esp.blast_lines", L"Blast zones", L"The stage's KO lines."),
                T("esp.segments", L"Ground lines", L"Platform and ground edges."),
                T("esp.items", L"Weapons and items", L"Weapons and gadgets on the ground."),
                T("esp.resources", L"Resources", L"Dodge and weapon status cards."),
                T("esp.assist", L"Assist lines", L"Lines showing the bot's decision reasoning.")}},
              {L"Box size", L"",
               {S("esp.box_half_width", L"Box half width", L"Character card frame.", 30, 150, 0.5, L"px"),
                S("esp.box_height", L"Box height", L"Character card frame.", 60, 300, 1, L"px")}}}});
        v.back().section = L"INTERFACE";
        v.push_back(
            {L"\xE765", L"Keys", L"Keys", L"Hotkeys and the game keys the bot presses.", PageKind::Cards,
             {{L"Hotkeys", L"Take effect after restart. Delete = default.",
               {K("hotkey.bot_vk", L"Bot on / off", L"", VK_F6, true),
                K("hotkey.assist_vk", L"Auto attack on / off", L"", VK_F5, true),
                K("hotkey.toggle_vk", L"Auto-dodge on / off", L"", VK_F8, true),
                K("hotkey.panel_vk", L"Show / hide this window", L"", VK_F7, true),
                K("hotkey.esp_vk", L"Show / hide ESP", L"", VK_F3, true),
                K("hotkey.quit_vk", L"Quit program", L"", VK_F9, true),
                K("hotkey.scan_vk", L"Online position scan", L"", VK_F10, true)}},
              {L"Game keys", L"If empty, the game's own key settings (bhKeybinds.sol) are used. Delete = back to the game's.",
               {BK(0, "bot.key_up", L"Up"), BK(1, "bot.key_down", L"Down"), BK(2, "bot.key_left", L"Left"),
                BK(3, "bot.key_right", L"Right"), BK(4, "bot.key_jump", L"Jump"), BK(5, "bot.key_light", L"Light attack"),
                BK(6, "bot.key_heavy", L"Heavy attack"), BK(7, "bot.key_dodge", L"Dodge"),
                BK(8, "bot.key_throw", L"Throw / pick up")}},
              {L"Window", L"",
               {SP(T("gui.topmost", L"Always on top", L"This window stays above other windows."), SP_TOPMOST),
                SP(T("ui.start_visible", L"Show on startup", L"This window is visible when the program starts."), SP_STARTVIS)}}}});
        v.push_back({L"\xE713", L"All settings", L"All settings",
                     L"Every setting in the code. Values are written to nbot.user.cfg; nbot.cfg is unchanged.", PageKind::All,
                     {}});
        v.back().section = L"ADVANCED";
        return v;
    }();
    return p;
}

struct NumTarget {
    std::string key;
    SettingApply apply = SettingApply::Bot;
    double mn = 0, mx = 0;
    bool clamp = false;
    bool pct = false;
    int special = SP_NONE;
    bool isInt = false;
};

}  // namespace

// ============================================================================

struct Gui::Impl {
    GuiShared* sh = nullptr;
    SettingsStore* st = nullptr;
    std::wstring ver;
    bool test = false;

    ComPtr<ID2D1Factory> f2d;
    ComPtr<IDWriteFactory> fdw;
    ComPtr<ID2D1HwndRenderTarget> hrt;
    ID2D1RenderTarget* rt = nullptr;
    ComPtr<ID2D1SolidColorBrush> br;
    ComPtr<ID2D1LinearGradientBrush> grad;
    ComPtr<IDWriteTextFormat> fTitle, fH2, fBody, fBodyB, fSmall, fSmallB, fTiny, fIcon, fIconS, fIconL, fBrand, fMono,
        fValue;
    std::wstring famText, famDisp, famIcon;

    std::thread thread;
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> ready{false};
    std::atomic<bool> capFlag{false};
    bool startVisible = false;
    float dpi = 96.f;

    // input (for one frame)
    float mx = -1, my = -1;
    bool mdown = false, pressed = false, released = false, rpressed = false;
    float wheel = 0;
    std::wstring chars;
    std::vector<int> keys;
    bool ctrlF = false;

    // state
    int page = 0;
    float scroll[16] = {}, scrollT[16] = {};
    float maxScroll = 0;
    D2D1_RECT_F clip = R(0, 0, kW, kH);
    bool clipOn = false;
    std::uint64_t hot = 0, active = 0, focus = 0, capture = 0;
    bool focusHit = false;
    NumTarget focusT;
    std::wstring editBuf;
    RowDef captureRow;
    bool searchFocus = false, searchHit = false;
    std::wstring search;
    std::unordered_map<std::uint64_t, float> anim;
    std::unordered_map<std::uint64_t, double> dragVal;
    bool animating = false, dirty = true;
    double lastMs = 0, caretT = 0;
    float dt = 1.f / 60.f;
    std::uint64_t lastSeq = 0, lastVer = 0, lastSig = 0;
    bool dragBar = false;
    float dragBarOff = 0;
    double resetArmUntil = 0;
    GuiShared::Status stc;
    bot::KeyMap km;
    std::uint64_t kmVer = 0;
    bool topmost = false;

    // ---------------------------------------------------------------- resources
    bool initFactories() {
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f2d.GetAddressOf()))) return false;
        if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(fdw.GetAddressOf()))))
            return false;
        ComPtr<IDWriteFontCollection> sys;
        fdw->GetSystemFontCollection(&sys);
        auto has = [&](const wchar_t* n) {
            UINT32 i = 0;
            BOOL e = FALSE;
            return sys && SUCCEEDED(sys->FindFamilyName(n, &i, &e)) && e;
        };
        famText = has(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
        famDisp = has(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
        famIcon = has(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
        auto mk = [&](ComPtr<IDWriteTextFormat>& f, const std::wstring& fam, float size, DWRITE_FONT_WEIGHT w) {
            fdw->CreateTextFormat(fam.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                  L"tr-TR", &f);
            if (!f) return;
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> sign;
            fdw->CreateEllipsisTrimmingSign(f.Get(), &sign);
            f->SetTrimming(&tr, sign.Get());
        };
        mk(fTitle, famDisp, 26.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        mk(fH2, famDisp, 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        mk(fBody, famText, 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fBodyB, famText, 14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        mk(fSmall, famText, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fSmallB, famText, 12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        mk(fTiny, famText, 10.5f, DWRITE_FONT_WEIGHT_BOLD);
        mk(fIcon, famIcon, 16.f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fIconS, famIcon, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fIconL, famIcon, 20.f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fBrand, famDisp, 17.f, DWRITE_FONT_WEIGHT_BOLD);
        mk(fMono, L"Cascadia Mono", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
        mk(fValue, famText, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        return fTitle && fBody && fIcon;
    }

    void bindTarget(ID2D1RenderTarget* t) {
        rt = t;
        br.Reset();
        grad.Reset();
        rt->CreateSolidColorBrush(rgb(th::text), &br);
        D2D1_GRADIENT_STOP stops[2] = {{0.f, rgb(th::accent)}, {1.f, rgb(th::accent2)}};
        ComPtr<ID2D1GradientStopCollection> coll;
        rt->CreateGradientStopCollection(stops, 2, &coll);
        if (coll) {
            rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 1)),
                                          coll.Get(), &grad);
        }
    }

    // ---------------------------------------------------------------- drawing helpers
    void fill(const D2D1_RECT_F& r, D2D1_COLOR_F c) {
        br->SetColor(c);
        rt->FillRectangle(r, br.Get());
    }
    void fillRR(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F c) {
        br->SetColor(c);
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br.Get());
    }
    void strokeRR(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F c, float w = 1.f) {
        br->SetColor(c);
        const D2D1_RECT_F q = R(r.left + w / 2, r.top + w / 2, r.right - w / 2, r.bottom - w / 2);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(q, rad, rad), br.Get(), w);
    }
    void circle(float x, float y, float rad, D2D1_COLOR_F c) {
        br->SetColor(c);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), rad, rad), br.Get());
    }
    void line(float x0, float y0, float x1, float y1, D2D1_COLOR_F c, float w = 1.f) {
        br->SetColor(c);
        rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), br.Get(), w);
    }
    void text(const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& r, D2D1_COLOR_F c,
              DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_PARAGRAPH_ALIGNMENT pa = DWRITE_PARAGRAPH_ALIGNMENT_CENTER) {
        if (s.empty() || f == nullptr) return;
        f->SetTextAlignment(a);
        f->SetParagraphAlignment(pa);
        br->SetColor(c);
        rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    float textW(const std::wstring& s, IDWriteTextFormat* f) {
        if (s.empty() || f == nullptr) return 0.f;
        ComPtr<IDWriteTextLayout> l;
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        if (FAILED(fdw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), f, 4000.f, 100.f, &l))) return 0.f;
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }
    void icon(const wchar_t* g, IDWriteTextFormat* f, const D2D1_RECT_F& r, D2D1_COLOR_F c) {
        text(g, f, r, c, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    float an(std::uint64_t id, float target, float speed = 16.f) {
        auto [it, fresh] = anim.try_emplace(id, target);
        float& v = it->second;
        if (fresh) return v;
        const float k = 1.f - std::exp(-speed * dt);
        v += (target - v) * k;
        if (std::fabs(target - v) > 0.002f) {
            animating = true;
        } else {
            v = target;
        }
        return v;
    }

    // ---------------------------------------------------------------- interaction
    bool hover(const D2D1_RECT_F& r) const {
        if (!inR(r, mx, my)) return false;
        if (clipOn && !inR(clip, mx, my)) return false;
        return true;
    }
    bool button(std::uint64_t id, const D2D1_RECT_F& r) {
        const bool h = hover(r);
        if (h) hot = id;
        if (h && pressed) active = id;
        return released && active == id && h;
    }

    // ---------------------------------------------------------------- controls
    void drawToggle(const D2D1_RECT_F& r, float t, bool enabled) {
        const float a = enabled ? 1.f : 0.4f;
        D2D1_COLOR_F tc = lerpC(rgb(th::track, a), rgb(th::accent, a), t);
        const float h = r.bottom - r.top;
        fillRR(r, h / 2, tc);
        if (t < 0.5f) strokeRR(r, h / 2, rgb(0x3A4050, a * (1 - t * 2)));
        const float kr = h / 2 - 4.f;
        const float kx = r.left + h / 2 + (r.right - r.left - h) * t;
        circle(kx, (r.top + r.bottom) / 2, kr, rgb(0xFFFFFF, a * (0.75f + 0.25f * t)));
    }

    bool rowBool(const RowDef& d) {
        switch (d.special) {
            case SP_AUTODODGE: return sh->autoDodge.load();
            case SP_ASSIST: return sh->assistOn.load();
            case SP_ESPVIS: return sh->espOn.load();
            case SP_TOPMOST: return st->getBool("gui.topmost", false);
            case SP_STARTVIS: return st->getBool("ui.start_visible", true);
            default: return st->getBool(d.key, false);
        }
    }
    void rowSetBool(const RowDef& d, bool v) {
        switch (d.special) {
            case SP_AUTODODGE: sh->autoDodge.store(v); break;
            case SP_ASSIST: sh->assistReq.store(v ? 1 : 0); break;
            case SP_ESPVIS: sh->espReq.store(v ? 1 : 0); break;
            case SP_TOPMOST:
                st->setBool("gui.topmost", v, SettingApply::Live);
                applyTopmost();
                break;
            case SP_STARTVIS: st->setBool("ui.start_visible", v, SettingApply::Live); break;
            default: st->setBool(d.key, v, settingApply(d.key)); break;
        }
    }
    double rowNum(const RowDef& d) {
        switch (d.special) {
            case SP_DIST: {
                const double v = sh->maxDistance.load();
                return v < 0 ? d.mx : v;
            }
            case SP_HOLD: return sh->holdMs.load();
            default: {
                const SettingDef* sd = findSetting(d.key);
                const double fb = sd ? std::atof(sd->def) : d.mn;
                return st->getNum(d.key, fb);
            }
        }
    }
    void numCommit(const NumTarget& t, double v) {
        if (t.clamp) v = std::clamp(v, t.mn, t.mx);
        if (t.isInt) v = std::round(v);
        switch (t.special) {
            case SP_DIST: {
                const double s = v >= t.mx - 1e-6 ? -1.0 : v;
                sh->maxDistance.store(s);
                sh->liveVersion.fetch_add(1);
                st->setNum("trigger.max_distance", s, SettingApply::Live);
                break;
            }
            case SP_HOLD:
                sh->holdMs.store(v);
                sh->liveVersion.fetch_add(1);
                st->setNum("timing.hold_ms", v, SettingApply::Live);
                break;
            default: st->setNum(t.key, v, t.apply); break;
        }
    }
    std::wstring numText(double v, const RowDef& d) {
        if (d.special == SP_DIST && v >= d.mx - 1e-6) return L"unlimited";
        wchar_t b[48];
        if (d.pct) {
            std::swprintf(b, 48, L"%.0f%%", v * 100.0);
        } else if (d.step >= 1.0 || std::fabs(v - std::round(v)) < 1e-9) {
            std::swprintf(b, 48, L"%.0f", v);
        } else {
            std::swprintf(b, 48, L"%.1f", v);
        }
        std::wstring s = b;
        if (!d.pct && d.unit && *d.unit) s += std::wstring(L" ") + d.unit;
        return s;
    }

    void beginEdit(std::uint64_t id, const NumTarget& t, const std::wstring& init) {
        if (focus != 0 && focus != id) commitEdit();
        focus = id;
        focusT = t;
        editBuf = init;
        caretT = 0;
        searchFocus = false;
    }
    void commitEdit() {
        if (focus == 0) return;
        std::wstring s = editBuf;
        for (auto& c : s) {
            if (c == L',') c = L'.';
        }
        s.erase(std::remove(s.begin(), s.end(), L'%'), s.end());
        try {
            if (!s.empty()) {
                double v = std::stod(s);
                if (focusT.pct) v /= 100.0;
                numCommit(focusT, v);
            }
        } catch (...) {
        }
        focus = 0;
        editBuf.clear();
    }
    void editBox(std::uint64_t id, const D2D1_RECT_F& r, const std::wstring& shown, const NumTarget& t,
                 const std::wstring& editInit, bool enabled) {
        const bool h = enabled && hover(r);
        const bool f = focus == id;
        if (h && pressed) {
            focusHit = true;
            if (!f) beginEdit(id, t, editInit);
        }
        const float hv = an(id ^ 0x55, h || f ? 1.f : 0.f);
        fillRR(r, 7, rgb(th::input, enabled ? 1.f : 0.5f));
        strokeRR(r, 7, f ? rgb(th::accent) : lerpC(rgb(th::border), rgb(0x3A4152), hv));
        const D2D1_RECT_F tr = R(r.left + 8, r.top, r.right - 8, r.bottom);
        if (f) {
            text(editBuf, fValue.Get(), tr, rgb(th::text), DWRITE_TEXT_ALIGNMENT_CENTER);
            const float w = textW(editBuf, fValue.Get());
            const float cx = (r.left + r.right) / 2 + w / 2 + 1;
            if (std::fmod(caretT, 1.0) < 0.55) line(cx, r.top + 8, cx, r.bottom - 8, rgb(th::accent), 1.5f);
            animating = true;
        } else {
            text(shown, fValue.Get(), tr, rgb(enabled ? th::text : th::text3), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    void slider(std::uint64_t id, const RowDef& d, float x0, float x1, float cy, bool enabled) {
        const double cur = rowNum(d);
        double v = cur;
        const auto dv = dragVal.find(id);
        if (active == id && dv != dragVal.end()) v = dv->second;
        const D2D1_RECT_F hitR = R(x0 - 8, cy - 14, x1 + 8, cy + 14);
        const bool h = enabled && hover(hitR);
        if (h) hot = id;
        if (h && pressed) active = id;
        if (active == id && enabled && (mdown || released)) {
            double t = std::clamp(static_cast<double>((mx - x0) / (x1 - x0)), 0.0, 1.0);
            double nv = d.mn + t * (d.mx - d.mn);
            if (d.step > 0) nv = d.mn + std::round((nv - d.mn) / d.step) * d.step;
            nv = std::clamp(nv, d.mn, d.mx);
            dragVal[id] = nv;
            v = nv;
            if (released) {
                NumTarget nt{d.key ? d.key : "", d.key ? settingApply(d.key) : SettingApply::Live, d.mn, d.mx, true,
                             d.pct, d.special, false};
                numCommit(nt, nv);
                dragVal.erase(id);
            }
        }
        const float a = enabled ? 1.f : 0.4f;
        const double tt = d.mx > d.mn ? std::clamp((v - d.mn) / (d.mx - d.mn), 0.0, 1.0) : 0.0;
        const float tx = x0 + static_cast<float>(tt) * (x1 - x0);
        fillRR(R(x0, cy - 2.5f, x1, cy + 2.5f), 2.5f, rgb(th::track, a));
        if (tx > x0 + 1) fillRR(R(x0, cy - 2.5f, tx, cy + 2.5f), 2.5f, rgb(th::accent, a));
        const float hv = an(id ^ 0x77, (h || active == id) ? 1.f : 0.f);
        if (hv > 0.01f) circle(tx, cy, 12.f, rgb(th::accent, 0.22f * hv * a));
        circle(tx, cy, 8.f, rgb(0xFFFFFF, a));
        circle(tx, cy, 3.5f, rgb(th::accent, a));
    }

    // Row frame: label, description, reset button, restart chip. Takes the control's left edge.
    // Returns true if the pointer is over the row's reset button (so the row click is not swallowed).
    bool rowFrame(const RowDef& d, std::uint64_t rid, const D2D1_RECT_F& r, float ctlLeft, bool enabled, bool last) {
        const bool h = hover(r);
        const float hv = an(rid ^ 0x91, h ? 1.f : 0.f, 20.f);
        if (hv > 0.01f) fillRR(R(r.left + 6, r.top + 3, r.right - 6, r.bottom - 3), 8, rgb(0xFFFFFF, 0.025f * hv));
        const float x = r.left + 22;
        const std::wstring label = d.label;
        // With no description, the label is vertically centered.
        const float ly = (d.desc && *d.desc) ? r.top + 11 : (r.top + r.bottom) / 2 - 11;
        text(label, fBodyB.Get(), R(x, ly, ctlLeft - 16, ly + 22), rgb(enabled ? th::text : th::text3),
             DWRITE_TEXT_ALIGNMENT_LEADING);
        float lx = x + std::min(textW(label, fBodyB.Get()), ctlLeft - 16 - x) + 8;
        bool onReset = false;
        const bool isOver = d.key && d.special != SP_DIST && d.special != SP_HOLD && st->overridden(d.key);
        if (isOver) {
            const D2D1_RECT_F rr = R(lx, ly + 1, lx + 22, ly + 21);
            const std::uint64_t id = hid(d.key, 0x3E5E7);
            const bool rh = hover(rr);
            onReset = rh;
            if (rh) fillRR(rr, 5, rgb(th::accent, 0.18f));
            icon(L"\xE7A7", fIconS.Get(), rr, rgb(th::accent));
            if (button(id, rr)) {
                if (d.special == SP_TOPMOST) {
                    st->reset(d.key, SettingApply::Live);
                    applyTopmost();
                } else {
                    st->reset(d.key, d.special == SP_STARTVIS ? SettingApply::Live : settingApply(d.key));
                }
            }
            lx += 28;
        }
        // The Hotkeys card subtitle already says "after restart": no chip on key rows.
        if (d.key && d.special == SP_NONE && d.ctl != Ctl::Key && settingApply(d.key) == SettingApply::Restart) {
            const std::wstring chip = L"RESTART REQUIRED";
            const float cw = textW(chip, fTiny.Get()) + 14;
            if (lx + cw < ctlLeft - 8) {
                const D2D1_RECT_F cr = R(lx, ly + 3, lx + cw, ly + 20);
                fillRR(cr, 4, rgb(th::warn, 0.13f));
                text(chip, fTiny.Get(), cr, rgb(th::warn), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        if (d.desc && *d.desc) {
            text(d.desc, fSmall.Get(), R(x, r.top + 34, ctlLeft - 16, r.top + 54), rgb(enabled ? th::text2 : th::text3),
                 DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (!last) line(r.left + 22, r.bottom - 0.5f, r.right - 22, r.bottom - 0.5f, rgb(th::border));
        return onReset;
    }

    int keyValue(const RowDef& d, std::wstring* src) {
        if (d.special == SP_BOTKEY) {
            refreshKeymap();
            const int vk = km.vk[d.act];
            if (src) {
                const std::string& s = km.source[d.act];
                if (vk == 0) {
                    *src = s.empty() ? L"unassigned" : widen(s);
                } else if (s.rfind("bhKeybinds", 0) == 0) {
                    *src = L"from the game's key settings";
                } else {
                    *src = st->overridden(d.key) ? L"assigned here" : L"nbot.cfg";
                }
            }
            return vk;
        }
        const std::string v = st->get(d.key);
        if (v.empty()) return d.fallbackVk;
        return static_cast<int>(st->getNum(d.key, d.fallbackVk));
    }

    void refreshKeymap() {
        const std::uint64_t v = st->version();
        if (v == kmVer) return;
        kmVer = v;
        const Config c = st->effective();
        const std::wstring sol =
            c.str("input.keybinds_file") ? widen(*c.str("input.keybinds_file")) : keybinds::defaultPath();
        km = bot::loadKeyMap(c, sol);
    }

    void row(const RowDef& d, float cx, float cw, float& y, bool last) {
        const D2D1_RECT_F r = R(cx, y, cx + cw, y + kRowH);
        y += kRowH;
        if (r.bottom < clip.top - 4 || r.top > clip.bottom + 4) return;  // not visible
        const bool enabled = d.dep == nullptr || st->getBool(d.dep, true);
        const float right = cx + cw - 22;
        const float cy = (r.top + r.bottom) / 2;
        const std::uint64_t id = hid(d.key ? d.key : "", 0x700 + static_cast<std::uint64_t>(d.special)) ^
                                 hid(narrow(d.label).c_str(), 3);
        switch (d.ctl) {
            case Ctl::Toggle: {
                const float tw = 44, tht = 24;
                const D2D1_RECT_F tr = R(right - tw, cy - tht / 2, right, cy + tht / 2);
                const bool onReset = rowFrame(d, id, r, tr.left, enabled, last);
                const bool v = rowBool(d);
                if (enabled && !onReset && button(id, r)) rowSetBool(d, !v);
                const bool vNow = rowBool(d);
                drawToggle(tr, an(id, vNow ? 1.f : 0.f, 18.f), enabled);
                break;
            }
            case Ctl::Slider: {
                const float vbW = 92, trackW = 210;
                const D2D1_RECT_F vb = R(right - vbW, cy - 16, right, cy + 16);
                const float x1 = vb.left - 22, x0 = x1 - trackW;
                rowFrame(d, id, r, x0 - 10, enabled, last);
                slider(id, d, x0, x1, cy, enabled);
                double v = rowNum(d);
                const auto dv = dragVal.find(id);
                if (active == id && dv != dragVal.end()) v = dv->second;
                NumTarget nt{d.key ? d.key : "", d.key ? settingApply(d.key) : SettingApply::Live, d.mn, d.mx, true,
                             d.pct, d.special, false};
                std::wstring init;
                {
                    wchar_t b[32];
                    if (d.pct) {
                        std::swprintf(b, 32, L"%.0f", v * 100.0);
                    } else {
                        const std::string s = SettingsStore::formatNum(v);
                        std::swprintf(b, 32, L"%hs", s.c_str());
                    }
                    init = b;
                }
                editBox(id ^ 0xED17, vb, numText(v, d), nt, init, enabled);
                break;
            }
            case Ctl::Key: {
                const D2D1_RECT_F kb = R(right - 150, cy - 17, right, cy + 17);
                std::wstring src;
                const int vk = keyValue(d, &src);
                RowDef dd = d;
                if (d.special == SP_BOTKEY) dd.desc = src.c_str();
                const bool onReset = rowFrame(dd, id, r, kb.left, enabled, last);
                (void)onReset;
                const bool cap = capture == id;
                const bool h = hover(kb);
                if (h) hot = id;
                if (h && pressed) {
                    active = id;
                    focusHit = true;
                }
                if (released && active == id && h) {
                    capture = id;
                    captureRow = d;
                    capFlag.store(true);
                    if (focus) commitEdit();
                }
                if (h && rpressed && d.allowZero) {
                    st->setVk(d.key, 0, settingApply(d.key));
                }
                const float hv = an(id ^ 0x99, h || cap ? 1.f : 0.f);
                fillRR(kb, 8, rgb(cap ? 0x1A1D33 : th::input));
                strokeRR(kb, 8, cap ? rgb(th::accent) : lerpC(rgb(th::border), rgb(0x3A4152), hv), cap ? 1.5f : 1.f);
                if (cap) {
                    text(L"Press a key…", fValue.Get(), kb, rgb(th::accent), DWRITE_TEXT_ALIGNMENT_CENTER);
                    animating = true;
                } else {
                    const std::wstring nm = vkName(vk);
                    icon(L"\xE765", fIconS.Get(), R(kb.left + 8, kb.top, kb.left + 30, kb.bottom),
                         rgb(vk ? th::text3 : 0x444A5A));
                    text(nm, fValue.Get(), R(kb.left + 30, kb.top, kb.right - 10, kb.bottom),
                         rgb(vk ? th::text : th::text3), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
                break;
            }
        }
    }

    // Key binding: keys coming from window messages
    void handleCapture() {
        if (capture == 0) return;
        if (pressed && active != capture && !focusHit) {
            // clicked elsewhere: cancel
        }
        for (const int k : keys) {
            const RowDef& d = captureRow;
            if (k == VK_ESCAPE) {
                // cancel
            } else if (k == VK_DELETE || k == VK_BACK) {
                st->reset(d.key, settingApply(d.key));
            } else {
                const bool mouse = k == VK_MBUTTON || k == VK_XBUTTON1 || k == VK_XBUTTON2;
                if (mouse && !d.allowMouse) continue;
                st->setVk(d.key, k, settingApply(d.key));
            }
            capture = 0;
            capFlag.store(false);
            break;
        }
    }

    float cardHeight(const CardDef& c) const {
        return (c.sub && *c.sub ? 66.f : 52.f) + kRowH * static_cast<float>(c.rows.size()) + 6.f;
    }
    void cardBg(const D2D1_RECT_F& r) {
        fillRR(r, 12, rgb(th::card));
        strokeRR(r, 12, rgb(th::border));
    }
    void card(const CardDef& c, float cx, float cw, float& y) {
        const float h = cardHeight(c);
        const D2D1_RECT_F r = R(cx, y, cx + cw, y + h);
        if (!(r.bottom < clip.top || r.top > clip.bottom)) {
            cardBg(r);
            text(c.title, fH2.Get(), R(cx + 22, y + 16, cx + cw - 22, y + 38), rgb(th::text));
            if (c.sub && *c.sub) text(c.sub, fSmall.Get(), R(cx + 22, y + 38, cx + cw - 22, y + 56), rgb(th::text3));
        }
        float ry = y + (c.sub && *c.sub ? 62.f : 48.f);
        line(cx, ry - 0.5f, cx + cw, ry - 0.5f, rgb(th::border));
        for (std::size_t i = 0; i < c.rows.size(); ++i) row(c.rows[i], cx, cw, ry, i + 1 == c.rows.size());
        y += h + 18;
    }

    // ---------------------------------------------------------------- pages
    void pageHeader(const PageDef& p, float cx, float cw, float& y) {
        text(p.title, fTitle.Get(), R(cx, y, cx + cw, y + 36), rgb(th::text));
        text(p.sub, fBody.Get(), R(cx, y + 38, cx + cw, y + 58), rgb(th::text2));
        y += 80;
    }

    void tile(float x, float y, float w, float h, const wchar_t* glyph, const wchar_t* name, const wchar_t* sub,
              int vk, bool on, bool avail, std::uint64_t id, const std::function<void(bool)>& set) {
        const D2D1_RECT_F r = R(x, y, x + w, y + h);
        const bool hv = avail && hover(r);
        const float t = an(id, on ? 1.f : 0.f, 14.f);
        const float hh = an(id ^ 0x1234, hv ? 1.f : 0.f, 20.f);
        const D2D1_COLOR_F stc2 = on ? rgb(th::ok) : rgb(th::text3);
        fillRR(r, 14, lerpC(rgb(th::card), rgb(th::cardHi), hh));
        if (t > 0.01f && grad) {
            grad->SetStartPoint(D2D1::Point2F(x, y));
            grad->SetEndPoint(D2D1::Point2F(x + w, y + h));
            grad->SetOpacity(0.10f * t);
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 14, 14), grad.Get());
            grad->SetOpacity(1.f);
        }
        strokeRR(r, 14, lerpC(rgb(th::border), rgb(th::accent, 0.55f), t), 1.f);
        // icon
        const D2D1_RECT_F ir = R(x + 20, y + 20, x + 60, y + 60);
        fillRR(ir, 11, lerpC(rgb(0xFFFFFF, 0.05f), rgb(th::accent, 0.18f), t));
        icon(glyph, fIconL.Get(), ir, lerpC(rgb(th::text2), rgb(0xFFFFFF), t));
        // toggle
        const D2D1_RECT_F tr = R(x + w - 20 - 48, y + 28, x + w - 20, y + 54);
        drawToggle(tr, t, avail);
        text(name, fH2.Get(), R(x + 20, y + 74, x + w - 20, y + 96), rgb(avail ? th::text : th::text3));
        text(sub, fSmall.Get(), R(x + 20, y + 96, x + w - 20, y + 114), rgb(th::text2));
        // status + hotkey
        circle(x + 25, y + h - 22, 4, avail ? stc2 : rgb(th::warn));
        text(!avail ? L"UNAVAILABLE" : on ? L"ON" : L"OFF", fTiny.Get(),
             R(x + 36, y + h - 31, x + w - 80, y + h - 13), avail ? stc2 : rgb(th::warn));
        const std::wstring kn = vkName(vk);
        const float kw = textW(kn, fSmallB.Get()) + 18;
        const D2D1_RECT_F kr = R(x + w - 20 - kw, y + h - 33, x + w - 20, y + h - 11);
        fillRR(kr, 6, rgb(0xFFFFFF, 0.06f));
        strokeRR(kr, 6, rgb(th::border));
        text(kn, fSmallB.Get(), kr, rgb(th::text2), DWRITE_TEXT_ALIGNMENT_CENTER);
        if (avail && button(id, r)) set(!on);
    }

    void statusLine(float x, float y, float w, const wchar_t* label, const std::wstring& val, D2D1_COLOR_F dot,
                    bool last) {
        text(label, fBody.Get(), R(x + 22, y, x + 180, y + 48), rgb(th::text2));
        circle(x + 186, y + 24, 4, dot);
        text(val, fBodyB.Get(), R(x + 198, y, x + w - 22, y + 48), rgb(th::text));
        if (!last) line(x + 22, y + 47.5f, x + w - 22, y + 47.5f, rgb(th::border));
    }

    void pageHome(const PageDef& p, float cx, float cw, float& y) {
        pageHeader(p, cx, cw, y);
        const float gap = 14, tw = (cw - gap * 3) / 4, thh = 150;
        const int vBot = static_cast<int>(st->getNum("hotkey.bot_vk", VK_F6));
        const int vAst = static_cast<int>(st->getNum("hotkey.assist_vk", VK_F5));
        const int vDod = static_cast<int>(st->getNum("hotkey.toggle_vk", VK_F8));
        const int vEsp = static_cast<int>(st->getNum("hotkey.esp_vk", VK_F3));
        const bool botReady = sh->botReady.load();
        tile(cx, y, tw, thh, L"\xE7FC", L"Bot", botReady ? L"Plays by itself" : L"Missing key: Keys",
             vBot, sh->botOn.load(), stc.attached, hid("tile.bot"), [this](bool v) { sh->botReq.store(v ? 1 : 0); });
        tile(cx + tw + gap, y, tw, thh, L"\xE945", L"Auto attack", L"You play, it attacks", vAst,
             sh->assistOn.load(), botReady, hid("tile.assist"), [this](bool v) { sh->assistReq.store(v ? 1 : 0); });
        tile(cx + (tw + gap) * 2, y, tw, thh, L"\xEA18", L"Auto-dodge", L"Dodges attacks", vDod,
             sh->autoDodge.load(), true, hid("tile.dodge"), [this](bool v) { sh->autoDodge.store(v); });
        tile(cx + (tw + gap) * 3, y, tw, thh, L"\xE890", L"ESP", L"Overlay drawings", vEsp, sh->espOn.load(),
             sh->espAvail.load(), hid("tile.esp"), [this](bool v) { sh->espReq.store(v ? 1 : 0); });
        y += thh + 22;

        // Status
        {
            const float h = 52 + 48 * 3 + 4;
            const D2D1_RECT_F r = R(cx, y, cx + cw, y + h);
            cardBg(r);
            text(L"Connection", fH2.Get(), R(cx + 22, y + 16, cx + cw - 22, y + 38), rgb(th::text));
            float ry = y + 50;
            line(cx, ry - 0.5f, cx + cw, ry - 0.5f, rgb(th::border));
            const std::uint32_t pid = sh->gamePid.load();
            statusLine(cx, ry, cw, L"Game",
                       stc.attached ? (L"Connected · pid " + std::to_wstring(pid)) : std::wstring(L"Waiting (open the game)"),
                       rgb(stc.attached ? th::ok : th::warn), false);
            ry += 48;
            statusLine(cx, ry, cw, L"Focus",
                       !stc.attached ? std::wstring(L"—")
                       : stc.focusOk ? std::wstring(L"Game in front")
                                     : std::wstring(L"Game in background · bot sends no keys"),
                       rgb(!stc.attached ? th::text3 : stc.focusOk ? th::ok : th::warn), false);
            ry += 48;
            statusLine(cx, ry, cw, L"Input", stc.input.empty() ? std::wstring(L"—") : stc.input,
                       rgb(stc.inputWarn ? th::warn : th::ok), true);
            y += h + 18;
        }

        // Quick settings: two columns
        {
            static const RowDef quick[] = {
                T("bot.rage", L"Rage modu", L""),           T("bot.travel_dash_jump", L"Dash jump", L""),
                T("bot.dash_jump_fast_fall", L"Fast fall", L""), T("bot.idle_move", L"Idle movement", L""),
                T("bot.weapon_deny", L"Weapon denial", L""), T("bot.edge_guard", L"Edge guard", L""),
                T("bot.move_book", L"Move book", L""), T("bot.combo_learn", L"Combo learning", L""),
            };
            constexpr int n = static_cast<int>(std::size(quick));
            const float rh = 52;
            const float h = 52 + rh * (n / 2) + 6;
            const D2D1_RECT_F r = R(cx, y, cx + cw, y + h);
            cardBg(r);
            text(L"Quick settings", fH2.Get(), R(cx + 22, y + 16, cx + cw - 22, y + 38), rgb(th::text));
            float ry = y + 50;
            line(cx, ry - 0.5f, cx + cw, ry - 0.5f, rgb(th::border));
            const float colW = cw / 2;
            line(cx + colW, ry + 10, cx + colW, y + h - 12, rgb(th::border));
            for (int i = 0; i < n; ++i) {
                const RowDef& d = quick[i];
                const float x = cx + colW * static_cast<float>(i % 2);
                const float yy = ry + rh * static_cast<float>(i / 2);
                const D2D1_RECT_F rr = R(x + 6, yy + 4, x + colW - 6, yy + rh - 4);
                const std::uint64_t id = hid(d.key, 0x51C);
                const bool h2 = hover(rr);
                const float hv = an(id ^ 0x2, h2 ? 1.f : 0.f, 20.f);
                if (hv > 0.01f) fillRR(rr, 8, rgb(0xFFFFFF, 0.025f * hv));
                text(d.label, fBodyB.Get(), R(x + 22, yy, x + colW - 90, yy + rh), rgb(th::text));
                if (st->overridden(d.key)) circle(x + 14, yy + rh / 2, 3, rgb(th::accent));
                const bool v = st->getBool(d.key, false);
                if (button(id, rr)) st->setBool(d.key, !v, settingApply(d.key));
                const D2D1_RECT_F tr = R(x + colW - 22 - 44, yy + rh / 2 - 12, x + colW - 22, yy + rh / 2 + 12);
                drawToggle(tr, an(id, st->getBool(d.key, false) ? 1.f : 0.f, 18.f), true);
                if (i + 2 < n) line(x + 22, yy + rh - 0.5f, x + colW - 22, yy + rh - 0.5f, rgb(th::border));
            }
            y += h + 18;
        }
    }

    void pageAll(const PageDef& p, float cx, float cw, float& y) {
        pageHeader(p, cx, cw, y);
        // search
        const D2D1_RECT_F sr = R(cx, y, cx + cw, y + 44);
        const bool sh2 = hover(sr);
        if (sh2 && pressed) {
            if (focus) commitEdit();
            searchFocus = true;
            searchHit = true;
        }
        if (ctrlF) searchFocus = true;
        fillRR(sr, 10, rgb(th::card));
        strokeRR(sr, 10, searchFocus ? rgb(th::accent) : rgb(sh2 ? 0x3A4152 : th::border), searchFocus ? 1.5f : 1.f);
        icon(L"\xE721", fIcon.Get(), R(cx + 8, y, cx + 42, y + 44), rgb(th::text3));
        if (search.empty() && !searchFocus) {
            text(L"Search settings (key or description)…  Ctrl+F", fBody.Get(), R(cx + 44, y, cx + cw - 16, y + 44),
                 rgb(th::text3));
        } else {
            text(search, fBody.Get(), R(cx + 44, y, cx + cw - 16, y + 44), rgb(th::text));
            if (searchFocus) {
                animating = true;
                const float w = textW(search, fBody.Get());
                if (std::fmod(caretT, 1.0) < 0.55)
                    line(cx + 45 + w, y + 12, cx + 45 + w, y + 32, rgb(th::accent), 1.5f);
            }
        }
        y += 58;

        const auto& cat = settingCatalog();
        const std::wstring q = lowerW(search);
        std::vector<const SettingDef*> hits;
        for (const auto& d : cat) {
            if (q.empty()) {
                hits.push_back(&d);
                continue;
            }
            const std::wstring k = lowerW(widen(d.key)), ds = lowerW(widen(d.desc));
            if (k.find(q) != std::wstring::npos || ds.find(q) != std::wstring::npos) hits.push_back(&d);
        }
        wchar_t cnt[96];
        std::swprintf(cnt, 96, L"%zu settings shown · %zu changed", hits.size(), st->overrideCount());
        text(cnt, fSmall.Get(), R(cx + 2, y, cx + cw, y + 18), rgb(th::text3));
        y += 28;
        if (hits.empty()) {
            text(L"No matching settings.", fBody.Get(), R(cx, y, cx + cw, y + 40), rgb(th::text2));
            y += 40;
            return;
        }

        // groups: first part of the key
        std::size_t i = 0;
        while (i < hits.size()) {
            const std::string grp = std::string(hits[i]->key).substr(0, std::string(hits[i]->key).find('.'));
            std::size_t j = i;
            while (j < hits.size() && std::string(hits[j]->key).rfind(grp + ".", 0) == 0) ++j;
            const float rh = 58;
            const float h = 48 + rh * static_cast<float>(j - i) + 4;
            const D2D1_RECT_F r = R(cx, y, cx + cw, y + h);
            if (!(r.bottom < clip.top || r.top > clip.bottom)) {
                cardBg(r);
                wchar_t gt[64];
                std::swprintf(gt, 64, L"%hs  ·  %zu", grp.c_str(), j - i);
                text(gt, fH2.Get(), R(cx + 22, y + 13, cx + cw - 22, y + 37), rgb(th::text));
            }
            float ry = y + 48;
            line(cx, ry - 0.5f, cx + cw, ry - 0.5f, rgb(th::border));
            for (std::size_t k = i; k < j; ++k) {
                allRow(*hits[k], cx, cw, ry, rh, k + 1 == j);
            }
            y += h + 16;
            i = j;
        }
    }

    void allRow(const SettingDef& d, float cx, float cw, float& y, float rh, bool last) {
        const D2D1_RECT_F r = R(cx, y, cx + cw, y + rh);
        y += rh;
        if (r.bottom < clip.top - 4 || r.top > clip.bottom + 4) return;
        const float right = cx + cw - 22;
        const float cy = (r.top + r.bottom) / 2;
        const std::uint64_t id = hid(d.key, 0xA11);
        const bool h = hover(r);
        const float hv = an(id ^ 0x5, h ? 1.f : 0.f, 20.f);
        if (hv > 0.01f) fillRR(R(r.left + 6, r.top + 3, r.right - 6, r.bottom - 3), 8, rgb(0xFFFFFF, 0.025f * hv));
        const float ctlL = right - (d.kind == SettingKind::Bool ? 44.f : 120.f);
        const std::wstring key = widen(d.key);
        text(key, fMono.Get(), R(cx + 22, r.top + 9, ctlL - 16, r.top + 29), rgb(th::text));
        float lx = cx + 22 + std::min(textW(key, fMono.Get()), ctlL - 40 - cx) + 8;
        bool onReset = false;
        if (st->overridden(d.key)) {
            const D2D1_RECT_F rr = R(lx, r.top + 9, lx + 22, r.top + 29);
            onReset = hover(rr);
            if (onReset) fillRR(rr, 5, rgb(th::accent, 0.18f));
            icon(L"\xE7A7", fIconS.Get(), rr, rgb(th::accent));
            if (button(id ^ 0xEE, rr)) st->reset(d.key, d.apply);
            lx += 28;
        }
        if (d.apply == SettingApply::Restart) {
            const std::wstring chip = L"RESTART REQUIRED";
            const float w = textW(chip, fTiny.Get()) + 14;
            if (lx + w < ctlL - 8) {
                const D2D1_RECT_F crr = R(lx, r.top + 10, lx + w, r.top + 27);
                fillRR(crr, 4, rgb(th::warn, 0.13f));
                text(chip, fTiny.Get(), crr, rgb(th::warn), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        text(widen(d.desc), fSmall.Get(), R(cx + 22, r.top + 31, ctlL - 16, r.top + 49), rgb(th::text2));
        if (!last) line(cx + 22, r.bottom - 0.5f, cx + cw - 22, r.bottom - 0.5f, rgb(th::border));

        if (d.kind == SettingKind::Bool) {
            const bool v = st->getBool(d.key, std::string(d.def) == "true");
            if (!onReset && button(id, r)) st->setBool(d.key, !v, d.apply);
            const D2D1_RECT_F tr = R(right - 44, cy - 12, right, cy + 12);
            drawToggle(tr, an(id, st->getBool(d.key, std::string(d.def) == "true") ? 1.f : 0.f, 18.f), true);
        } else {
            const std::string cur = st->get(d.key);
            const D2D1_RECT_F vb = R(right - 120, cy - 16, right, cy + 16);
            NumTarget nt{d.key, d.apply, 0, 0, false, false, SP_NONE, d.kind == SettingKind::Int};
            editBox(id ^ 0xED, vb, widen(cur), nt, widen(cur), true);
            // wheel: step while focused
            if (focus == (id ^ 0xED) && wheel != 0) {
                double v = st->getNum(d.key, std::atof(d.def));
                const double av = std::fabs(v);
                const double step = av >= 1000 ? 50 : av >= 100 ? 10 : av >= 10 ? 1 : av >= 1 ? 0.5 : 0.05;
                v += step * wheel;
                numCommit(nt, v);
                editBuf = widen(SettingsStore::formatNum(v));
                wheel = 0;
            }
        }
    }

    // ---------------------------------------------------------------- frame
    void sidebar(float H) {
        fill(R(0, 0, kSide, H), rgb(th::side));
        line(kSide - 0.5f, 0, kSide - 0.5f, H, rgb(th::border));
        // brand
        const D2D1_RECT_F lg = R(22, 20, 56, 54);
        if (grad) {
            grad->SetStartPoint(D2D1::Point2F(lg.left, lg.top));
            grad->SetEndPoint(D2D1::Point2F(lg.right, lg.bottom));
            rt->FillRoundedRectangle(D2D1::RoundedRect(lg, 10, 10), grad.Get());
        }
        icon(L"\xE945", fIcon.Get(), lg, rgb(0xFFFFFF));
        text(L"Nbot", fBrand.Get(), R(68, 18, kSide - 10, 38), rgb(th::text));
        text(L"Control center", fSmall.Get(), R(68, 37, kSide - 10, 55), rgb(th::text3));

        // navigation
        const auto& ps = pages();
        float y = 84;
        std::vector<float> ys(ps.size());
        for (std::size_t i = 0; i < ps.size(); ++i) {
            if (ps[i].section) {
                y += 10;
                text(ps[i].section, fTiny.Get(), R(26, y, kSide - 20, y + 18), rgb(th::text3));
                y += 22;
            }
            ys[i] = y;
            y += 40;
        }
        const float selY = an(hid("navsel"), ys[static_cast<std::size_t>(page)], 18.f);
        fillRR(R(12, selY, kSide - 12, selY + 38), 9, rgb(th::accent, 0.13f));
        fillRR(R(12, selY + 10, 15, selY + 28), 1.5f, rgb(th::accent));
        for (std::size_t i = 0; i < ps.size(); ++i) {
            const D2D1_RECT_F r = R(12, ys[i], kSide - 12, ys[i] + 38);
            const std::uint64_t id = hid("nav", i + 1);
            const bool sel = static_cast<int>(i) == page;
            const bool h = hover(r);
            const float hv = an(id, h && !sel ? 1.f : 0.f, 20.f);
            if (hv > 0.01f) fillRR(r, 9, rgb(0xFFFFFF, 0.04f * hv));
            const D2D1_COLOR_F c = sel ? rgb(th::text) : lerpC(rgb(th::text2), rgb(th::text), hv);
            icon(ps[i].icon, fIcon.Get(), R(24, r.top, 52, r.bottom), sel ? rgb(th::accent) : c);
            text(ps[i].name, sel ? fBodyB.Get() : fBody.Get(), R(60, r.top, r.right - 40, r.bottom), c);
            if (ps[i].kind == PageKind::All) {
                const std::size_t n = st->overrideCount();
                if (n > 0) {
                    const std::wstring s = std::to_wstring(n);
                    const float w = std::max(22.f, textW(s, fTiny.Get()) + 12);
                    const D2D1_RECT_F b = R(r.right - 10 - w, r.top + 10, r.right - 10, r.bottom - 10);
                    fillRR(b, 9, rgb(th::accent, 0.22f));
                    text(s, fTiny.Get(), b, rgb(0xC9CCFF), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
            if (button(id, r) && !sel) {
                if (focus) commitEdit();
                searchFocus = false;
                page = static_cast<int>(i);
            }
        }

        // bottom: connection summary
        const D2D1_RECT_F sc = R(12, H - 108, kSide - 12, H - 52);
        fillRR(sc, 10, rgb(th::card));
        strokeRR(sc, 10, rgb(th::border));
        const bool att = stc.attached;
        circle(30, sc.top + 20, 4.5f, rgb(att ? th::ok : th::warn));
        if (att) circle(30, sc.top + 20, 8.f, rgb(th::ok, 0.18f));
        text(att ? L"Connected to game" : L"Waiting for game", fSmallB.Get(), R(44, sc.top + 10, sc.right - 10, sc.top + 30),
             rgb(th::text));
        std::wstring s2 = !att ? L"Open Brawlhalla" : stc.focusOk ? L"Game in front" : L"Game in background";
        if (att) {
            s2 += sh->botOn.load() ? L" · bot on" : sh->assistOn.load() ? L" · auto attack" : L" · bot off";
        }
        text(s2, fSmall.Get(), R(44, sc.top + 29, sc.right - 10, sc.top + 47), rgb(th::text3));
        const std::wstring hint = vkName(static_cast<int>(st->getNum("hotkey.panel_vk", VK_F7))) + L" hide  ·  " +
                                  vkName(static_cast<int>(st->getNum("hotkey.quit_vk", VK_F9))) + L" quit";
        text(hint, fSmall.Get(), R(22, H - 40, kSide - 60, H - 16), rgb(th::text3));
        text(ver, fSmall.Get(), R(kSide - 70, H - 40, kSide - 20, H - 16), rgb(th::text3),
             DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    void titleButtons(float W) {
        const D2D1_RECT_F rMin = R(W - 92, 0, W - 46, kTop - 4), rCls = R(W - 46, 0, W, kTop - 4);
        const bool hm = hover(rMin), hc = hover(rCls);
        if (hm) fill(rMin, rgb(0xFFFFFF, 0.06f));
        if (hc) fill(rCls, rgb(0xC42B1C));
        icon(L"\xE921", fIconS.Get(), rMin, rgb(th::text2));
        icon(L"\xE8BB", fIconS.Get(), rCls, rgb(hc ? 0xFFFFFF : th::text2));
        if (button(hid("btn.min"), rMin) && hwnd.load()) ::ShowWindow(hwnd.load(), SW_MINIMIZE);
        if (button(hid("btn.close"), rCls) && hwnd.load()) hideWindow();
    }

    void restartBanner(float cx, float cw, float y) {
        const D2D1_RECT_F r = R(cx, y, cx + cw, y + 50);
        fillRR(r, 10, rgb(th::warn, 0.10f));
        strokeRR(r, 10, rgb(th::warn, 0.35f));
        icon(L"\xE7BA", fIcon.Get(), R(cx + 12, y, cx + 44, y + 50), rgb(th::warn));
        text(L"Some changes take effect after a restart.", fBodyB.Get(), R(cx + 48, y, cx + cw - 200, y + 50),
             rgb(th::text));
        const D2D1_RECT_F b = R(cx + cw - 182, y + 9, cx + cw - 10, y + 41);
        const bool h = hover(b);
        fillRR(b, 8, rgb(th::warn, h ? 1.f : 0.88f));
        icon(L"\xE72C", fIconS.Get(), R(b.left + 8, b.top, b.left + 30, b.bottom), rgb(0x1A1300));
        text(L"Restart now", fSmallB.Get(), R(b.left + 28, b.top, b.right - 8, b.bottom), rgb(0x1A1300),
             DWRITE_TEXT_ALIGNMENT_CENTER);
        if (button(hid("btn.restart"), b)) sh->restartReq.store(true);
    }

    void footer(float W, float H, double now) {
        const float y = H - kFoot;
        fill(R(kSide, y, W, H), rgb(th::bg));
        line(kSide, y + 0.5f, W, y + 0.5f, rgb(th::border));
        const std::string err = st->lastError();
        const std::size_t n = st->overrideCount();
        if (!err.empty()) {
            icon(L"\xE783", fIconS.Get(), R(kSide + 20, y, kSide + 40, H), rgb(th::bad));
            text(widen("Save failed: " + err), fSmall.Get(), R(kSide + 44, y, W - 300, H), rgb(th::bad));
        } else {
            icon(L"\xE73E", fIconS.Get(), R(kSide + 20, y, kSide + 40, H), rgb(th::ok));
            wchar_t b[160];
            std::swprintf(b, 160, L"Changes are saved automatically  ·  %hs  ·  %zu custom settings", st->userPath().c_str(),
                          n);
            text(b, fSmall.Get(), R(kSide + 44, y, W - 300, H), rgb(th::text3));
        }
        if (n > 0) {
            const bool armed = now < resetArmUntil;
            const std::wstring s = armed ? L"Sure? Click again" : L"Reset all to defaults";
            const float w = textW(s, fSmallB.Get()) + 20;
            const D2D1_RECT_F b = R(W - 24 - w, y + 7, W - 24, H - 7);
            const bool h = hover(b);
            if (h || armed) fillRR(b, 6, rgb(armed ? th::bad : 0xFFFFFF, armed ? 0.18f : 0.06f));
            text(s, fSmallB.Get(), b, rgb(armed ? th::bad : th::text2), DWRITE_TEXT_ALIGNMENT_CENTER);
            if (button(hid("btn.resetall"), b)) {
                if (armed) {
                    st->resetAll();
                    resetArmUntil = 0;
                    applyTopmost();
                    // live values also return to the base (distance / hold time)
                    sh->maxDistance.store(st->getNum("trigger.max_distance", -1.0));
                    sh->holdMs.store(st->getNum("timing.hold_ms", 80.0));
                    sh->liveVersion.fetch_add(1);
                } else {
                    resetArmUntil = now + 3000;
                }
            }
            if (armed) animating = true;
        }
    }

    void frame(float W, float H, double now) {
        hot = 0;
        focusHit = false;
        searchHit = false;
        stc = sh->status(&lastSeq);
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        rt->Clear(rgb(th::bg));

        handleCapture();

        const auto& ps = pages();
        const PageDef& pg = ps[static_cast<std::size_t>(page)];
        const float cx = kSide + 40, cw = W - kSide - 80;
        float vTop = kTop;
        const bool restart = st->restartPending();
        if (restart) vTop += 62;
        const float vBot = H - kFoot;

        // scrolling
        float& sc = scroll[page];
        float& scT = scrollT[page];
        if (wheel != 0 && inR(R(kSide, vTop, W, vBot), mx, my)) scT -= wheel * 90.f;
        scT = std::clamp(scT, 0.f, maxScroll);
        sc += (scT - sc) * (1.f - std::exp(-18.f * dt));
        if (std::fabs(scT - sc) > 0.3f) {
            animating = true;
        } else {
            sc = scT;
        }

        clip = R(kSide, vTop, W, vBot);
        clipOn = true;
        rt->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        float y = vTop + 6 - sc;
        const float y0 = y;
        switch (pg.kind) {
            case PageKind::Home: pageHome(pg, cx, cw, y); break;
            case PageKind::Cards:
                pageHeader(pg, cx, cw, y);
                for (const auto& c : pg.cards) card(c, cx, cw, y);
                break;
            case PageKind::All: pageAll(pg, cx, cw, y); break;
        }
        const float contentH = (y - y0) + 16;
        maxScroll = std::max(0.f, contentH - (vBot - vTop));
        // scrollbar
        if (maxScroll > 0.5f) {
            const float viewH = vBot - vTop;
            const float bh = std::max(40.f, viewH * viewH / contentH);
            const float by = vTop + (viewH - bh) * (sc / maxScroll);
            const D2D1_RECT_F bar = R(W - 12, by + 4, W - 6, by + bh - 4);
            const D2D1_RECT_F barHit = R(W - 16, vTop, W, vBot);
            const bool bhv = hover(barHit);
            if (bhv && pressed) {
                dragBar = true;
                dragBarOff = (my >= by && my <= by + bh) ? my - by : bh / 2;
            }
            if (dragBar && mdown) {
                const float t = std::clamp((my - dragBarOff - vTop) / std::max(1.f, viewH - bh), 0.f, 1.f);
                scT = sc = t * maxScroll;
            }
            fillRR(bar, 3, rgb(0xFFFFFF, bhv || dragBar ? 0.28f : 0.13f));
        }
        rt->PopAxisAlignedClip();
        clipOn = false;

        if (restart) restartBanner(cx, cw, kTop + 4);
        sidebar(H);
        titleButtons(W);
        footer(W, H, now);

        if (pressed && focus != 0 && !focusHit) commitEdit();
        if (pressed && searchFocus && !searchHit && page == static_cast<int>(ps.size()) - 1) searchFocus = false;
        if (pressed && capture != 0 && active != capture) {
            capture = 0;
            capFlag.store(false);
        }
        // keyboard: text input
        if (focus != 0) {
            for (const wchar_t c : chars) {
                if ((c >= L'0' && c <= L'9') || c == L'.' || c == L',' || c == L'-' || c == L'x' || c == L'X' ||
                    (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F')) {
                    if (editBuf.size() < 16) editBuf += c;
                }
            }
            for (const int k : keys) {
                if (k == VK_BACK && !editBuf.empty()) editBuf.pop_back();
                if (k == VK_RETURN) commitEdit();
                if (k == VK_ESCAPE) {
                    focus = 0;
                    editBuf.clear();
                }
                if (focus == 0) break;
            }
        } else if (searchFocus && page == static_cast<int>(ps.size()) - 1) {
            for (const wchar_t c : chars) {
                if (c >= 32 && c != 127 && search.size() < 48) search += c;
            }
            for (const int k : keys) {
                if (k == VK_BACK && !search.empty()) search.pop_back();
                if (k == VK_ESCAPE) {
                    if (search.empty()) {
                        searchFocus = false;
                    } else {
                        search.clear();
                    }
                }
                if (k == VK_RETURN) searchFocus = false;
            }
            if (!chars.empty() || !keys.empty()) scrollT[page] = 0;
        }

        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            hrt.Reset();
            rt = nullptr;
        }
        // end of frame
        if (released) {
            active = 0;
            dragBar = false;
        }
        if (!mdown) dragBar = false;
        pressed = released = rpressed = false;
        wheel = 0;
        chars.clear();
        keys.clear();
        ctrlF = false;
    }

    // ---------------------------------------------------------------- window
    void applyTopmost() {
        const HWND h = hwnd.load();
        if (!h) return;
        const bool t = st->getBool("gui.topmost", false);
        topmost = t;
        ::SetWindowPos(h, t ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    void focusGame() {
        const DWORD pid = sh->gamePid.load();
        if (pid == 0) return;
        struct C {
            DWORD pid;
            HWND out;
        } c{pid, nullptr};
        ::EnumWindows(
            [](HWND w, LPARAM l) -> BOOL {
                auto* c2 = reinterpret_cast<C*>(l);
                DWORD p = 0;
                ::GetWindowThreadProcessId(w, &p);
                if (p == c2->pid && ::IsWindowVisible(w) && ::GetWindow(w, GW_OWNER) == nullptr) {
                    c2->out = w;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&c));
        if (c.out) ::SetForegroundWindow(c.out);
    }

    void hideWindow() {
        const HWND h = hwnd.load();
        if (!h) return;
        if (focus) commitEdit();
        capture = 0;
        capFlag.store(false);
        const bool wasFg = ::GetForegroundWindow() == h;
        ::ShowWindow(h, SW_HIDE);
        if (wasFg) focusGame();
    }

    void showWindow() {
        const HWND h = hwnd.load();
        if (!h) return;
        const HWND fg = ::GetForegroundWindow();
        const DWORD me = ::GetCurrentThreadId();
        const DWORD ft = fg ? ::GetWindowThreadProcessId(fg, nullptr) : 0;
        if (ft && ft != me) ::AttachThreadInput(me, ft, TRUE);
        if (::IsIconic(h)) {
            ::ShowWindow(h, SW_RESTORE);
        } else {
            ::ShowWindow(h, SW_SHOW);
        }
        ::BringWindowToTop(h);
        ::SetForegroundWindow(h);
        if (ft && ft != me) ::AttachThreadInput(me, ft, FALSE);
        dirty = true;
    }

    bool ensureTarget() {
        const HWND h = hwnd.load();
        if (hrt) return true;
        RECT rc{};
        ::GetClientRect(h, &rc);
        const D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN), dpi, dpi);
        if (FAILED(f2d->CreateHwndRenderTarget(
                p, D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top)), &hrt)))
            return false;
        bindTarget(hrt.Get());
        return true;
    }

    void render() {
        const HWND h = hwnd.load();
        if (!h || !::IsWindowVisible(h) || ::IsIconic(h)) return;
        if (!ensureTarget()) return;
        const double now = static_cast<double>(::GetTickCount64());
        dt = std::clamp(static_cast<float>((now - lastMs) / 1000.0), 0.001f, 0.05f);
        caretT += dt;
        lastMs = now;
        animating = false;
        dirty = false;
        frame(kW, kH, now);
    }

    void setSizeForDpi() {
        const HWND h = hwnd.load();
        const int w = static_cast<int>(std::lround(kW * dpi / 96.f));
        const int hh = static_cast<int>(std::lround(kH * dpi / 96.f));
        RECT wa{};
        ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        const int x = wa.left + ((wa.right - wa.left) - w) / 2;
        const int y = wa.top + ((wa.bottom - wa.top) - hh) / 2;
        ::SetWindowPos(h, nullptr, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        Impl* self = nullptr;
        if (m == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
        }
        if (self == nullptr) return ::DefWindowProcW(h, m, w, l);
        return self->handle(h, m, w, l);
    }

    void mouseAt(LPARAM l) {
        const float s = 96.f / dpi;
        mx = static_cast<float>(static_cast<short>(LOWORD(l))) * s;
        my = static_cast<float>(static_cast<short>(HIWORD(l))) * s;
    }

    static int keyFromMsg(WPARAM w, LPARAM l) {
        int vk = static_cast<int>(w);
        const UINT sc = (static_cast<UINT>(l) >> 16) & 0xFF;
        const bool ext = (l & (1 << 24)) != 0;
        if (vk == VK_SHIFT) {
            vk = static_cast<int>(::MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX));
        } else if (vk == VK_CONTROL) {
            vk = ext ? VK_RCONTROL : VK_LCONTROL;
        } else if (vk == VK_MENU) {
            vk = ext ? VK_RMENU : VK_LMENU;
        }
        return vk;
    }

    LRESULT handle(HWND h, UINT m, WPARAM w, LPARAM l) {
        switch (m) {
            case WM_NCCALCSIZE:
                if (w) return 0;
                break;
            case WM_NCACTIVATE: return ::DefWindowProcW(h, m, w, -1);
            case WM_NCHITTEST: {
                POINT pt{static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
                ::ScreenToClient(h, &pt);
                const float s = 96.f / dpi;
                const float x = static_cast<float>(pt.x) * s, y = static_cast<float>(pt.y) * s;
                if (y < kTop - 4 && x > kSide && x < kW - 92) return HTCAPTION;
                if (y < 62 && x < kSide) return HTCAPTION;
                return HTCLIENT;
            }
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                ::BeginPaint(h, &ps);
                ::EndPaint(h, &ps);
                render();
                return 0;
            }
            case WM_SIZE:
                if (hrt) hrt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
                dirty = true;
                return 0;
            case WM_DPICHANGED: {
                dpi = static_cast<float>(HIWORD(w));
                const RECT* r = reinterpret_cast<const RECT*>(l);
                ::SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                               SWP_NOZORDER | SWP_NOACTIVATE);
                if (hrt) hrt->SetDpi(dpi, dpi);
                dirty = true;
                return 0;
            }
            case WM_MOUSEMOVE: {
                mouseAt(l);
                TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
                ::TrackMouseEvent(&t);
                render();
                return 0;
            }
            case WM_MOUSELEAVE:
                if (!mdown) mx = my = -1;
                render();
                return 0;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
                mouseAt(l);
                ::SetCapture(h);
                mdown = pressed = true;
                render();
                return 0;
            case WM_LBUTTONUP:
                mouseAt(l);
                ::ReleaseCapture();
                mdown = false;
                released = true;
                render();
                return 0;
            case WM_RBUTTONDOWN:
                mouseAt(l);
                rpressed = true;
                render();
                return 0;
            case WM_MBUTTONDOWN:
                if (capture) {
                    keys.push_back(VK_MBUTTON);
                    render();
                }
                return 0;
            case WM_XBUTTONDOWN:
                if (capture) {
                    keys.push_back(GET_XBUTTON_WPARAM(w) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2);
                    render();
                }
                return TRUE;
            case WM_MOUSEWHEEL:
                wheel += static_cast<float>(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA;
                render();
                return 0;
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                const int vk = keyFromMsg(w, l);
                if (capture) {
                    keys.push_back(vk);
                    render();
                    return 0;
                }
                if (vk == 'F' && (::GetKeyState(VK_CONTROL) & 0x8000)) {
                    page = static_cast<int>(pages().size()) - 1;
                    ctrlF = true;
                } else {
                    keys.push_back(vk);
                }
                render();
                if (m == WM_SYSKEYDOWN && vk != VK_F4) return 0;
                if (m == WM_SYSKEYDOWN) break;
                return 0;
            }
            case WM_SYSCHAR:
                if (capture) return 0;
                break;
            case WM_CHAR:
                if (w >= 32) chars += static_cast<wchar_t>(w);
                render();
                return 0;
            case WM_TIMER: {
                std::uint64_t seq = 0;
                (void)sh->status(&seq);
                const std::uint64_t sver = st->version();
                const std::uint64_t sig = (sh->botOn.load() ? 1u : 0u) | (sh->espOn.load() ? 2u : 0u) |
                                          (sh->autoDodge.load() ? 4u : 0u) | (sh->espAvail.load() ? 8u : 0u) |
                                          (sh->botReady.load() ? 16u : 0u) |
                                          (static_cast<std::uint64_t>(sh->gamePid.load()) << 8);
                if (dirty || animating || seq != lastSeq || sver != lastVer || sig != lastSig) {
                    lastVer = sver;
                    lastSig = sig;
                    render();
                }
                return 0;
            }
            case WM_SETCURSOR:
                if (LOWORD(l) == HTCLIENT) {
                    ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                    return TRUE;
                }
                break;
            case WM_CLOSE: hideWindow(); return 0;
            case WM_APP_GUI_SHOW:
                if (w) {
                    showWindow();
                } else {
                    hideWindow();
                }
                return 0;
            case WM_APP_GUI_QUIT: ::DestroyWindow(h); return 0;
            case WM_DESTROY:
                ::KillTimer(h, 1);
                hrt.Reset();
                rt = nullptr;
                ::PostQuitMessage(0);
                return 0;
            default: break;
        }
        return ::DefWindowProcW(h, m, w, l);
    }

    void threadMain() {
        using SetCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto fn = reinterpret_cast<SetCtxFn>(reinterpret_cast<void*>(
                ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))) {
            fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
        if (!initFactories()) {
            ready.store(true);
            return;
        }
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &Impl::wndProc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kGuiClass;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = nullptr;
        ::RegisterClassExW(&wc);
        topmost = st->getBool("gui.topmost", false);
        HWND h = ::CreateWindowExW(WS_EX_APPWINDOW | (topmost ? WS_EX_TOPMOST : 0), kGuiClass, L"Nbot",
                                   WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, 0, 0, 800, 600, nullptr, nullptr,
                                   wc.hInstance, this);
        if (h == nullptr) {
            ready.store(true);
            return;
        }
        hwnd.store(h);
        dpi = static_cast<float>(::GetDpiForWindow(h));
        if (dpi < 48.f) dpi = 96.f;
        const BOOL dark = TRUE;
        ::DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
        const int corner = 2;  // DWMWCP_ROUND
        ::DwmSetWindowAttribute(h, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
        const COLORREF bc = RGB(0x26, 0x2B, 0x3A);
        ::DwmSetWindowAttribute(h, 34 /*DWMWA_BORDER_COLOR*/, &bc, sizeof(bc));
        const MARGINS mg{0, 0, 0, 1};
        ::DwmExtendFrameIntoClientArea(h, &mg);
        ::SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        setSizeForDpi();
        ::SetTimer(h, 1, 16, nullptr);
        lastMs = static_cast<double>(::GetTickCount64());
        // Show without stealing focus (the bot sends no keys when the game loses focus). SetWindowPos also
        // keeps the first ShowWindow from being overridden by STARTUPINFO (hidden launch).
        if (startVisible) {
            ::SetWindowPos(h, topmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        ready.store(true);
        MSG msg;
        while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        hwnd.store(nullptr);
    }
};

// ============================================================================

Gui::Gui() : impl_(std::make_unique<Impl>()) {}
Gui::~Gui() { stop(); }

bool Gui::start(GuiShared* shared, SettingsStore* store, bool visible, const std::wstring& version) {
    impl_->sh = shared;
    impl_->st = store;
    impl_->ver = version;
    impl_->startVisible = visible;
    impl_->ready.store(false);
    impl_->thread = std::thread([this] { impl_->threadMain(); });
    while (!impl_->ready.load()) ::Sleep(1);
    return impl_->hwnd.load() != nullptr;
}

void Gui::stop() {
    if (!impl_) return;
    if (HWND h = impl_->hwnd.load()) ::PostMessageW(h, WM_APP_GUI_QUIT, 0, 0);
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool Gui::visible() const {
    const HWND h = impl_->hwnd.load();
    return h != nullptr && ::IsWindowVisible(h) && !::IsIconic(h);
}

void Gui::setVisible(bool show) {
    if (HWND h = impl_->hwnd.load()) ::PostMessageW(h, WM_APP_GUI_SHOW, show ? 1 : 0, 0);
}

void Gui::toggle() {
    const HWND h = impl_->hwnd.load();
    if (h == nullptr) return;
    // If visible but behind, bring to front first; if already in front, hide.
    const bool front = visible() && ::GetForegroundWindow() == h;
    setVisible(!front);
}

bool Gui::capturing() const { return impl_->capFlag.load(); }

bool Gui::renderTest(GuiShared* shared, SettingsStore* store, const std::wstring& dir, float scale, std::string& err) {
    const HRESULT ci = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)ci;
    Impl im;
    im.sh = shared;
    im.st = store;
    im.ver = L"v8.63";
    im.test = true;
    if (!im.initFactories()) {
        err = "D2D / DWrite factory unavailable";
        return false;
    }
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        err = "WIC unavailable";
        return false;
    }
    const UINT pw = static_cast<UINT>(kW * scale), ph = static_cast<UINT>(kH * scale);
    static const char* names[] = {"overview", "attack", "movement", "defense", "human", "esp", "keys", "all"};
    const int n = static_cast<int>(pages().size());
    // Extra frames: search filter and a focused edit box
    // 0..n-1: pages (top), n: search, n+1..: bottom of the card pages
    for (int i = 0; i < n + 1 + (n - 2); ++i) {
        ComPtr<IWICBitmap> bmp;
        if (FAILED(wic->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) {
            err = "WIC bitmap";
            return false;
        }
        ComPtr<ID2D1RenderTarget> wrt;
        const D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.f * scale, 96.f * scale);
        if (FAILED(im.f2d->CreateWicBitmapRenderTarget(bmp.Get(), p, &wrt))) {
            err = "WIC render target";
            return false;
        }
        wrt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        im.bindTarget(wrt.Get());
        const bool bottom = i > n;
        im.page = bottom ? (i - n) : std::min(i, n - 1);
        im.search = (i == n) ? L"dash" : L"";
        for (auto& v : im.scroll) v = 0;
        for (auto& v : im.scrollT) v = 0;
        im.mx = im.my = -1;
        im.dt = 1.f;
        im.anim.clear();
        // two frames: the first settles animation values, the second knows maxScroll
        im.frame(kW, kH, 0);
        if (bottom) im.scroll[im.page] = im.scrollT[im.page] = im.maxScroll;
        im.bindTarget(wrt.Get());
        im.frame(kW, kH, 0);
        std::string nm = (i < n) ? std::string(names[i < 8 ? i : 7])
                         : (i == n) ? std::string("all_search")
                                    : std::string(names[im.page < 8 ? im.page : 7]) + "_bottom";
        wchar_t path[MAX_PATH];
        std::swprintf(path, MAX_PATH, L"%s\\gui_%d_%hs.png", dir.c_str(), i, nm.c_str());
        ComPtr<IWICStream> s;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fr;
        if (FAILED(wic->CreateStream(&s)) || FAILED(s->InitializeFromFilename(path, GENERIC_WRITE)) ||
            FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
            FAILED(enc->Initialize(s.Get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&fr, nullptr)) ||
            FAILED(fr->Initialize(nullptr))) {
            err = "PNG write failed: " + narrow(path);
            return false;
        }
        fr->SetSize(pw, ph);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
        fr->SetPixelFormat(&fmt);
        fr->WriteSource(bmp.Get(), nullptr);
        fr->Commit();
        enc->Commit();
        im.rt = nullptr;
        im.br.Reset();
        im.grad.Reset();
    }
    return true;
}
