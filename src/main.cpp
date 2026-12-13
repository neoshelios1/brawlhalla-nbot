#include <windows.h>
#include <mmsystem.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <vector>

#include "As3Input.hpp"
#include "Config.hpp"
#include "Detector.hpp"
#include "DirectionGuard.hpp"
#include "DodgeController.hpp"
#include "MatchTracker.hpp"
#include "Bot.hpp"
#include "BotInput.hpp"
#include "Input.hpp"
#include "Log.hpp"
#include "MemoryAttackDetector.hpp"
#include "EntityAttackDetector.hpp"
#include "GamepadInput.hpp"
#include "InputForwarder.hpp"
#include "NativeKeyboard.hpp"
#include "Gui.hpp"
#include "Settings.hpp"
#include "Visual.hpp"
#include "Esp.hpp"
#include "Recorder.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include "EntityScan.hpp"
#include "Probe.hpp"
#include "Process.hpp"
#include "Strings.hpp"

namespace {

volatile bool g_quit = false;

BOOL WINAPI consoleHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_quit = true;
        return TRUE;
    }
    return FALSE;
}

struct Args {
    std::vector<std::string> positional;
    std::unordered_map<std::string, std::string> flags;  // --key=value or --key

    bool hasFlag(const std::string& k) const { return flags.count(k) != 0; }

    std::optional<std::string> flag(const std::string& k) const {
        const auto it = flags.find(k);
        if (it == flags.end() || it->second.empty()) return std::nullopt;
        return it->second;
    }
};

Args parseArgs(int argc, wchar_t** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = strs::narrow(argv[i]);
        if (s.rfind("--", 0) == 0) {
            const auto eq = s.find('=');
            if (eq == std::string::npos) {
                a.flags[s.substr(2)] = "";
            } else {
                a.flags[s.substr(2, eq - 2)] = s.substr(eq + 1);
            }
        } else {
            a.positional.push_back(s);
        }
    }
    return a;
}

std::optional<std::uint64_t> parseU64(const std::string& s) {
    try {
        std::size_t pos = 0;
        const unsigned long long v = std::stoull(s, &pos, 0);
        if (pos != s.size()) return std::nullopt;
        return static_cast<std::uint64_t>(v);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<double> parseF64(const std::string& s) {
    try {
        std::size_t pos = 0;
        const double v = std::stod(s, &pos);
        if (pos != s.size()) return std::nullopt;
        return v;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<std::vector<std::uint64_t>> parseU64List(const std::string& s) {
    std::vector<std::uint64_t> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (item.empty()) continue;
        const auto v = parseU64(item);
        if (!v) return std::nullopt;
        out.push_back(*v);
    }
    if (out.empty()) return std::nullopt;
    return out;
}

void printUsage() {
    std::printf(
        "\nBrawlhalla Nbot\n"
        "\n"
        "Auto-dodge:\n"
        "  nbot.exe [--config=nbot.cfg]\n"
        "      F8 on/off, F9 exit. If memory.* is UNSET no key is sent.\n"
        "\n"
        "Calibration (read-only, sends no keys):\n"
        "  nbot.exe probe modules\n"
        "      Lists loaded modules with base+size -> memory.module, memory.module_size\n"
        "  nbot.exe probe dump <address> [--len=256]\n"
        "      Decode the area around an address as i32/f32/f64/ptr -> memory.off_state, off_pos_x/y\n"
        "  nbot.exe probe watch <address> [--type=i32] [--hz=500] [--sec=60]\n"
        "      Log changes with timestamps -> memory.attack_states\n"
        "      F7 = MARK line, F9 = finish\n"
        "  nbot.exe probe entity [--max=32] [--air=Adobe AIR.dll]\n"
        "  nbot.exe probe possan [--move=4] [--still=3] [--lo=2] [--hi=12000]\n"
        "      Online position scanner: first walk RIGHT, then STOP. Finds the X slot\n"
        "      Finds verified Entity objects (AVM2 vptr + vector + smash cookie)\n""  nbot.exe probe entwatch [--sec=60] [--hz=250]\n""      Logs Entity state_id changes -> memory.attack_states\n"
        "  nbot.exe probe chain <static_rva> <off,off,...> [--module=NAME]\n"
        "      Resolve and verify the chain step by step -> memory.chain_opponent / chain_self\n"
        "\n"
        "Common: --process=GAME.exe (instead of config process.name), --config=PATH\n"
        "Type names: i32 u32 f32 f64 ptr   (AS3 Number = f64, AS3 int = i32)\n\n");
}

std::string vkLabel(std::uint32_t vk) {
    char buf[32];
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        std::snprintf(buf, sizeof(buf), "%c", static_cast<char>(vk));
        return buf;
    }
    switch (vk) {
        case VK_LEFT: return "LEFT";
        case VK_RIGHT: return "RIGHT";
        case VK_UP: return "UP";
        case VK_DOWN: return "DOWN";
        case VK_SPACE: return "SPACE";
        case VK_RETURN: return "ENTER";
        case VK_ESCAPE: return "ESC";
        case VK_TAB: return "TAB";
        case VK_SHIFT: return "SHIFT";
        case VK_CONTROL: return "CTRL";
        case VK_MENU: return "ALT";
        default: break;
    }
    std::snprintf(buf, sizeof(buf), "vk%02X", vk);
    return buf;
}

// probe mk      : show the MultiKeyboard.dll keyboard objects and mapping tables.
//                 --sec=N logs changes in the masks for N seconds (read-only).
// probe mkpress : press dodge --count times by writing to memory (WRITES, throws a dodge in the game).
int runNativeProbe(const Process& proc, const Config& cfg, const Args& args, bool doPress) {
    NativeKeyboard nk;
    std::string err;
    if (!nk.configure(cfg, err) || !nk.attach(proc, err)) {
        LOGE("%s", err.c_str());
        return 1;
    }
    LOGI("MultiKeyboard.dll base=0x%llX, PE signature matches the config",
         static_cast<unsigned long long>(nk.moduleBase()));
    if (!nk.refresh(err)) {
        LOGE("%s", err.c_str());
        return 1;
    }
    LOGI("focus lost flag = %d", nk.focusLost() ? 1 : 0);
    int idx = 0;
    for (const auto& d : nk.devices()) {
        LOGI("[%d] hDevice=0x%llX object=0x%llX active=%d pick=%d down=0x%08X pressed=0x%08X "
             "alt=0x%08X | map=%zu alt=%zu | dodge(vk 0x%02X) mask=0x%X alt=0x%X",
             idx++, static_cast<unsigned long long>(d.hDevice),
             static_cast<unsigned long long>(d.object), d.active ? 1 : 0, d.pickMode ? 1 : 0,
             d.down, d.pressed, d.alt, d.map.size(), d.altMap.size(), nk.dodgeVk(),
             nk.maskFor(d, false), nk.maskFor(d, true));
        for (int pass = 0; pass < 2; ++pass) {
            const auto& m = pass == 0 ? d.map : d.altMap;
            if (m.empty()) continue;
            std::string line;
            for (const auto& e : m) {
                char b[48];
                std::snprintf(b, sizeof(b), " %s=0x%X", vkLabel(e.vk).c_str(), e.mask);
                line += b;
            }
            LOGI("    %s:%s", pass == 0 ? "map" : "alt ", line.c_str());
        }
    }

    if (doPress) {
        int count = 3;
        double hold = 80.0, gap = 1500.0;
        if (const auto v = args.flag("count")) {
            if (const auto p = parseU64(*v)) count = static_cast<int>(*p);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p = parseF64(*v)) hold = *p;
        }
        if (const auto v = args.flag("gap")) {
            if (const auto p = parseF64(*v)) gap = *p;
        }
        for (int i = 0; i < count && !g_quit; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(gap)));
            if (!input::isForeground(proc.pid())) {
                LOGW("#%d skipped: game is not in the foreground", i + 1);
                continue;
            }
            const double t0 = lg::elapsed_ms();
            const bool ok = nk.press();
            std::uint32_t dn = 0, pr = 0, al = 0;
            std::string seen;
            for (const auto& d : nk.devices()) {
                if (!d.active) continue;
                nk.readMasks(d.object, dn, pr, al);
                char b[96];
                std::snprintf(b, sizeof(b), " [object ..%04llX down=0x%X pressed=0x%X]",
                              static_cast<unsigned long long>(d.object & 0xFFFF), dn, pr);
                seen += b;
            }
            LOGI("#%d PRESS %s%s%s", i + 1, ok ? "ok" : "ERROR: ", ok ? "" : nk.lastError().c_str(),
                 seen.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(hold)));
            nk.release();
            LOGI("#%d RELEASE (%.1f ms held)", i + 1, lg::elapsed_ms() - t0);
        }
        return 0;
    }

    double sec = 0.0;
    if (const auto v = args.flag("sec")) {
        if (const auto p = parseF64(*v)) sec = *p;
    }
    if (sec <= 0.0) return 0;
    struct Last {
        std::uint32_t down = 0, alt = 0;
    };
    std::vector<Last> last(nk.devices().size());
    for (std::size_t i = 0; i < nk.devices().size(); ++i) {
        last[i].down = nk.devices()[i].down;
        last[i].alt = nk.devices()[i].alt;
    }
    LOGI("watching for %.0f s (read-only)...", sec);
    const double end = lg::elapsed_ms() + sec * 1000.0;
    while (lg::elapsed_ms() < end && !g_quit) {
        for (std::size_t i = 0; i < nk.devices().size(); ++i) {
            std::uint32_t dn = 0, pr = 0, al = 0;
            if (!nk.readMasks(nk.devices()[i].object, dn, pr, al)) continue;
            if (dn != last[i].down || al != last[i].alt) {
                const bool kPhys = (::GetAsyncKeyState(static_cast<int>(nk.dodgeVk())) & 0x8000) != 0;
                LOGI("[%zu] down 0x%08X -> 0x%08X  alt 0x%08X -> 0x%08X  (physical dodge key=%d)",
                     i, last[i].down, dn, last[i].alt, al, kPhys ? 1 : 0);
                last[i].down = dn;
                last[i].alt = al;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 0;
}

int attachOrFail(Process& proc, const std::wstring& exeName) {
    std::string err;
    if (!proc.attachByName(exeName, err)) {
        LOGE("could not attach (%s): %s", strs::narrow(exeName).c_str(), err.c_str());
        return 1;
    }
    LOGI("attached: pid %lu, target %d-bit", proc.pid(), proc.pointerSize() * 8);
    return 0;
}

// ---------------------------------------------------------------------------
// Calibration mode
// ---------------------------------------------------------------------------
// probe botdry: runs the bot WITHOUT sending keys; the fields read and the decisions are logged.
int runBotDry(Process& proc, const Config& cfg, double seconds) {
    EntityAttackDetector det(proc, cfg);
    MatchTracker match(proc, cfg);
    bot::Controller ctl(proc, cfg);
    if (!ctl.configured()) {
        LOGE("bot settings missing: %s", ctl.keyNote().c_str());
        return 1;
    }
    ctl.setDry(true);
    ctl.setOn(true, lg::elapsed_ms());
    const double t0 = lg::elapsed_ms();
    while (lg::elapsed_ms() - t0 < seconds * 1000.0) {
        const double t = lg::elapsed_ms();
        det.poll(t);
        match.update(t, det.localEntity(), det.opponents());
        ctl.update(t, &det, match, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ctl.setOn(false, lg::elapsed_ms());
    return 0;
}

int runProbe(const Args& args, const Config& cfg) {
    if (args.positional.size() < 2) {
        printUsage();
        return 1;
    }
    const std::string sub = args.positional[1];

    std::string procName = args.flag("process").value_or(cfg.str("process.name").value_or(""));
    if (procName.empty()) {
        LOGE("target process unknown: pass --process=GAME.exe or fill in process.name in the config");
        return 1;
    }

    Process proc;
    if (attachOrFail(proc, strs::widen(procName)) != 0) return 1;

    if (sub == "padcheck") {
        return probe::runPadCheck();
    }

    if (sub == "padhold") {
        double sec7 = 600.0;
        if (const auto v = args.flag("sec")) {
            if (const auto p7 = parseF64(*v)) sec7 = *p7;
        }
        const std::string press7 = args.flag("press").value_or("");
        double every7 = 2000.0;
        if (const auto v = args.flag("every")) {
            if (const auto p7 = parseF64(*v)) every7 = *p7;
        }
        return probe::runPadHold(sec7, press7, every7);
    }

    if (sub == "key") {
        std::uint16_t vk = 0xA0;
        double hold = 60.0, gap = 1500.0;
        int count = 3;
        bool useScancode = true;
        if (const auto v = args.flag("vk")) {
            if (const auto p2 = parseU64(*v)) vk = static_cast<std::uint16_t>(*p2);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p2 = parseF64(*v)) hold = *p2;
        }
        if (const auto v = args.flag("gap")) {
            if (const auto p2 = parseF64(*v)) gap = *p2;
        }
        if (const auto v = args.flag("count")) {
            if (const auto p2 = parseU64(*v)) count = static_cast<int>(*p2);
        }
        if (const auto v = args.flag("mode")) useScancode = (*v != "vk");
        return probe::runKeyTest(proc, vk, hold, count, gap, useScancode);
    }

    if (sub == "mk" || sub == "mkpress") {
        return runNativeProbe(proc, cfg, args, sub == "mkpress");
    }

    if (sub == "modules") {
        return probe::runModules(proc);
    }

    if (sub == "dump") {
        if (args.positional.size() < 3) {
            LOGE("usage: probe dump <address> [--len=256]");
            return 1;
        }
        const auto addr = parseU64(args.positional[2]);
        if (!addr) {
            LOGE("could not parse address: %s (0x... expected)", args.positional[2].c_str());
            return 1;
        }
        std::size_t len = 256;
        if (const auto l = args.flag("len")) {
            const auto v = parseU64(*l);
            if (!v) {
                LOGE("could not parse --len: %s", l->c_str());
                return 1;
            }
            len = static_cast<std::size_t>(*v);
        }
        return probe::runDump(proc, static_cast<std::uintptr_t>(*addr), len);
    }

    if (sub == "watch") {
        if (args.positional.size() < 3) {
            LOGE("usage: probe watch <address> [--type=i32] [--hz=500] [--sec=60]");
            return 1;
        }
        const auto addr = parseU64(args.positional[2]);
        if (!addr) {
            LOGE("could not parse address: %s", args.positional[2].c_str());
            return 1;
        }
        probe::ValueType type = probe::ValueType::I32;
        if (const auto t = args.flag("type")) {
            const auto parsed = probe::parseType(*t);
            if (!parsed) {
                LOGE("could not parse type: %s (i32 u32 f32 f64 ptr)", t->c_str());
                return 1;
            }
            type = *parsed;
        }
        double hz = 500.0;
        if (const auto h = args.flag("hz")) {
            const auto v = parseF64(*h);
            if (!v) {
                LOGE("could not parse --hz: %s", h->c_str());
                return 1;
            }
            hz = *v;
        }
        double sec = 60.0;
        if (const auto s = args.flag("sec")) {
            const auto v = parseF64(*s);
            if (!v) {
                LOGE("could not parse --sec: %s", s->c_str());
                return 1;
            }
            sec = *v;
        }
        return probe::runWatch(proc, static_cast<std::uintptr_t>(*addr), type, hz, sec);
    }

    if (sub == "inputwatch") {
        double sec = 60.0;
        std::size_t off = 0x388;
        if (const auto v = args.flag("sec")) {
            if (const auto p = parseF64(*v)) sec = *p;
        }
        if (const auto v = args.flag("off")) {
            if (const auto p = parseU64(*v)) off = static_cast<std::size_t>(*p);
        }
        return entscan::runInputWatch(
            proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")), sec, off);
    }

    if (sub == "botdry") {
        double sec = 10.0;
        if (const auto v = args.flag("sec")) {
            if (const auto p = parseF64(*v)) sec = *p;
        }
        return runBotDry(proc, cfg, sec);
    }

    if (sub == "matchstate") {
        double sec = 3.0;
        if (const auto v = args.flag("sec")) {
            if (const auto p = parseF64(*v)) sec = *p;
        }
        return runMatchStateProbe(proc, cfg, strs::widen(args.flag("air").value_or("Adobe AIR.dll")), sec);
    }

    if (sub == "attackwatch") {
        double sec = 180.0;
        if (const auto v = args.flag("sec")) {
            if (const auto p = parseF64(*v)) sec = *p;
        }
        return entscan::runAttackWatch(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")), sec,
                                       args.flag("trace").value_or("attackwatch_iz.txt"));
    }

    if (sub == "dodgewatch") {
        double passive = 150.0;
        int phys = 10;
        int vk = static_cast<int>(cfg.i64Or("input.dodge_vk", 0));
        if (const auto v = args.flag("passive")) {
            if (const auto p = parseF64(*v)) passive = *p;
        }
        if (const auto v = args.flag("phys")) {
            if (const auto p = parseU64(*v)) phys = static_cast<int>(*p);
        }
        if (const auto v = args.flag("vk")) {
            if (const auto p = parseU64(*v)) vk = static_cast<int>(*p);
        }
        if (vk == 0) {
            LOGE("input.dodge_vk must be set in the config");
            return 1;
        }
        return entscan::runDodgeWatch(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")), vk,
                                      passive, phys, !args.hasFlag("noinj"),
                                      args.flag("trace").value_or("dodgewatch_iz.txt"));
    }

    if (sub == "kbtrace") {
        double passive = 120.0, hold = 80.0, gap = 1800.0;
        int count = 10;
        int vk = static_cast<int>(cfg.i64Or("input.dodge_vk", 0));
        std::size_t v3j = 0x3C;  // _-02v._-v3J: derived from the slot order, the reference stage verifies it
        if (const auto v = args.flag("passive")) {
            if (const auto p = parseF64(*v)) passive = *p;
        }
        if (const auto v = args.flag("count")) {
            if (const auto p = parseU64(*v)) count = static_cast<int>(*p);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p = parseF64(*v)) hold = *p;
        }
        if (const auto v = args.flag("gap")) {
            if (const auto p = parseF64(*v)) gap = *p;
        }
        if (const auto v = args.flag("vk")) {
            if (const auto p = parseU64(*v)) vk = static_cast<int>(*p);
        }
        if (const auto v = args.flag("v3j")) {
            if (const auto p = parseU64(*v)) v3j = static_cast<std::size_t>(*p);
        }
        const auto mask = cfg.u64("as3.dodge_mask");
        if (vk == 0 || !mask) {
            LOGE("input.dodge_vk and as3.dodge_mask must be set in the config");
            return 1;
        }
        const bool sc = args.flag("mode").value_or("scancode") != "vk";
        return entscan::runKbTrace(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")),
                                   cfg.str("as3.calib_file").value_or("as3_calib.cfg"), vk,
                                   static_cast<std::uint32_t>(*mask), passive, count, hold, gap, sc,
                                   v3j,
                                   static_cast<std::size_t>(
                                       cfg.u64("memory.off_dodge_active").value_or(0x58)));
    }

    if (sub == "as3poke") {
        int count = 3;
        double hold = 80.0, watch = 400.0;
        if (const auto v = args.flag("count")) {
            if (const auto p = parseU64(*v)) count = static_cast<int>(*p);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p = parseF64(*v)) hold = *p;
        }
        if (const auto v = args.flag("watch")) {
            if (const auto p = parseF64(*v)) watch = *p;
        }
        return entscan::runAs3Poke(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")),
                                   cfg.str("as3.calib_file").value_or("as3_calib.cfg"), count, hold,
                                   watch, !args.flag("nopressed"));
    }

    if (sub == "as3map") {
        double sec = 120.0, hold = 80.0;
        int test = 0;
        int vk = static_cast<int>(cfg.i64Or("input.dodge_vk", 0));
        if (const auto v = args.flag("sec")) {
            if (const auto p = parseF64(*v)) sec = *p;
        }
        if (const auto v = args.flag("vk")) {
            if (const auto p = parseU64(*v)) vk = static_cast<int>(*p);
        }
        if (const auto v = args.flag("test")) {
            if (const auto p = parseU64(*v)) test = static_cast<int>(*p);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p = parseF64(*v)) hold = *p;
        }
        const auto mask = cfg.u64("as3.dodge_mask");
        const auto marker = cfg.u64("memory.off_dodge_active");
        if (vk == 0 || !mask) {
            LOGE("input.dodge_vk and as3.dodge_mask must be set in the config");
            return 1;
        }
        std::string writePath = cfg.str("as3.calib_file").value_or("as3_calib.cfg");
        if (args.flag("nowrite")) writePath.clear();
        return entscan::runAs3Map(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")),
                                  sec, vk, static_cast<std::uint32_t>(*mask), writePath, test,
                                  static_cast<std::size_t>(marker.value_or(0x58)), hold);
    }

    if (sub == "injtest") {
        std::uint16_t vk = 0x43;
        double hold = 80.0, gap = 1500.0;
        int count = 6;
        std::size_t off = 0x2B8;
        if (const auto v = args.flag("vk")) {
            if (const auto p = parseU64(*v)) vk = static_cast<std::uint16_t>(*p);
        }
        if (const auto v = args.flag("hold")) {
            if (const auto p = parseF64(*v)) hold = *p;
        }
        if (const auto v = args.flag("gap")) {
            if (const auto p = parseF64(*v)) gap = *p;
        }
        if (const auto v = args.flag("count")) {
            if (const auto p = parseU64(*v)) count = static_cast<int>(*p);
        }
        if (const auto v = args.flag("off")) {
            if (const auto p = parseU64(*v)) off = static_cast<std::size_t>(*p);
        }
        const bool sc = args.flag("mode").value_or("scancode") != "vk";
        return entscan::runInjTest(proc, strs::widen(args.flag("air").value_or("Adobe AIR.dll")),
                                   vk, hold, count, gap, off, sc);
    }

    if (sub == "entity" || sub == "entwatch" || sub == "entdiff" || sub == "entregs" ||
        sub == "entfind" || sub == "dodgefind" || sub == "powerfind" || sub == "dodgetest" ||
        sub == "padsweep" || sub == "possan" || sub == "poswatch" || sub == "posonline" ||
        sub == "vecwatch" || sub == "poscorr" || sub == "posbridge" || sub == "poshunt" ||
        sub == "posmap" || sub == "pospath") {
        const std::wstring airModule =
            strs::widen(args.flag("air").value_or("Adobe AIR.dll"));
        if (sub == "powerfind") {
            double sec = 30.0, hz = 100.0;
            if (const auto v = args.flag("sec")) {
                if (const auto p2 = parseF64(*v)) sec = *p2;
            }
            if (const auto v = args.flag("hz")) {
                if (const auto p2 = parseF64(*v)) hz = *p2;
            }
            return entscan::runPowerFind(proc, airModule, sec, hz);
        }
        if (sub == "dodgefind") {
            double sec = 20.0, hz = 200.0;
            if (const auto v = args.flag("sec")) {
                if (const auto p2 = parseF64(*v)) sec = *p2;
            }
            if (const auto v = args.flag("hz")) {
                if (const auto p2 = parseF64(*v)) hz = *p2;
            }
            return entscan::runDodgeFind(proc, airModule, sec, hz);
        }
        if (sub == "possan") {
            double moveSec = 4.0, stillSec = 3.0, lo = 2.0, hi = 12000.0;
            if (const auto v = args.flag("move")) {
                if (const auto p = parseF64(*v)) moveSec = *p;
            }
            if (const auto v = args.flag("still")) {
                if (const auto p = parseF64(*v)) stillSec = *p;
            }
            if (const auto v = args.flag("lo")) {
                if (const auto p = parseF64(*v)) lo = *p;
            }
            if (const auto v = args.flag("hi")) {
                if (const auto p = parseF64(*v)) hi = *p;
            }
            return entscan::runPosScan(proc, airModule, moveSec, stillSec, lo, hi);
        }
        if (sub == "poswatch") {
            double watchSec = 8.0, lo = 2.0, hi = 12000.0;
            if (const auto v = args.flag("sec")) {
                if (const auto p = parseF64(*v)) watchSec = *p;
            }
            if (const auto v = args.flag("lo")) {
                if (const auto p = parseF64(*v)) lo = *p;
            }
            if (const auto v = args.flag("hi")) {
                if (const auto p = parseF64(*v)) hi = *p;
            }
            return entscan::runPosWatch(proc, airModule, watchSec, lo, hi);
        }
        if (sub == "posonline") {
            double watchSec = 6.0;
            std::size_t entOff = 0x780, posOff = 0x1568;
            if (const auto v = args.flag("sec")) {
                if (const auto p = parseF64(*v)) watchSec = *p;
            }
            if (const auto v = args.flag("entoff")) {
                entOff = static_cast<std::size_t>(std::strtoull(v->c_str(), nullptr, 0));
            }
            if (const auto v = args.flag("posoff")) {
                posOff = static_cast<std::size_t>(std::strtoull(v->c_str(), nullptr, 0));
            }
            return entscan::runPosOnline(proc, airModule, watchSec, entOff, posOff);
        }
        if (sub == "vecwatch") {
            double watchSec = 6.0;
            std::uint32_t wantLen = 32;
            if (const auto v = args.flag("sec")) {
                if (const auto p = parseF64(*v)) watchSec = *p;
            }
            if (const auto v = args.flag("len")) {
                wantLen = static_cast<std::uint32_t>(std::strtoul(v->c_str(), nullptr, 0));
            }
            return entscan::runVecWatch(proc, airModule, watchSec, wantLen);
        }
        if (sub == "pospath") {
            std::size_t objOff = 0xB8, xOff = 0x40, yOff = 0x38;
            double lo = 5.0, hi = 20000.0;
            int liveSec = 5;
            auto hx = [&](const char* name, std::size_t& dst) {
                if (const auto v = args.flag(name))
                    dst = static_cast<std::size_t>(std::strtoull(v->c_str(), nullptr, 0));
            };
            hx("objoff", objOff);
            hx("xoff", xOff);
            hx("yoff", yOff);
            if (const auto v = args.flag("lo")) {
                if (const auto p = parseF64(*v)) lo = *p;
            }
            if (const auto v = args.flag("hi")) {
                if (const auto p = parseF64(*v)) hi = *p;
            }
            if (const auto v = args.flag("live")) {
                if (const auto p = parseU64(*v)) liveSec = static_cast<int>(*p);
            }
            const std::wstring solPath = cfg.str("input.keybinds_file")
                                             ? strs::widen(*cfg.str("input.keybinds_file"))
                                             : keybinds::defaultPath();
            const bot::KeyMap km = bot::loadKeyMap(cfg, solPath);
            return entscan::runPosPath(proc, airModule, objOff, xOff, yOff, km.of(bot::Act::Left),
                                       km.of(bot::Act::Right), lo, hi, liveSec);
        }
        if (sub == "posmap") {
            std::uintptr_t addr = 0;
            double moveMs = 400.0;
            if (const auto v = args.flag("addr"))
                addr = static_cast<std::uintptr_t>(std::strtoull(v->c_str(), nullptr, 0));
            if (const auto v = args.flag("move")) {
                if (const auto p = parseF64(*v)) moveMs = *p;
            }
            const std::wstring solPath = cfg.str("input.keybinds_file")
                                             ? strs::widen(*cfg.str("input.keybinds_file"))
                                             : keybinds::defaultPath();
            const bot::KeyMap km = bot::loadKeyMap(cfg, solPath);
            return entscan::runPosMap(proc, airModule, addr, km.of(bot::Act::Left),
                                      km.of(bot::Act::Right), km.of(bot::Act::Up), moveMs, 0);
        }
        if (sub == "poshunt") {
            double lo = 50.0, hi = 20000.0, moveMs = 420.0;
            int passes = 4;
            if (const auto v = args.flag("lo")) {
                if (const auto p = parseF64(*v)) lo = *p;
            }
            if (const auto v = args.flag("hi")) {
                if (const auto p = parseF64(*v)) hi = *p;
            }
            if (const auto v = args.flag("move")) {
                if (const auto p = parseF64(*v)) moveMs = *p;
            }
            if (const auto v = args.flag("passes")) {
                if (const auto p = parseU64(*v)) passes = static_cast<int>(*p);
            }
            const std::wstring solPath = cfg.str("input.keybinds_file")
                                             ? strs::widen(*cfg.str("input.keybinds_file"))
                                             : keybinds::defaultPath();
            const bot::KeyMap km = bot::loadKeyMap(cfg, solPath);
            return entscan::runPosHunt(proc, airModule, lo, hi, km.of(bot::Act::Left),
                                       km.of(bot::Act::Right), km.of(bot::Act::Up), moveMs,
                                       passes);
        }
        if (sub == "posbridge") {
            int rounds = 3;
            double moveMs = 300.0, eps = 0.05;
            if (const auto v = args.flag("rounds")) {
                if (const auto p = parseU64(*v)) rounds = static_cast<int>(*p);
            }
            if (const auto v = args.flag("move")) {
                if (const auto p = parseF64(*v)) moveMs = *p;
            }
            if (const auto v = args.flag("eps")) {
                if (const auto p = parseF64(*v)) eps = *p;
            }
            const std::wstring solPath = cfg.str("input.keybinds_file")
                                             ? strs::widen(*cfg.str("input.keybinds_file"))
                                             : keybinds::defaultPath();
            const bot::KeyMap km = bot::loadKeyMap(cfg, solPath);
            return entscan::runPosBridge(proc, airModule, rounds, moveMs, km.of(bot::Act::Left),
                                         km.of(bot::Act::Right), eps);
        }
        if (sub == "poscorr") {
            double lo = 50.0, hi = 20000.0, moveMs = 250.0;
            int liveSec = 8;
            if (const auto v = args.flag("lo")) {
                if (const auto p = parseF64(*v)) lo = *p;
            }
            if (const auto v = args.flag("hi")) {
                if (const auto p = parseF64(*v)) hi = *p;
            }
            if (const auto v = args.flag("move")) {
                if (const auto p = parseF64(*v)) moveMs = *p;
            }
            if (const auto v = args.flag("live")) {
                if (const auto p = parseU64(*v)) liveSec = static_cast<int>(*p);
            }
            const std::wstring solPath = cfg.str("input.keybinds_file")
                                             ? strs::widen(*cfg.str("input.keybinds_file"))
                                             : keybinds::defaultPath();
            const bot::KeyMap km = bot::loadKeyMap(cfg, solPath);
            return entscan::runPosCorr(proc, airModule, lo, hi, km.of(bot::Act::Left),
                                       km.of(bot::Act::Right), km.of(bot::Act::Up), moveMs, liveSec);
        }
        if (sub == "entfind") {
            double sampleSec = 4.0;
            if (const auto v = args.flag("sec")) {
                if (const auto p2 = parseF64(*v)) sampleSec = *p2;
            }
            return entscan::runFindOffsets(proc, airModule, sampleSec);
        }
        if (sub == "entity") {
            std::size_t maxHits = 32;
            if (const auto m = args.flag("max")) {
                if (const auto v = parseU64(*m)) maxHits = static_cast<std::size_t>(*v);
            }
            return entscan::runScan(proc, airModule, maxHits);
        }
        if (sub == "padsweep") {
            double hold6 = 120.0, gap6 = 2500.0;
            std::int32_t wantId6 = 0;
            if (const auto v = args.flag("hold")) {
                if (const auto p6 = parseF64(*v)) hold6 = *p6;
            }
            if (const auto v = args.flag("gap")) {
                if (const auto p6 = parseF64(*v)) gap6 = *p6;
            }
            if (const auto v = args.flag("id")) {
                if (const auto p6 = parseU64(*v)) wantId6 = static_cast<std::int32_t>(*p6);
            }
            double wait6 = 0.0;
            if (const auto v = args.flag("wait")) {
                if (const auto p6 = parseF64(*v)) wait6 = *p6;
            }
            return entscan::runPadSweep(strs::widen(procName), airModule, wantId6, hold6, gap6,
                                        wait6);
        }
        if (sub == "dodgetest") {
            std::uint16_t vk = 0xA0;
            double hold = 80.0;
            int rounds = 5;
            std::int32_t wantId = 0;
            if (const auto v = args.flag("vk")) {
                if (const auto p4 = parseU64(*v)) vk = static_cast<std::uint16_t>(*p4);
            }
            if (const auto v = args.flag("hold")) {
                if (const auto p4 = parseF64(*v)) hold = *p4;
            }
            if (const auto v = args.flag("rounds")) {
                if (const auto p4 = parseU64(*v)) rounds = static_cast<int>(*p4);
            }
            if (const auto v = args.flag("id")) {
                if (const auto p4 = parseU64(*v)) wantId = static_cast<std::int32_t>(*p4);
            }
            double gap = 1500.0;
            if (const auto v = args.flag("gap")) {
                if (const auto p5 = parseF64(*v)) gap = *p5;
            }
            return entscan::runDodgeTest(proc, airModule, wantId, vk, hold, rounds, gap);
        }
        if (sub == "entregs") {
            double sec3 = 30.0, hz3 = 200.0;
            std::int32_t wantId3 = 0;
            if (const auto v = args.flag("sec")) {
                if (const auto p3 = parseF64(*v)) sec3 = *p3;
            }
            if (const auto v = args.flag("hz")) {
                if (const auto p3 = parseF64(*v)) hz3 = *p3;
            }
            if (const auto v = args.flag("id")) {
                if (const auto p3 = parseU64(*v)) wantId3 = static_cast<std::int32_t>(*p3);
            }
            return entscan::runRegs(proc, airModule, sec3, hz3, wantId3);
        }
        if (sub == "entdiff") {
            double sec2 = 40.0, hz2 = 200.0;
            std::size_t bodyBytes = 0x800;
            std::int32_t wantId = 0;
            if (const auto v = args.flag("sec")) {
                if (const auto p2 = parseF64(*v)) sec2 = *p2;
            }
            if (const auto v = args.flag("hz")) {
                if (const auto p2 = parseF64(*v)) hz2 = *p2;
            }
            if (const auto v = args.flag("bytes")) {
                if (const auto p2 = parseU64(*v)) bodyBytes = static_cast<std::size_t>(*p2);
            }
            if (const auto v = args.flag("id")) {
                if (const auto p2 = parseU64(*v)) wantId = static_cast<std::int32_t>(*p2);
            }
            std::vector<std::size_t> logOffsets;
            if (const auto v = args.flag("log")) {
                if (*v == "all") {
                    logOffsets.push_back(SIZE_MAX);
                } else if (const auto lst = parseU64List(*v)) {
                    for (const auto off : *lst) logOffsets.push_back(static_cast<std::size_t>(off));
                } else {
                    LOGE("could not parse --log: %s", v->c_str());
                    return 1;
                }
            }
            return entscan::runDiff(proc, airModule, sec2, hz2, bodyBytes, wantId, logOffsets);
        }
        double sec = 60.0, hz = 250.0;
        if (const auto v = args.flag("sec")) {
            if (const auto p2 = parseF64(*v)) sec = *p2;
        }
        if (const auto v = args.flag("hz")) {
            if (const auto p2 = parseF64(*v)) hz = *p2;
        }
        return entscan::runWatch(proc, airModule, sec, hz);
    }

    if (sub == "chain") {
        if (args.positional.size() < 4) {
            LOGE("usage: probe chain <static_rva> <off,off,...> [--module=NAME]");
            return 1;
        }
        const auto rva = parseU64(args.positional[2]);
        if (!rva) {
            LOGE("could not parse static_rva: %s", args.positional[2].c_str());
            return 1;
        }
        const auto offsets = parseU64List(args.positional[3]);
        if (!offsets) {
            LOGE("could not parse offset list: %s (example: 0x10,0x38,0x8)",
                 args.positional[3].c_str());
            return 1;
        }
        const std::string moduleName =
            args.flag("module").value_or(cfg.str("memory.module").value_or(procName));
        return probe::runChain(proc, strs::widen(moduleName), *rva, *offsets);
    }

    LOGE("unknown probe subcommand: %s", sub.c_str());
    printUsage();
    return 1;
}

// ---------------------------------------------------------------------------
// Auto-dodge mode
// ---------------------------------------------------------------------------
std::unique_ptr<IAttackDetector> makeDetector(Process& proc, const Config& cfg) {
    const std::string mode = cfg.str("memory.mode").value_or("entity");
    if (mode == "chain") {
        return std::make_unique<MemoryAttackDetector>(proc, cfg);
    }
    return std::make_unique<EntityAttackDetector>(proc, cfg);
}

// v8.54: GUI "Restart" -> runAutoDodge returns this code, wmain calls it again in the same process with the new settings.
constexpr int kRestartRc = 75;

int runAutoDodge(const Config& cfg, SettingsStore& store, GuiShared& gsh, Gui& gui, bool firstRun) {
    const std::wstring exeName = strs::widen(cfg.str("process.name").value_or(""));
    if (exeName.empty()) {
        LOGE("process.name unset: write the target exe name into the config (Task Manager > Details)");
        return 1;
    }

    const int toggleVk = static_cast<int>(cfg.i64Or("hotkey.toggle_vk", VK_F8));
    const int quitVk = static_cast<int>(cfg.i64Or("hotkey.quit_vk", VK_F9));
    const double pollHz = cfg.f64Or("loop.poll_hz", 500.0);
    const bool requireForeground = cfg.boolOr("safety.require_foreground", true);
    const double pollPeriodMs = (pollHz > 0.0) ? (1000.0 / pollHz) : 2.0;

    ::timeBeginPeriod(1);
    // So the main loop does not fall behind while competing with the game for CPU; Windows 11 can slow down background
    // processes with EcoQoS, turn that off for this process.
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    {
        PROCESS_POWER_THROTTLING_STATE pt{};
        pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        pt.StateMask = 0;
        ::SetProcessInformation(::GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));
    }

    Process proc;
    input::HeldKeys keys;

    // input.backend = gamepad: the dodge is sent from a virtual Xbox 360 pad.
    // Measured on this machine: injected keyboard does not trigger the dodge, while the virtual pad's
    // LT/RT triggers produced 2/2 dodges (~156 ms).
    GamepadInput pad;
    GamepadInput* padPtr = nullptr;
    // input.backend = native: the dodge is written into the memory of the game's keyboard plugin MultiKeyboard.dll.
    // The user keeps playing with their own keyboard.
    NativeKeyboard native;
    NativeKeyboard* nativePtr = nullptr;
    double lastNativeTry = -10000.0;
    std::string lastNativeErr;
    const std::string backend = cfg.str("input.backend").value_or("keyboard");
    if (backend == "native") {
        std::string nerr;
        if (!native.configure(cfg, nerr)) {
            LOGE("could not set up memory input: %s", nerr.c_str());
            ::timeEndPeriod(1);
            return 1;
        }
        nativePtr = &native;
        LOGI("input: memory (MultiKeyboard.dll), the in-game mapping of dodge key vk 0x%02X",
             native.dodgeVk());
    } else if (backend == "as3") {
        LOGW("input: as3 selected. WARNING: the game counts these writes as an input integrity violation (ICVCount) "
             "and it produced 0/8 dodges in a live test; default is keyboard.");
        LOGI("input: game memory (AS3 keyboard controller), dodge key vk 0x%02llX; "
             "SendInput until measured",
             static_cast<unsigned long long>(cfg.i64Or("input.dodge_vk", 0xA0)));
    } else if (backend == "gamepad") {
        std::string perr;
        if (!pad.connect(perr)) {
            LOGE("could not open virtual pad: %s", perr.c_str());
            LOGE("Is ViGEmBus installed? You can fall back to the keyboard with input.backend = keyboard.");
            ::timeEndPeriod(1);
            return 1;
        }
        padPtr = &pad;
        LOGI("input: virtual gamepad, dodge = %s",
             cfg.str("input.pad_dodge").value_or("rt").c_str());
    } else {
        LOGI("input: keyboard (SendInput), dodge vk = 0x%02llX",
             static_cast<unsigned long long>(cfg.i64Or("input.dodge_vk", 0xA0)));
    }

    DodgeController dodge(cfg, keys, padPtr, nativePtr);

    // Direction + dodge on the ground = dash. On the keyboard path, release the held direction
    // keys briefly while the dodge is pressed (input.neutral_dodge). If the keys are not in the config,
    // they are read from the game's own key settings (bhKeybinds.sol).
    // Match result tracker (metric: win rate against Chosen -> match_results.csv).
    MatchTracker match(proc, cfg);
    if (match.configured()) {
        LOGI("match tracker on (damage/health/bot difficulty)");
    } else {
        std::string m;
        for (const auto& k : match.missing()) m += k + " ";
        LOGW("match tracker off, missing config: %s", m.c_str());
    }

    // The playing bot (F6 on/off). Plays only against a bot / the local player.
    bot::Controller botCtl(proc, cfg);
    const int botVk = static_cast<int>(cfg.i64Or("hotkey.bot_vk", VK_F6));
    input::KeyEdge botKey(botVk);
    if (backend == "keyboard") {
        dodge.setBeforePress([&botCtl, &dodge] { return botCtl.beforeDodge(lg::elapsed_ms(), dodge.holdMs()); });
    }
    LOGI("bot: %s, on/off VK 0x%02X (%s)", botCtl.configured() ? "ready" : "keys missing, will not run", botVk,
         botCtl.keyNote().c_str());
    gsh.botReady.store(botCtl.configured());
    // v8.55 botless auto attack (F5): you play, it presses the attack key at a suitable moment.
    const int assistVk = static_cast<int>(cfg.i64Or("hotkey.assist_vk", VK_F5));
    input::KeyEdge assistKey(assistVk);
    if (!firstRun && gsh.assistOn.load()) botCtl.setAssist(true, 0.0);
    LOGI("auto attack: on/off VK 0x%02X (%s)", assistVk, gsh.assistOn.load() ? "on" : "off");

    DirectionGuard dirGuard;
    std::wstring guardNote;
    if (backend == "keyboard" && cfg.boolOr("input.neutral_dodge", true)) {
        std::vector<std::uint16_t> dirVks;
        std::string why;
        if (const auto l = cfg.i64List("input.direction_vks")) {
            for (const auto v : *l) dirVks.push_back(static_cast<std::uint16_t>(v));
        } else {
            const std::wstring kb = cfg.str("input.keybinds_file") ? strs::widen(*cfg.str("input.keybinds_file"))
                                                                   : keybinds::defaultPath();
            dirVks = keybinds::readDirectionVks(kb, why);
        }
        std::string list;
        for (const auto vk : dirVks) {
            char b[8];
            std::snprintf(b, sizeof(b), "%s0x%02X", list.empty() ? "" : ",", vk);
            list += b;
        }
        if (dirVks.empty()) {
            LOGW("direction keys not found (%s); a dodge with a direction held on the ground may become a dash", why.c_str());
            guardNote = L" · no direction guard";
        } else if (!dirGuard.start(dirVks, why)) {
            LOGW("direction key guard did not start: %s", why.c_str());
            guardNote = L" · no direction guard";
        } else {
            LOGI("direction key guard on: %s (released while the dodge is pressed)", list.c_str());
            dodge.setDirectionGuard(&dirGuard);
            botCtl.setDirectionGuard(&dirGuard);  // v8.61 auto attack automatic turn-around
            {
                // v8.62: during the turn-around up + jump are swallowed too (auto attack turn only; the dodge guard is the same).
                const std::wstring kb = cfg.str("input.keybinds_file") ? strs::widen(*cfg.str("input.keybinds_file"))
                                                                       : keybinds::defaultPath();
                std::vector<std::uint16_t> ex;
                for (const char* nm : {"up1", "up2", "up3", "newjump1", "newjump2", "newjump3"}) {
                    const int v = keybinds::readBindVk(kb, nm);
                    if (v > 0 && v < 255) ex.push_back(static_cast<std::uint16_t>(v));
                }
                dirGuard.setExtraKeys(ex);
                std::string el;
                for (const auto vk : dirGuard.extraKeys()) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "%s0x%02X", el.empty() ? "" : ",", vk);
                    el += b;
                }
                LOGI("auto attack turn-around: extra invalidated keys (up / jump): %s", el.empty() ? "none" : el.c_str());
            }
        }
    }

    // input.backend = as3: the dodge is written into the game's own AS3 keyboard controller
    // (_-x3N._-l11). The offsets are measured automatically during a match from the user's dodge presses
    // (As3Calibrator) and saved to as3_calib.cfg with their source.
    As3Input as3;
    const std::optional<std::uint64_t> as3MaskCfg = cfg.u64("as3.dodge_mask");
    bool as3On = (backend == "as3");
    if (as3On && !as3MaskCfg) {
        LOGE("as3.dodge_mask is not in the config; AS3 input off, SendInput will be used");
        as3On = false;
    }
    const std::string as3CalibPath = cfg.str("as3.calib_file").value_or("as3_calib.cfg");
    As3Calibrator calib(proc, static_cast<std::uint32_t>(as3MaskCfg.value_or(0)),
                        static_cast<int>(dodge.dodgeVk()));
    double as3RetryAt = 0.0;
    double as3LastHealth = 0.0;
    int as3HealthFails = 0;
    std::string as3Tag;
    std::wstring as3Note = L"waiting for game";  // short status for the panel
    if (as3On) {
        dodge.setAs3(&as3);
        as3.setDodgeVk(dodge.dodgeVk());
    }
    auto vkName = [](std::uint16_t vk) -> std::wstring {
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
            return std::wstring(1, static_cast<wchar_t>(vk));
        }
        wchar_t b[16];
        std::swprintf(b, 16, L"vk 0x%02X", vk);
        return b;
    };

    // Input path shown in the panel. Measurements: keyboard injection worked in this game
    // in 1 of 14 tries (2026-12-02); the pad works only when it is the Player1 pad.
    std::wstring inputLabel;
    bool inputWarn = false;
    if (backend == "as3" && as3On) {
        inputLabel = L"game memory (AS3)";
    } else if (backend == "native") {
        inputLabel = L"memory (MultiKeyboard)";
    } else if (backend == "gamepad") {
        inputLabel = L"virtual pad (must be the Player1 pad)";
    } else {
        inputLabel = L"keyboard (SendInput)" + guardNote;
        inputWarn = !guardNote.empty();
    }
    std::unique_ptr<IAttackDetector> detector;

    // Keyboard/mouse -> pad forwarder: while the user plays with the keyboard, player 1 stays the pad
    // and the automatic dodge goes to the character.
    InputForwarder forwarder;
    bool forwarderOn = false;
    if (padPtr != nullptr && cfg.boolOr("fwd.enabled", false)) {
        std::string ferr;
        if (forwarder.start(cfg, 0, &pad, ferr)) {
            forwarderOn = true;
        } else {
            LOGE("could not start the forwarder: %s", ferr.c_str());
        }
    }
    const int fwdToggleVk = static_cast<int>(cfg.i64Or("hotkey.forward_vk", VK_F11));
    input::KeyEdge fwdToggleKey(fwdToggleVk);

    input::KeyEdge toggleKey(toggleVk);
    input::KeyEdge quitKey(quitVk);
    // Online position scan hotkey (F10): there is no Entity chain in an online match, it finds the position
    // by value. When pressed, runPosScan runs in the background, output goes to nbot.log.
    const int scanVk = static_cast<int>(cfg.i64Or("hotkey.scan_vk", VK_F10));
    input::KeyEdge scanKey(scanVk);
    std::atomic<bool> scanBusy{false};
    const std::wstring scanAir = strs::widen(cfg.str("memory.air_module").value_or("Adobe AIR.dll"));
    // The scan phase durations can be set from the config: when AFK in an online match a human opponent
    // 3-stocks in ~15 s, so we keep them short (total ~heap+move+still).
    const double scanMove = cfg.f64Or("scan.move_sec", 3.0);
    const double scanStill = cfg.f64Or("scan.still_sec", 3.0);
    const double scanLo = cfg.f64Or("scan.lo", 2.0);
    const double scanHi = cfg.f64Or("scan.hi", 12000.0);

    // v8.54 control window (external, F7). The old panel + visual layer (watching) were removed.
    if (firstRun) gsh.autoDodge.store(cfg.boolOr("safety.start_enabled", false));
    gsh.maxDistance.store(cfg.f64Or("trigger.max_distance", -1.0));
    gsh.holdMs.store(dodge.holdMs());
    const int panelVk = static_cast<int>(cfg.i64Or("hotkey.panel_vk", VK_F7));
    input::KeyEdge panelKey(panelVk);
    // v8.31 in-game ESP: character cards, hit areas, paths, weapons over the game window.
    vis::Esp esp;
    auto espOptsOf = [](const Config& ecfg) {
        vis::EspOptions eo;
        eo.paths = ecfg.boolOr("esp.paths", true);
        eo.segments = ecfg.boolOr("esp.segments", false);
        eo.blast = ecfg.boolOr("esp.blast_lines", true);
        eo.hitboxes = ecfg.boolOr("esp.hitboxes", true);
        eo.items = ecfg.boolOr("esp.items", true);
        eo.assist = ecfg.boolOr("esp.assist", true);
        eo.hurtboxes = ecfg.boolOr("esp.hurtboxes", false);
        eo.resources = ecfg.boolOr("esp.resources", true);
        eo.target = ecfg.boolOr("esp.target", true);
        eo.boxHalfW = ecfg.f64Or("esp.box_half_width", 72.5);
        eo.boxH = ecfg.f64Or("esp.box_height", 160.0);
        return eo;
    };
    const int espVk = static_cast<int>(cfg.i64Or("hotkey.esp_vk", VK_F3));
    input::KeyEdge espKey(espVk);
    if (cfg.boolOr("esp.enabled", true)) {
        const vis::EspOptions eo = espOptsOf(cfg);
        if (esp.start(proc.pid(), eo, cfg.boolOr("esp.start_visible", true))) {
            botCtl.setEsp(&esp);
            gsh.espAvail.store(true);
            LOGI("ESP: on (%s), hide / show VK 0x%02X", esp.visible() ? "visible" : "hidden", espVk);
        } else {
            LOGW("could not open the ESP window");
        }
    }
    std::uint32_t appliedSettings = gsh.liveVersion.load();
    bool restartAsked = false;
    unsigned pendingApply = 0;
    double lastUiPush = -1000.0;

    // Normally starts off (turned on with the toggle key or the panel).
    bool enabled = gsh.autoDodge.load();
    bool loggedMissing = false;
    double lastStatus = -10000.0;
    double lastAttach = -10000.0;

    LOGI("ready. toggle = VK 0x%02X, quit = VK 0x%02X, dry_run = %s, start = %s", toggleVk,
         quitVk, dodge.dryRun() ? "ON (no keys sent)" : "OFF (keys are sent)",
         enabled ? "ON" : "OFF (toggle key to turn on)");

    double lastPadCmdCheck = 0.0;
    while (!g_quit) {
        const double t = lg::elapsed_ms();

        const bool capt = gui.capturing();  // a key is being assigned in the GUI: hotkeys are not processed
        if (quitKey.pressed() && !capt) {
            LOGI("quit key");
            break;
        }
        if (gsh.quitReq.load()) {
            LOGI("exit from window");
            break;
        }
        if (gsh.restartReq.exchange(false)) {
            LOGI("GUI: restart requested");
            restartAsked = true;
            break;
        }
        if (panelKey.pressed() && !capt) gui.toggle();
        {
            const int aReq = gsh.assistReq.exchange(-1);
            if ((assistKey.pressed() && !capt) || (aReq >= 0 && (aReq == 1) != botCtl.assist())) {
                botCtl.setAssist(!botCtl.assist(), t);
            }
            gsh.assistOn.store(botCtl.assist());
        }
        if (espKey.pressed() && !capt) esp.toggle();
        if (const int er = gsh.espReq.exchange(-1); er >= 0) esp.setVisible(er == 1);
        gsh.espOn.store(esp.visible());
        gsh.botOn.store(botCtl.on());
        esp.setPid(proc.pid());
        // v8.54 GUI settings: applied 400 ms after the last change (no rebuild while dragging).
        pendingApply |= store.takeChanges(400.0);
        if (pendingApply & applymask::kEsp) {
            pendingApply &= ~applymask::kEsp;
            esp.setOptions(espOptsOf(store.effective()));
            LOGI("GUI: ESP options applied");
        }
        if (pendingApply & applymask::kBot) {
            pendingApply &= ~applymask::kBot;
            const bool wasOn = botCtl.on();
            const bool wasAssist = botCtl.assist();
            botCtl.shutdown();
            botCtl.~Controller();
            const Config eff = store.effective();
            new (&botCtl) bot::Controller(proc, eff);
            if (gsh.espAvail.load()) botCtl.setEsp(&esp);
            if (dirGuard.running()) botCtl.setDirectionGuard(&dirGuard);
            if (auto* entv = dynamic_cast<EntityAttackDetector*>(detector.get()); entv && entv->hasFireVeto()) {
                botCtl.setHitSpan(
                    [entv](std::uint32_t pw, double& mn, double& lt) { return entv->learnedSpan(pw, mn, lt); });
            }
            if (wasOn) botCtl.setOn(true, t);
            if (wasAssist) botCtl.setAssist(true, t);
            gsh.botReady.store(botCtl.configured());
            LOGI("GUI: bot settings applied (bot rebuilt, %s, %.0f ms)", wasOn ? "on" : "off",
                 lg::elapsed_ms() - t);
        }
        pendingApply &= ~applymask::kRestart;
        if (scanKey.pressed() && !capt) {
            if (scanBusy.load()) {
                LOGI("[possan] a scan is already running, wait");
            } else {
                scanBusy.store(true);
                LOGI("[possan] POSITION SCAN started. first the heap scan (STAND STILL), then WALK for %.0f s, then STAND STILL for %.0f s",
                     scanMove, scanStill);
                std::thread([&proc, scanAir, &scanBusy, scanMove, scanStill, scanLo, scanHi] {
                    entscan::runPosScan(proc, scanAir, scanMove, scanStill, scanLo, scanHi);
                    LOGI("[possan] scan finished (results above)");
                    scanBusy.store(false);
                }).detach();
            }
        }
        if (toggleKey.pressed() && !capt) gsh.autoDodge.store(!gsh.autoDodge.load());
        if (gsh.autoDodge.load() != enabled) {
            enabled = gsh.autoDodge.load();
            if (!enabled) dodge.abort("toggle off");
            LOGI("auto-dodge %s", enabled ? "ON" : "OFF");
        }
        if (gsh.liveVersion.load() != appliedSettings) {
            appliedSettings = gsh.liveVersion.load();
            dodge.setHoldMs(gsh.holdMs.load());
            if (auto* ent = dynamic_cast<EntityAttackDetector*>(detector.get())) {
                ent->setMaxDistance(gsh.maxDistance.load());
            }
            LOGI("GUI setting: distance=%.0f held=%.0f ms", gsh.maxDistance.load(),
                 gsh.holdMs.load());
        }
        if (forwarderOn) {
            if (fwdToggleKey.pressed() && !capt) {
                forwarder.setActive(!forwarder.active());
                if (!forwarder.active()) pad.releaseUser();
                LOGI("keyboard->pad forwarder %s", forwarder.active() ? "ON" : "OFF");
            }
            static double lastFwdLog = 0.0;
            if (t - lastFwdLog >= 60000.0) {
                lastFwdLog = t;
                LOGI("  [forward] hook events=%llu blocked=%llu active=%d",
                     static_cast<unsigned long long>(forwarder.seenCount()),
                     static_cast<unsigned long long>(forwarder.blockedCount()),
                     forwarder.active() ? 1 : 0);
            }
        }

        // External pad command: padcmd.txt next to the exe. For navigating menus,
        // with the same virtual pad (so the game binds player 1 to this pad).
        // Format: space-separated button list, example "a a dright b rt".
        if (padPtr != nullptr && t - lastPadCmdCheck >= 100.0) {
            lastPadCmdCheck = t;
            std::FILE* f = std::fopen("padcmd.txt", "rb");
            if (f != nullptr) {
                char buf[512] = {};
                const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                std::fclose(f);
                std::remove("padcmd.txt");
                buf[n] = '\0';
                std::istringstream iss(buf);
                std::string tok;
                while (iss >> tok) {
                    bool ok = false;
                    // "b@1500" = hold for 1500 ms; "sl@400" / "sr@400" = left stick.
                    int holdMs = 120;
                    const auto at = tok.find('@');
                    if (at != std::string::npos) {
                        holdMs = std::atoi(tok.c_str() + at + 1);
                        if (holdMs < 20) holdMs = 20;
                        if (holdMs > 5000) holdMs = 5000;
                        tok = tok.substr(0, at);
                    }
                    if (tok == "lt" || tok == "rt") {
                        pad.setTrigger(tok == "rt", 255);
                        std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                        pad.setTrigger(tok == "rt", 0);
                        ok = true;
                    } else if (tok == "sl" || tok == "sr" || tok == "su" || tok == "sd") {
                        const std::int16_t x = (tok == "sl") ? -32767 : (tok == "sr") ? 32767 : 0;
                        const std::int16_t y = (tok == "su") ? 32767 : (tok == "sd") ? -32767 : 0;
                        pad.setLeftStick(x, y);
                        std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                        pad.setLeftStick(0, 0);
                        ok = true;
                    } else if (const auto m = GamepadInput::buttonFromName(tok)) {
                        pad.setButton(m, true);
                        std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                        pad.setButton(m, false);
                        ok = true;
                    }
                    LOGI("  [padcmd] %s %s", tok.c_str(), ok ? "pressed" : "NOT RECOGNIZED");
                    std::this_thread::sleep_for(std::chrono::milliseconds(350));
                }
            }
        }

        // Panel status (stay up to date even when there is no game).
        if (t - lastUiPush >= 100.0 && (!proc.attached() || !proc.alive())) {
            lastUiPush = t;
            GuiShared::Status s{};
            s.attached = false;
            s.input = inputLabel;
            s.inputWarn = inputWarn;
            gsh.gamePid.store(0);
            gsh.setStatus(s);
        }

        // Attach / re-attach to the process.
        if (!proc.attached() || !proc.alive()) {
            dodge.abort("no process");
            if (nativePtr != nullptr) native.detach();
            as3.detach();
            calib.reset();
            detector.reset();
            proc.detach();
            if (t - lastAttach >= 1000.0) {
                lastAttach = t;
                std::string aerr;
                if (proc.attachByName(exeName, aerr)) {
                    LOGI("attached: pid %lu, target %d-bit", proc.pid(), proc.pointerSize() * 8);
                    detector = makeDetector(proc, cfg);
                    loggedMissing = false;
                    if (forwarderOn) forwarder.setGamePid(proc.pid());
                    if (as3On) {
                        std::string e;
                        if (!as3.attach(proc.pid(), e)) {
                            LOGE("AS3 input: %s", e.c_str());
                        } else {
                            as3Tag = as3BuildTag(proc.pid());
                            As3Offsets o;
                            std::string why;
                            if (As3Input::loadCalibration(as3CalibPath, as3Tag, o, why)) {
                                as3.setOffsets(o);
                                LOGI("AS3 input: saved calibration loaded (%s, build %s)",
                                     as3CalibPath.c_str(), as3Tag.c_str());
                            } else {
                                as3.clearOffsets();
                                LOGI("AS3 input: %s. Press the dodge key 4-5 times in a match, it will be measured "
                                     "automatically.",
                                     why.c_str());
                            }
                        }
                    }
                } else if (t - lastStatus >= 5000.0) {
                    lastStatus = t;
                    LOGW("waiting for target (%s)", aerr.c_str());
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (!detector) {
            detector = makeDetector(proc, cfg);
            loggedMissing = false;
            if (auto* ent = dynamic_cast<EntityAttackDetector*>(detector.get())) {
                ent->setMaxDistance(gsh.maxDistance.load());
            }
        }

        // Memory input: the plugin loads after the game starts, retry.
        if (nativePtr != nullptr && !native.attached() && t - lastNativeTry >= 2000.0) {
            lastNativeTry = t;
            std::string nerr;
            if (native.attach(proc, nerr)) {
                LOGI("memory input ready: MultiKeyboard.dll @ 0x%llX (PE signature correct)",
                     static_cast<unsigned long long>(native.moduleBase()));
                lastNativeErr.clear();
                if (native.refresh(nerr)) {
                    for (const auto& d : native.devices()) {
                        LOGI("  keyboard object active=%d dodge mask=0x%X (alt 0x%X), %zu mappings",
                             d.active ? 1 : 0, native.maskFor(d, false), native.maskFor(d, true),
                             d.map.size());
                    }
                }
            } else if (nerr != lastNativeErr) {
                lastNativeErr = nerr;
                LOGW("waiting for memory input: %s", nerr.c_str());
            }
        }
        const bool inputReady = (nativePtr == nullptr) || native.attached();

        // Working together with the bot: if the bot says "this attack does not reach", auto-dodge holds the dodge back,
        // if it says "the hit is in a later phase" it delays it.
        if (auto* entv = dynamic_cast<EntityAttackDetector*>(detector.get()); entv && !entv->hasFireVeto()) {
            entv->setFireVeto([&botCtl](std::uint32_t pw, std::uintptr_t obj, double since, double farDist,
                                        std::string& why, double& keepAliveMs, double& hitInMs) {
                return static_cast<EntityAttackDetector::FireCall>(
                    botCtl.dodgeCall(lg::elapsed_ms(), pw, obj, since, farDist, why, keepAliveMs, hitInMs));
            });
            entv->setHitHorizon([&botCtl](std::uint32_t pw) { return botCtl.hitHorizonMs(pw); });
            botCtl.setHitSpan([entv](std::uint32_t pw, double& mn, double& lt) { return entv->learnedSpan(pw, mn, lt); });
        }
        const double tPoll0 = lg::elapsed_ms();
        const DetectResult r = detector->poll(t);
        const double tPoll1 = lg::elapsed_ms();
        if (auto* ent = dynamic_cast<EntityAttackDetector*>(detector.get())) {
            match.update(t, ent->localEntity(), ent->opponents());
        }
        const int botReq = gsh.botReq.exchange(-1);
        if ((botKey.pressed() && !capt) || (botReq >= 0 && (botReq == 1) != botCtl.on())) {
            botCtl.setOn(!botCtl.on(), t);
            // While the bot is on, defense is done by auto-dodge.
            if (botCtl.on() && !gsh.autoDodge.load()) gsh.autoDodge.store(true);
        }
        botCtl.update(t, dynamic_cast<EntityAttackDetector*>(detector.get()), match,
                      input::isForeground(proc.pid()));

        if (as3On && as3.attached()) {
            auto* entd = dynamic_cast<EntityAttackDetector*>(detector.get());
            const std::uintptr_t loc = entd ? entd->localEntity() : 0;
            if (loc != as3.localEntity()) {
                if (as3.holding()) dodge.abort("character changed");
                as3.setLocalEntity(loc);
                as3HealthFails = 0;
            }
            if (!as3.offsets().set) {
                if (loc == 0) {
                    as3Note = L"waiting for match (for measurement)";
                } else {
                    if (calib.local() != loc && t >= as3RetryAt) {
                        std::string e;
                        if (calib.discover(loc, e)) {
                            LOGI("AS3 calibration: %zu candidate objects. Press the dodge key 4-5 times.",
                                 calib.candidates());
                        } else {
                            LOGW("AS3 calibration: %s (retry in 3 s)", e.c_str());
                            as3RetryAt = t + 3000.0;
                        }
                    }
                    calib.sample(t);
                    wchar_t nb[128];
                    const int shown =
                        calib.edges() < calib.minEdges() ? calib.edges() : calib.minEdges();
                    std::swprintf(nb, 128, L"measuring: press %ls (%d/%d) · SendInput for now",
                                  vkName(dodge.dodgeVk()).c_str(), shown, calib.minEdges());
                    as3Note = nb;
                    if (calib.finished()) {
                        if (calib.ok()) {
                            as3.setOffsets(calib.result());
                            std::uintptr_t c = 0;
                            if (as3.resolve(c)) {
                                std::string e;
                                char prov[200];
                                std::snprintf(prov, sizeof(prov), "automatic (in match), %s",
                                              calib.report().c_str());
                                if (As3Input::saveCalibration(as3CalibPath, as3Tag, as3.offsets(),
                                                              prov, e)) {
                                    LOGI("AS3 calibration DONE and saved (%s): %s",
                                         as3CalibPath.c_str(), calib.report().c_str());
                                } else {
                                    LOGW("AS3 calibration done but could not be saved: %s", e.c_str());
                                }
                                as3Note = L"ready";
                            } else {
                                LOGW("AS3 calibration result could not be verified: %s",
                                     as3.lastError().c_str());
                                as3.clearOffsets();
                            }
                        } else {
                            LOGW("AS3 calibration failed: %s", calib.report().c_str());
                            std::printf("%s", calib.dump().c_str());
                        }
                        calib.reset();
                        as3RetryAt = t + 2000.0;
                    }
                }
            } else if (loc != 0) {
                // Health: the chain is verified every second; if it is broken repeatedly, measure again.
                if (t - as3LastHealth >= 1000.0 && !as3.holding()) {
                    as3LastHealth = t;
                    std::uintptr_t c = 0;
                    if (as3.resolve(c)) {
                        as3HealthFails = 0;
                        as3Note = L"ready";
                    } else if (++as3HealthFails >= 5) {
                        LOGW("AS3 chain could not be verified for 5 s (%s); will be measured again",
                             as3.lastError().c_str());
                        as3.clearOffsets();
                        as3HealthFails = 0;
                    } else {
                        as3Note = L"could not be verified, SendInput for now";
                    }
                }
            } else {
                as3Note = L"ready · waiting for match";
            }
        }

        if (r.status == DetectorStatus::NotConfigured && !loggedMissing) {
            loggedMissing = true;
            LOGE("detector disabled: %s", r.reason.c_str());
            LOGE("no keys will be sent until these values are found.");
            LOGE("calibration: nbot.exe probe modules  (then probe chain / dump / watch)");
        }

        const bool foregroundOk = !requireForeground || input::isForeground(proc.pid());
        const bool targetOk =
            (r.status == DetectorStatus::Idle || r.status == DetectorStatus::AttackDetected);
        const bool allowed = enabled && foregroundOk && targetOk && inputReady;
        const bool signal = (r.status == DetectorStatus::AttackDetected);

        const double tTick0 = lg::elapsed_ms();
        if (dodge.tick(t, signal, allowed)) {
            const double sentAt = lg::elapsed_ms();
            if (auto* ent = dynamic_cast<EntityAttackDetector*>(detector.get())) {
                ent->noteDodgeSent(sentAt);
            }
            LOGI("  -> distance=%.1f  %s", r.snap.distance, r.reason.c_str());
        }
        const double tTick1 = lg::elapsed_ms();

        if (t - lastUiPush >= 100.0) {
            lastUiPush = t;
            GuiShared::Status s{};
            s.attached = true;
            s.focusOk = input::isForeground(proc.pid());
            s.input = inputLabel;
            s.inputWarn = inputWarn;
            if (as3On) {
                s.input = L"game memory (AS3) · " + as3Note;
                s.inputWarn = !as3.ready();
            }
            if (nativePtr != nullptr && !native.attached()) {
                s.input = L"memory: plugin not loaded";
                s.inputWarn = true;
            }
            gsh.gamePid.store(proc.pid());
            gsh.setStatus(s);
        }

        if (t - lastStatus >= 1000.0) {
            lastStatus = t;
            const std::string extra = r.reason.empty() ? std::string() : ("| " + r.reason);
            LOGI("status=%-14s phase=%-8s enabled=%d focus=%d state=%d distance=%.1f dodge=%llu %s",
                 toString(r.status), dodge.phaseName(), enabled ? 1 : 0, foregroundOk ? 1 : 0,
                 r.snap.haveState ? r.snap.opponentState : -1, r.snap.distance,
                 static_cast<unsigned long long>(dodge.dodgeCount()), extra.c_str());
        }

        // Loop stall measurement: log if one round (excluding sleep) or the sleep exceeds 40 ms.
        {
            const double tEnd = lg::elapsed_ms();
            const double work = tEnd - t;
            if (work > 40.0) {
                LOGW("  [loop] round took %.0f ms (poll %.0f, dodge %.0f, before %.0f, after %.0f)", work,
                     tPoll1 - tPoll0, tTick1 - tTick0, tPoll0 - t, tEnd - tTick1);
            }
        }
        const double tSleep0 = lg::elapsed_ms();
        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>(pollPeriodMs * 1000.0)));
        const double slept = lg::elapsed_ms() - tSleep0;
        if (slept > 40.0) {
            LOGW("  [loop] sleep took %.0f ms (requested %.1f ms)", slept, pollPeriodMs);
        }
    }

    match.finish(lg::elapsed_ms());
    botCtl.shutdown();

    // The normal shutdown and the error path use the same cleanup.
    // Hooks are removed before the pad so that no key stays stuck at shutdown.
    if (forwarderOn) {
        forwarder.stop();
        pad.releaseUser();
    }
    botCtl.setEsp(nullptr);
    esp.stop();
    dodge.abort("shutdown");
    native.detach();
    as3.detach();
    keys.releaseAll();
    detector.reset();
    proc.detach();
    ::timeEndPeriod(1);
    LOGI(restartAsked ? "closed (restarting)" : "closed");
    return restartAsked ? kRestartRc : 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    ::SetConsoleCtrlHandler(consoleHandler, TRUE);

    const Args args = parseArgs(argc, argv);

    // If started from another folder (shortcut etc.), switch to the exe's folder:
    // the config, calibration and log files are there.
    if (::GetFileAttributesW(L"nbot.cfg") == INVALID_FILE_ATTRIBUTES && !args.flag("config")) {
        wchar_t exe[MAX_PATH * 2] = {};
        const DWORD n = ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        std::wstring dir(exe, n);
        const auto slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash);
            ::SetCurrentDirectoryW(dir.c_str());
        }
    }

    if (args.hasFlag("help") || args.hasFlag("h")) {
        printUsage();
        return 0;
    }
    // --vis-test=FILE.bmp : draws the visual layer with a synthetic frame into memory and writes a BMP (no game needed).
    if (const auto out = args.flag("vis-test")) {
        vis::Frame f;
        f.live = true;
        f.botOn = true;
        f.worldOk = true;
        f.segs = {{540, 1850, 2240, 1850, false}, {900, 1500, 1300, 1500, true}, {1500, 1500, 1900, 1500, true}};
        f.camL = 0, f.camT = 600, f.camR = 2780, f.camB = 2300;
        f.dL = -700, f.dR = 3480, f.dT = -100, f.dB = 2700;
        f.me = {true, 1180, 1850, 620, 0, 1, true, false, false, false, 42, 0, "Scythe"};
        f.opp = {true, 1420, 1700, -180, 260, -1, false, false, false, true, 137, 383, "Fists"};
        f.caps = {{1180, 1762.5, 1180, 1777.5, 72.5, vis::kMyHurt, 0, false},
                  {1420, 1612.5, 1420, 1627.5, 72.5, vis::kOppHurt, 0, false},
                  {1350, 1700, 1370, 1700, 60, vis::kOppHit, 0, false},
                  {1320, 1740, 1350, 1740, 62, vis::kOppHit, 64, false},
                  {1280, 1780, 1320, 1780, 64, vis::kOppHit, 128, true},
                  {1250, 1800, 1300, 1800, 64, vis::kOppHit, 176, true},
                  {1250, 1790, 1330, 1790, 50, vis::kMyHit, 96, false}};
        for (int i = 1; i <= 40; ++i) {
            f.mePath.push_back({1180 + 9.9 * i, 1850, false});
            f.oppPath.push_back({1420 - 2.9 * i, std::min(1850.0, 1700 + 4.2 * i + 0.11 * i * i), false});
        }
        f.thPending = f.thGate = true;
        f.thPower = 383;
        f.simKnown = true;
        f.tFirst = 128, f.tLast = 176, f.tEnd = 432, f.gap = -12, f.raw = 8;
        f.sdOk = true;
        f.dodgeLenGround = 288, f.dodgeLenAir = 352;
        f.state = "escape";
        f.why = "evade first, dodge in reserve (sim, power 383): back dash, gap 96";
        f.open = "none";
        f.own = "Scythe SLight (hit)";
        f.attacks = 14, f.hits = 9;
        f.kills = {{"SSig", 124}, {"DSig", 139}, {"NSig", 155}, {"SAir", 176}, {"Recovery", 180}, {"NAir", 213}};
        const bool ok = vis::View::renderToBmp(f, static_cast<int>(args.flag("w") ? std::stoi(*args.flag("w")) : 860),
                                               static_cast<int>(args.flag("h2") ? std::stoi(*args.flag("h2")) : 480),
                                               strs::widen(*out));
        std::printf("vis-test: %s\n", ok ? "written" : "COULD NOT WRITE");
        return ok ? 0 : 1;
    }

    // --rec-test=FOLDER : writes the frame recording with a synthetic offstage segment (compatibility check for tools/report_card.py).
    if (const auto dir = args.flag("rec-test")) {
        bot::Recorder rec;
        rec.configure(true, *dir, 16.0);
        rec.begin(0.0);
        double t = 0.0;
        auto put = [&](double ox, double oy, int ogr, int ohs, int orec, int ost, double odmg) {
            bot::RecRow r;
            t += 16.0;
            r.t = t;
            r.level = 0xABC;
            r.stageL = 500, r.stageR = 2500, r.mainY = 1850, r.panic = 2300;
            r.dL = -500, r.dR = 3500, r.dT = 600, r.dB = 2700;
            r.nOpp = 1;
            r.state = ogr ? "approach" : "edge guard";
            r.open = "none";
            r.me.x = 600, r.me.y = 1850, r.me.grounded = 1, r.me.jumps = 0, r.me.rec = 0, r.me.damage = 10;
            r.me.weapon = "Scythe";
            r.opp.x = ox, r.opp.y = oy, r.opp.grounded = ogr, r.opp.hitstun = ohs, r.opp.rec = orec;
            r.opp.state = ost, r.opp.damage = odmg, r.opp.weapon = "Hammer";
            rec.row(r);
        };
        for (int i = 0; i < 60; ++i) put(1500, 1850, 1, i >= 20 && i < 30, 0, 0, i >= 20 ? 35 : 0);
        for (int i = 0; i < 100; ++i) {
            const double f = i / 99.0, sn = std::sin(3.14159265 * f);
            put(500 - 300 * sn, 1830 + 250 * sn, 0, 0, i > 60, 0, 35);
        }
        put(600, 1850, 1, 0, 0, 0, 35);
        rec.close();
        std::printf("rec-test: %s\n", rec.path().c_str());
        return 0;
    }

    // --climb-test (v8.38): the platform climb rule (ground jump + air jumps near the apex, no Down) in the physics
    // sim. Map: the 2026-12-06 stuck moment, right island 1840..2840 y 1850 (HARD), soft platform y 1150 above.
    if (args.flag("climb-test")) {
        bot::World w;
        w.ok = true;
        w.camL = -1462, w.camR = 4142, w.camT = 209, w.camB = 3362;
        w.stageL = 1840, w.stageR = 2840, w.mainY = 1850;
        bot::Segment g;
        g.x1 = 1840, g.y1 = 1850, g.x2 = 2840, g.y2 = 1850, g.type = 1, g.ny = -1;
        bot::Segment sp;
        sp.x1 = 1840, sp.y1 = 1150, sp.x2 = 2840, sp.y2 = 1150, sp.type = 2, sp.ny = -1;
        w.segs = {g, sp};
        for (int maxAir = 0; maxAir <= 2; ++maxAir) {
            bot::PState s;
            s.x = 2266, s.y = 1849, s.grounded = true;
            int air = 0;
            double lastJump = -1.0e9, topY = 1.0e9, reachMs = -1.0;
            bool started = false;
            std::vector<bot::PathPt> p;
            for (int t = 0; t < 150; ++t) {
                const double now = t * 16.0;
                bool jump = false;
                if (s.grounded && !started) {
                    jump = started = true;
                } else if (!s.grounded && s.y > 1150 - 2 && s.vy > -150.0 && air < maxAir && now - lastJump > 150.0) {
                    // Same as Bot.cpp: no jump if the ballistic apex clears the platform by 10 units.
                    bot::PState bs = s;
                    std::vector<bot::PathPt> bp;
                    bot::predictPath(bs, w, 40, bp);
                    bool clears = false;
                    for (const auto& q : bp) {
                        if (q.y < 1150 - 10) {
                            clears = true;
                            break;
                        }
                        if (q.vy > 0.0) break;
                    }
                    if (!clears) {
                        jump = true;
                        ++air;
                    }
                } else if (false) {
                    jump = true;
                    ++air;
                }
                if (jump) {
                    lastJump = now;
                    s.vy = 0.0;
                    s.impVy = -57.0 * 24.0;
                    s.grounded = false;
                }
                bot::predictPath(s, w, 1, p);
                s.x = p[0].x, s.y = p[0].y, s.vx = p[0].vx, s.vy = p[0].vy, s.grounded = p[0].grounded;
                s.impVy = 0.0;
                topY = std::min(topY, s.y);
                if (s.grounded && std::fabs(s.y - 1150) < 3.0) {
                    reachMs = now;
                    break;
                }
                if (s.grounded && started && t > 5) break;
            }
            std::printf("max air jumps %d: highest y %.0f (from the ground %.0f), %s\n", maxAir, topY, 1849 - topY,
                        reachMs >= 0.0 ? ("landed on the platform +" + std::to_string(static_cast<int>(reachMs)) + " ms").c_str()
                                       : "could NOT reach the platform (returned to the ground)");
        }
        return 0;
    }

    // --follow-test (v8.37): the post-dodge follow-up assumption. During a directional air dodge (224 ms, vx 66 x 0.65 x 24)
    // holdX / fastFall must be ignored in predictPath and applied when the dodge ends. Ground: no segments, stageL..R / mainY.
    if (args.flag("follow-test")) {
        bot::World w;
        w.ok = true;
        w.stageL = 500, w.stageR = 2500, w.mainY = 1850;
        const char* names[4] = {"neutral", "hold away", "fast fall", "away + fast fall"};
        const int hx[4] = {0, -1, 0, -1};
        const bool ff[4] = {false, false, true, true};
        for (int k = 0; k < 4; ++k) {
            bot::PState s;
            s.x = 1500, s.y = 1450, s.vx = 66.0 * 0.65 * 24.0, s.vy = 0.0;
            s.grounded = false;
            s.dodgeLeftMs = 224.0;
            s.holdX = hx[k];
            s.fastFall = ff[k];
            std::vector<bot::PathPt> p;
            bot::predictPath(s, w, 40, p);
            auto at = [&](double ms) {
                for (const auto& q : p)
                    if (q.tMs >= ms) return q;
                return p.back();
            };
            const auto a = at(224.0), b = at(368.0), c = at(524.0);
            std::printf("%-20s dodge end x %.0f y %.0f | +144 ms x %.0f y %.0f vy %.0f | +300 ms x %.0f y %.0f%s\n",
                        names[k], a.x, a.y, b.x, b.y, b.vy, c.x, c.y, c.grounded ? " (grounded)" : "");
        }
        return 0;
    }

    // --transit-test=1 : v8.46 target transition sim (Brain::reachSegMs) offline. Map: from the 2026-12-07 online match log,
    // 15 segments (main 740..2420 y 1850, right island 2640..3120 y 1270, soft platforms). Target: top of the right island.
    if (args.flag("transit-test")) {
        bot::World w;
        w.ok = true;
        w.camL = -930, w.camR = 3812, w.camT = -2, w.camB = 3032;
        w.killL = 800, w.killR = 1050, w.killT = 800, w.killB = 850;
        auto seg = [&](double x1, double y1, double x2, double y2, unsigned type, double ny) {
            bot::Segment s;
            s.x1 = x1, s.y1 = y1, s.x2 = x2, s.y2 = y2, s.type = type, s.ny = ny;
            w.segs.push_back(s);
        };
        seg(3030, 1850, 3120, 1850, 1, 1.00);
        seg(3120, 1270, 3120, 1850, 1, 0.00);
        seg(2640, 1270, 3120, 1270, 1, -1.00);
        seg(2640, 1270, 2640, 1490, 1, 0.00);
        seg(2640, 1490, 3030, 1850, 1, 0.73);
        seg(740, 2380, 2420, 2380, 1, 1.00);
        seg(2420, 1850, 2420, 2380, 1, 0.00);
        seg(740, 1850, 2420, 1850, 1, -1.00);
        seg(740, 1850, 740, 2380, 1, 0.00);
        seg(1310, 1200, 1400, 1180, 2, -0.98);
        seg(1400, 1180, 1760, 1180, 2, -1.00);
        seg(1760, 1180, 1860, 1200, 2, -0.98);
        seg(270, 1530, 360, 1510, 2, -0.98);
        seg(360, 1510, 740, 1510, 2, -1.00);
        seg(740, 1510, 830, 1530, 2, -0.98);
        w.stageL = 270, w.stageR = 3120, w.mainY = 1850;
        const bot::Segment island = w.segs[2];
        const bot::Segment plat = w.segs[10];
        auto cell = [](double t) { return t < 0 ? std::string("-") : std::to_string(static_cast<int>(t)); };
        std::printf("transit-test: target island 2640..3120 y 1270. jump from the ground + N air jumps (landing ms, - = does not land)\n");
        for (int x = 1800; x <= 2420; x += 60) {
            bot::PState s;
            s.x = x, s.y = 1850, s.grounded = true;
            std::printf("  ground x %4d:", x);
            for (int j = 0; j <= 2; ++j) std::printf("  %d air: %6s", j, cell(bot::Brain::reachSegMs(w, s, j, true, 2947.0, island)).c_str());
            std::printf("\n");
        }
        std::printf("swing point in the log, in the air (2418, y) v(0, vy), right held, N air jumps:\n");
        for (int y = 1100; y <= 1850; y += 75) {
            for (const double vy : {-500.0, 0.0, 600.0}) {
                bot::PState s;
                s.x = 2418, s.y = y, s.vx = 0, s.vy = vy;
                std::printf("  (2418,%4d) vy %5.0f:", y, vy);
                for (int j = 0; j <= 2; ++j) std::printf("  %d: %6s", j, cell(bot::Brain::reachSegMs(w, s, j, false, 2947.0, island)).c_str());
                std::printf("\n");
            }
        }
        for (const double y0 : {1250.0, 1625.0}) {
            bot::PState s;
            s.x = 2418, s.y = y0, s.vx = 0, s.vy = 0;
            std::vector<bot::PathPt> tr;
            const double t = bot::Brain::reachSegMs(w, s, 1, false, 2947.0, island, 30.0, &tr);
            std::printf("trace (2418,%.0f) vy 0, 1 air jump -> %.0f:\n", y0, t);
            for (std::size_t i = 0; i < tr.size(); i += 4)
                std::printf("  t %4.0f (%5.0f,%5.0f) v(%5.0f,%5.0f) ground %d\n", tr[i].tMs, tr[i].x, tr[i].y, tr[i].vx, tr[i].vy, tr[i].grounded ? 1 : 0);
            if (!tr.empty()) std::printf("  last (%5.0f,%5.0f) v(%5.0f,%5.0f) ground %d\n", tr.back().x, tr.back().y, tr.back().vx, tr.back().vy, tr.back().grounded ? 1 : 0);
        }
        std::printf("soft platform 1400..1760 y 1180, jump from the ground:\n");
        for (int x = 1300; x <= 1900; x += 100) {
            bot::PState s;
            s.x = x, s.y = 1850, s.grounded = true;
            const int hold = x < 1580 ? 1 : -1;
            std::printf("  ground x %4d hold %+d:", x, hold);
            for (int j = 0; j <= 2; ++j) std::printf("  %d: %6s", j, cell(bot::Brain::reachSegMs(w, s, j, true, 1580.0 + 0.0 * hold, plat)).c_str());
            std::printf("\n");
        }
        return 0;
    }

    // --edge-test : edge return calculation (Brain::canReturn) offline. Map: the segments from the 2026-12-06 Bot Group log
    // (ground 540..2240 y=1850, walls at 540/2240 below it). For each (out, down) the minimum air jumps required.
    if (args.flag("edge-test")) {
        bot::World w;
        w.ok = true;
        w.camL = -995, w.camR = 3775, w.camT = 329, w.camB = 3012;
        w.killL = w.killR = w.killT = 900, w.killB = 700;
        auto seg = [&](double x1, double y1, double x2, double y2, unsigned type, double ny) {
            bot::Segment s;
            s.x1 = x1, s.y1 = y1, s.x2 = x2, s.y2 = y2, s.type = type, s.ny = ny;
            w.segs.push_back(s);
        };
        seg(1390, 2480, 2240, 2200, 1, 0.95);
        seg(2240, 2200, 2240, 1850, 1, 0.0);
        seg(540, 1850, 2240, 1850, 1, -1.0);
        seg(540, 1850, 540, 2200, 1, 0.0);
        seg(540, 2200, 1390, 2480, 1, 0.95);
        w.stageL = 540, w.stageR = 2240, w.mainY = 1850;
        auto need = [&](double x, double y, double vx, double vy) -> int {
            bot::PState s;
            s.x = x, s.y = y, s.vx = vx, s.vy = vy;
            for (int j = 0; j <= 2; ++j)
                if (bot::Brain::canReturn(w, s, j)) return j;
            return -1;
        };
        std::printf("edge-test: left edge 540, ground 1850. cell = minimum air jumps required (- = cannot return)\n");
        std::printf("v=(0,0)      out:");
        for (int o = 0; o <= 700; o += 50) std::printf("%5d", o);
        std::printf("\n");
        for (int d = -200; d <= 500; d += 50) {
            std::printf("down %4d          ", d);
            for (int o = 0; o <= 700; o += 50) {
                const int n = need(540 - o - 1, 1850 + d, 0, 0);
                std::printf("%5s", n < 0 ? "-" : std::to_string(n).c_str());
            }
            std::printf("\n");
        }
        std::printf("v=(0,+600) falling:\n");
        for (int d = -200; d <= 500; d += 50) {
            std::printf("down %4d          ", d);
            for (int o = 0; o <= 700; o += 50) {
                const int n = need(540 - o - 1, 1850 + d, 0, 600);
                std::printf("%5s", n < 0 ? "-" : std::to_string(n).c_str());
            }
            std::printf("\n");
        }
        // The cancellation in the log: (419,1853) v(-117,120), after 450 ms ballistic with 1 jump.
        bot::PState s0;
        s0.x = 419, s0.y = 1853, s0.vx = -117, s0.vy = 120;
        std::vector<bot::PathPt> p;
        bot::predictPath(s0, w, 29, p);
        const bot::PathPt& f = p.back();
        std::printf("cancellation example: after 450 ms (%.0f,%.0f) v(%.0f,%.0f) -> required %d jumps (now: %d)\n", f.x, f.y,
                    f.vx, f.vy, need(f.x, f.y, f.vx, f.vy), need(419, 1853, -117, 120));
        bot::PState s1;
        s1.x = f.x, s1.y = f.y, s1.vx = f.vx, s1.vy = f.vy, s1.holdX = 1;
        bot::jumpPath(s1, w, 56, p);
        for (std::size_t i = 0; i < p.size(); i += 4)
            std::printf("  jump t=%4.0f (%.0f,%.0f) v(%.0f,%.0f)%s\n", p[i].tMs, p[i].x, p[i].y, p[i].vx, p[i].vy,
                        p[i].grounded ? " GROUNDED" : "");
        // Two-island map (2026-12-06 Secilmis match log): left 330..1330 y=1850, main 1800..3020 y=2120, a gap in between.
        bot::World w2;
        w2.ok = true;
        w2.camL = -981, w2.camR = 4539, w2.camT = 447, w2.camB = 3552;
        w2.killL = 796, w2.killR = 700, w2.killT = 966, w2.killB = 950;
        auto seg2 = [&](double x1, double y1, double x2, double y2, unsigned type, double ny) {
            bot::Segment s;
            s.x1 = x1, s.y1 = y1, s.x2 = x2, s.y2 = y2, s.type = type, s.ny = ny;
            w2.segs.push_back(s);
        };
        seg2(1800, 3050, 2080, 3050, 1, 1.0);
        seg2(1800, 2120, 1800, 3050, 1, 0.0);
        seg2(1800, 2120, 3020, 2120, 1, -1.0);
        seg2(3020, 2120, 3020, 2540, 1, 0.0);
        seg2(2080, 3050, 3020, 2540, 1, 0.88);
        seg2(330, 1850, 1330, 1850, 1, -1.0);
        seg2(1330, 1850, 1330, 2780, 1, 0.0);
        seg2(1090, 2780, 1330, 2780, 1, 1.0);
        seg2(330, 2250, 1090, 2780, 1, 0.82);
        seg2(330, 1850, 330, 2250, 1, 0.0);
        seg2(1920, 1540, 2630, 1540, 2, -1.0);
        w2.stageL = 330, w2.stageR = 3020, w2.mainY = 2120, w2.mainL = 1800, w2.mainR = 3020;
        std::printf("two islands: (x,y,vx,vy,jumps) -> direction (landing ms) | old rule direction (stage center 1675)\n");
        const double cases[][5] = {{1675, 2000, 0, 300, 2}, {1675, 2300, 0, 900, 1}, {1500, 1900, 200, 500, 1},
                                   {1700, 2200, -100, 800, 0}, {1400, 2400, 0, 1200, 2}, {3200, 2300, 600, 500, 2},
                                   {200, 2000, -400, 400, 2}, {1600, 2600, 0, 1400, 1}};
        for (const auto& c : cases) {
            bot::PState s;
            s.x = c[0], s.y = c[1], s.vx = c[2], s.vy = c[3];
            double land = -1.0;
            const int d = bot::Brain::recoverDir(w2, s, static_cast<int>(c[4]), 0, &land);
            std::printf("  (%5.0f,%5.0f) v(%5.0f,%5.0f) j%.0f -> %+d (%.0f ms) | old %+d\n", c[0], c[1], c[2], c[3], c[4],
                        d, land, c[0] < 1675 ? 1 : -1);
        }
        // v8.36: box map (2026-12-06 ranked, 49% KO): ground 200..2000 y=1850, box base y=2450 (ceiling).
        bot::World w3;
        w3.ok = true;
        w3.camL = -1364, w3.camR = 3564, w3.camT = 278, w3.camB = 3050;
        w3.killL = 700, w3.killR = 700, w3.killT = 800, w3.killB = 850;
        auto seg3 = [&](double x1, double y1, double x2, double y2, unsigned type, double ny) {
            bot::Segment s;
            s.x1 = x1, s.y1 = y1, s.x2 = x2, s.y2 = y2, s.type = type, s.ny = ny;
            w3.segs.push_back(s);
        };
        seg3(200, 1850, 200, 2450, 1, 0.0);
        seg3(200, 1850, 2000, 1850, 1, -1.0);
        seg3(2000, 1850, 2000, 2450, 1, 0.0);
        seg3(200, 2450, 2000, 2450, 1, 1.0);
        seg3(200, 1500, 760, 1500, 2, -1.0);
        seg3(1440, 1500, 2000, 1500, 2, -1.0);
        seg3(820, 1150, 1380, 1150, 2, -1.0);
        w3.stageL = 200, w3.stageR = 2000, w3.mainY = 1850, w3.mainL = 200, w3.mainR = 2000;
        std::printf("box map (base 2450): (x,y,vx,vy,jumps) -> direction (landing ms) | left / right landing ms\n");
        const double cases3[][6] = {{28, 1920, 0, 1423, 2, 0}, {28, 2229, 0, 1680, 2, 0}, {33, 2364, 167, 1680, 2, 0},
                                    {122, 2686, 712, 1680, 2, 0}, {323, 3143, 322, 1680, 2, 0},
                                    {159, 2704, 212, -1230, 1, 0}, {355, 2571, -189, 0, 0, 0}, {16, 1667, -36, 963, 2, 0},
                                    {190, 2821, 939, 1680, 2, 0}, {24, 1735, 131, 1112, 2, 0}};
        for (const auto& c : cases3) {
            bot::PState s;
            s.x = c[0], s.y = c[1], s.vx = c[2], s.vy = c[3];
            double land = -1.0;
            const int d = bot::Brain::recoverDir(w3, s, static_cast<int>(c[4]), 0, &land);
            std::printf("  (%5.0f,%5.0f) v(%5.0f,%5.0f) j%.0f -> %+d (%.0f ms) | left %.0f right %.0f\n", c[0], c[1], c[2],
                        c[3], c[4], d, land, bot::Brain::returnMs(w3, s, static_cast<int>(c[4]), -1),
                        bot::Brain::returnMs(w3, s, static_cast<int>(c[4]), 1));
        }
        // Edge attack budget: attack start (24,1735) v(131,1112), 2 jumps; Spear NAir 736 + 50 ms.
        for (const double dur : {450.0, 786.0}) {
            bot::PState a;
            a.x = 24, a.y = 1735, a.vx = 131, a.vy = 1112;
            std::vector<bot::PathPt> ap;
            bot::predictPath(a, w3, static_cast<int>(dur / 16.0), ap);
            bot::PState fz = a;
            fz.x = ap.back().x, fz.y = ap.back().y, fz.vx = ap.back().vx, fz.vy = ap.back().vy;
            std::printf("edge attack budget %.0f ms: after (%.0f,%.0f) v(%.0f,%.0f) -> with 1 jump %s, with 2 %s\n", dur,
                        fz.x, fz.y, fz.vx, fz.vy, bot::Brain::canReturn(w3, fz, 1) ? "returns" : "CANNOT RETURN",
                        bot::Brain::canReturn(w3, fz, 2) ? "returns" : "CANNOT RETURN");
        }
        return 0;
    }

    // --esp-test=FILE.png [--esp-bg=BACKGROUND.png] : draws the in-game ESP into a PNG with a synthetic frame (no game needed).
    if (const auto out = args.flag("esp-test")) {
        vis::Frame f;
        f.live = true;
        f.botOn = true;
        f.worldOk = true;
        f.gcamOk = true;
        f.gcx = 105, f.gcy = 1058.5, f.gcw = 2511.1, f.gch = 1412.5;  // 2026-12-06 Small Brawlhaven measurement
        f.dL = -500, f.dR = 2560, f.dT = 600, f.dB = 2400;
        f.me = {true, 1180, 1850, 620, 0, 1, true, false, false, false, 42, 0, "Scythe"};
        f.me.airJumpsUsed = 0, f.me.recoveryUsed = 0;
        f.opp = {true, 1500, 1700, -180, 260, -1, false, true, false, false, 137, 383, "Hammer"};
        f.opp.airJumpsUsed = 1, f.opp.recoveryUsed = 0, f.opp.stunLeftMs = 412, f.opp.cpu = true;
        vis::Fighter third = {true, 2900, 1500, 0, 0, 1, false, false, false, true, 231, 0, "Bow"};
        third.airJumpsUsed = 2, third.recoveryUsed = 1;
        f.foes = {f.opp, third};
        f.caps = {{1420, 1640, 1450, 1640, 55, vis::kOppHit, 0, false},
                  {1330, 1700, 1380, 1700, 60, vis::kOppHit, 64, false},
                  {1250, 1760, 1310, 1760, 62, vis::kOppHit, 128, true},
                  {1240, 1780, 1300, 1780, 64, vis::kOppHit, 176, true},
                  {1250, 1790, 1330, 1790, 50, vis::kMyHit, 96, false}};
        for (int i = 1; i <= 40; ++i) {
            f.mePath.push_back({1180 + 9.9 * i, 1850, false});
            f.oppPath.push_back({1500 - 2.9 * i, std::min(1850.0, 1700 + 4.2 * i + 0.11 * i * i), i < 12});
        }
        f.items = {{1900, 1850, true, "WeaponCrate"}, {800, 1850, false, "vStickyBomb"}};
        f.thPending = f.thGate = true;
        f.simKnown = true;
        f.tFirst = 128, f.tLast = 176;
        f.state = "escape";
        f.why = "evade first, dodge in reserve (sim, power 383): back dash, gap 96";
        f.open = "bait";
        vis::EspOptions eo;
        std::string err;
        const std::wstring bg = args.flag("esp-bg") ? strs::widen(*args.flag("esp-bg")) : L"";
        const bool ok = vis::Esp::renderTest(f, eo, bg, 1920, 1080, strs::widen(*out), err);
        std::printf("esp-test: %s %s\n", ok ? "written" : "COULD NOT WRITE", err.c_str());
        return ok ? 0 : 1;
    }

    // Config path: --config=PATH, otherwise the first positional (if not probe), otherwise the default.
    std::string cfgPath = "nbot.cfg";
    if (const auto p = args.flag("config")) {
        cfgPath = *p;
    } else if (!args.positional.empty() && args.positional[0] != "probe") {
        cfgPath = args.positional[0];
    }

    Config cfg;
    std::string err;
    const bool cfgOk = cfg.load(cfgPath, err);

    const bool probeMode = !args.positional.empty() && args.positional[0] == "probe";

    if (!cfgOk) {
        if (!probeMode) {
            LOGE("%s", err.c_str());
            printUsage();
            return 1;
        }
        // Config is not required in probe mode: --process is enough.
        LOGW("%s (probe mode can run without a config, pass --process)", err.c_str());
    } else {
        LOGI("config: %s", cfgPath.c_str());
    }

    // --assist-replay=FILE|FOLDER (v8.60 bench): for every candidate move in the frames of kayit/*.csv, the live assist's prediction
    // (path model) and the hit against the real future in the recording. --out=CSV (default assist_bench.csv), --stride=N frames.
    // In old recordings without map segments the ground = stageL..stageR / mainY (no platforms) [ASSUMPTION].
    // If the facing direction is not in the recording, from the sign of the horizontal velocity (|vx| > 30) [ASSUMPTION]. Frames with an empty weapon name / Unarmed are skipped.
    if (args.flag("assist-replay")) {
        namespace fs = std::filesystem;
        const fs::path src = *args.flag("assist-replay");
        std::vector<fs::path> files;
        if (fs::is_directory(src)) {
            for (const auto& e : fs::directory_iterator(src)) {
                if (e.path().extension() == ".csv" && e.path().filename().string().rfind("rec-", 0) == 0)
                    files.push_back(e.path());
            }
            std::sort(files.begin(), files.end());
        } else {
            files.push_back(src);
        }
        const std::string outPath = args.flag("out").value_or("assist_bench.csv");
        const int stride = std::max(1, std::atoi(args.flag("stride").value_or("2").c_str()));
        std::FILE* fo = std::fopen(outPath.c_str(), "wb");
        if (fo == nullptr) {
            std::printf("could not open output: %s\n", outPath.c_str());
            return 1;
        }
        std::fputs("file,t,weapon,power,kind,air,face,frame,tP,tR,tT,dodged,horizon,prx,pry,dx,dy,me_vx,me_vy,op_vx,op_vy,"
                   "op_gr,op_dodge,op_dcd,op_hs,op_st,op_cpu,op_atk,op_dmg,need,me_face,pC,hx,hy,segs\n",
                   fo);
        Process tp;
        bot::Controller ctl(tp, cfg);
        long long frames = 0, rowsOut = 0;
        for (const fs::path& fp : files) {
            std::ifstream f(fp, std::ios::binary);
            if (!f) continue;
            std::string line;
            std::vector<std::string> head;
            std::map<std::string, int> col;
            std::map<std::string, std::vector<bot::Segment>> segsBy;
            std::vector<std::vector<std::string>> rows;
            auto split = [](const std::string& l) {
                std::vector<std::string> v;
                std::string cur;
                for (char c : l) {
                    if (c == '\r') continue;
                    if (c == ',') {
                        v.push_back(cur);
                        cur.clear();
                    } else {
                        cur.push_back(c);
                    }
                }
                v.push_back(cur);
                return v;
            };
            while (std::getline(f, line)) {
                if (line.empty()) continue;
                if (line.rfind("#seg,", 0) == 0) {
                    const auto v = split(line);
                    if (v.size() >= 8) {
                        bot::Segment g;
                        g.x1 = std::atof(v[2].c_str());
                        g.y1 = std::atof(v[3].c_str());
                        g.x2 = std::atof(v[4].c_str());
                        g.y2 = std::atof(v[5].c_str());
                        g.type = static_cast<std::uint32_t>(std::atof(v[6].c_str()));
                        g.ny = std::atof(v[7].c_str());
                        segsBy[v[1]].push_back(g);
                    }
                    continue;
                }
                if (head.empty()) {
                    head = split(line);
                    for (int i = 0; i < static_cast<int>(head.size()); ++i) col[head[i]] = i;
                    continue;
                }
                rows.push_back(split(line));
            }
            if (head.empty() || rows.size() < 10) continue;
            auto ci = [&](const char* n) {
                const auto it = col.find(n);
                return it == col.end() ? -1 : it->second;
            };
            const int cT = ci("t"), cLv = ci("level"), cSL = ci("stageL"), cSR = ci("stageR"), cMY = ci("mainY"),
                      cN = ci("n_opp");
            auto num = [](const std::vector<std::string>& r, int c) {
                return c >= 0 && c < static_cast<int>(r.size()) ? std::atof(r[c].c_str()) : 0.0;
            };
            auto str = [](const std::vector<std::string>& r, int c) {
                return c >= 0 && c < static_cast<int>(r.size()) ? r[c] : std::string();
            };
            const std::string pre[2] = {"me_", "op_"};
            int cc[2][16];
            const char* fields[16] = {"x", "y", "vx", "vy", "gr", "st", "hs", "dodge", "dcd", "jumps", "rec", "cpu",
                                      "atk", "dmg", "wep", "face"};
            for (int s = 0; s < 2; ++s) {
                for (int k = 0; k < 16; ++k) cc[s][k] = ci((pre[s] + fields[k]).c_str());
            }
            const int cHx = ci("hx"), cHy = ci("hy"), cHero = ci("me_hero");
            if (cT < 0 || cc[0][0] < 0 || cc[1][0] < 0) continue;
            auto body = [&](const std::vector<std::string>& r, int s, int faceGuess) {
                bot::Body b;
                b.ok = true;
                b.x = num(r, cc[s][0]);
                b.y = num(r, cc[s][1]);
                b.vx = num(r, cc[s][2]);
                b.vy = num(r, cc[s][3]);
                b.velKnown = true;
                b.grounded = num(r, cc[s][4]) != 0.0;
                b.state = static_cast<int>(num(r, cc[s][5]));
                b.hitstun = num(r, cc[s][6]) != 0.0;
                b.dodgeKnown = true;
                b.dodging = num(r, cc[s][7]) != 0.0;
                b.dodgeCd = num(r, cc[s][8]) != 0.0;
                b.airJumpsUsed = static_cast<int>(num(r, cc[s][9]));
                b.recoveryUsed = static_cast<int>(num(r, cc[s][10]));
                b.cpu = num(r, cc[s][11]) != 0.0;
                b.attack = static_cast<std::uint32_t>(num(r, cc[s][12]));
                b.damage = num(r, cc[s][13]);
                b.weapon = str(r, cc[s][14]);
                const int fc = static_cast<int>(num(r, cc[s][15]));
                b.facing = fc != 0 ? fc : faceGuess;
                b.facingKnown = true;
                return b;
            };
            int meFace = 1;
            std::string buf;
            const std::string fname = fp.filename().string();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto& r = rows[i];
                const double vx = num(r, cc[0][2]);
                if (std::fabs(vx) > 30.0) meFace = vx > 0 ? 1 : -1;
                if (i % static_cast<std::size_t>(stride) != 0) continue;
                if (cN >= 0 && num(r, cN) != 1.0) continue;
                bot::Body me = body(r, 0, meFace);
                bot::Body op = body(r, 1, 1);
                if (cHero >= 0) me.heroId = static_cast<std::uint32_t>(num(r, cHero));
                if (me.weapon.empty() || me.weapon == "Unarmed" || me.state != 0 || me.hitstun || me.dodging ||
                    me.attack != 0)
                    continue;
                if (op.state != 0 && op.state != 6) continue;
                if (std::fabs(op.x - me.x) > 700.0 || std::fabs(op.y - me.y) > 600.0) continue;
                // real future: same level, gapless (<= 60 ms), up to 1250 ms
                const double t0 = num(r, cT);
                const std::string lv = str(r, cLv);
                std::vector<bot::PathPt> meT, opT;
                std::vector<std::uint8_t> opD;
                double prevT = t0;
                for (std::size_t j = i + 1; j < rows.size(); ++j) {
                    const auto& q = rows[j];
                    const double tj = num(q, cT);
                    if (tj - prevT > 60.0 || str(q, cLv) != lv || tj - t0 > 1250.0) break;
                    prevT = tj;
                    bot::PathPt a, b;
                    a.tMs = b.tMs = tj - t0;
                    a.x = num(q, cc[0][0]);
                    a.y = num(q, cc[0][1]);
                    a.vx = num(q, cc[0][2]);
                    a.vy = num(q, cc[0][3]);
                    a.grounded = num(q, cc[0][4]) != 0.0;
                    b.x = num(q, cc[1][0]);
                    b.y = num(q, cc[1][1]);
                    b.vx = num(q, cc[1][2]);
                    b.vy = num(q, cc[1][3]);
                    b.grounded = num(q, cc[1][4]) != 0.0;
                    meT.push_back(a);
                    opT.push_back(b);
                    opD.push_back(num(q, cc[1][7]) != 0.0 || (num(q, cc[1][5]) != 0.0 && num(q, cc[1][5]) != 6.0) ? 1 : 0);
                }
                if (opT.size() < 8) continue;
                bot::World w;
                w.ok = true;
                w.stageL = num(r, cSL);
                w.stageR = num(r, cSR);
                w.mainY = num(r, cMY);
                const auto sit = segsBy.find(lv);
                const bool hasSegs = sit != segsBy.end();
                if (hasSegs) w.segs = sit->second;
                std::string ev;
                ctl.assistEval(t0, me, op, w, meT, opT, opD, ev);
                ++frames;
                // add to the rows: file + user direction + segment flag
                std::size_t p0 = 0;
                const std::string tail = "," + str(r, cHx) + "," + str(r, cHy) + "," + (hasSegs ? "1" : "0");
                while (p0 < ev.size()) {
                    const std::size_t p1 = ev.find('\n', p0);
                    if (p1 == std::string::npos) break;
                    buf += fname;
                    buf.push_back(',');
                    buf.append(ev, p0, p1 - p0);
                    buf += tail;
                    buf.push_back('\n');
                    ++rowsOut;
                    p0 = p1 + 1;
                }
                if (buf.size() > (1u << 20)) {
                    std::fwrite(buf.data(), 1, buf.size(), fo);
                    buf.clear();
                }
            }
            std::fwrite(buf.data(), 1, buf.size(), fo);
            std::printf("%s: %zu rows read\n", fname.c_str(), rows.size());
        }
        std::fclose(fo);
        std::printf("assist-replay: %lld frames, %lld candidate rows -> %s\n", frames, rowsOut, outPath.c_str());
        return 0;
    }

    // --assist-test=1 : v8.55 auto attack decision offline (Viking / Sword, flat ground 740..2420 y 1850).
    // Run from the build folder with --process=none.exe: the tables (bot_*.csv) are read from build. No keys are sent.
    if (args.flag("assist-test")) {
        bot::World w;
        w.ok = true;
        w.camL = -930, w.camR = 3812, w.camT = -2, w.camB = 3032;
        w.killL = 800, w.killR = 1050, w.killT = 800, w.killB = 850;
        auto seg = [&](double x1, double y1, double x2, double y2, unsigned type, double ny) {
            bot::Segment s;
            s.x1 = x1, s.y1 = y1, s.x2 = x2, s.y2 = y2, s.type = type, s.ny = ny;
            w.segs.push_back(s);
        };
        seg(740, 2380, 2420, 2380, 1, 1.00);
        seg(2420, 1850, 2420, 2380, 1, 0.00);
        seg(740, 1850, 2420, 1850, 1, -1.00);
        seg(740, 1850, 740, 2380, 1, 0.00);
        w.stageL = 740, w.stageR = 2420, w.mainY = 1850;
        Process tp;
        bot::Controller ctl(tp, cfg);
        auto body = [](double x, double y, int face, bool ground) {
            bot::Body b;
            b.ok = true;
            b.x = x, b.y = y;
            b.velKnown = true;
            b.grounded = ground;
            b.facing = face;
            b.facingKnown = true;
            b.airJumpsUsed = 0;
            b.recoveryUsed = 0;
            b.heroId = 3;  // Viking
            b.weapon = "Sword";
            b.dodgeKnown = true;
            b.damage = 40.0;
            return b;
        };
        const char* dirs[] = {"none", "right", "left", "down", "up", "right+down"};
        const int dx[] = {0, 1, -1, 0, 0, 1}, dy[] = {0, 0, 0, -1, 1, -1};
        double now = 100000.0;
        std::printf("assist-test: me x 1500 y 1850 facing right (Viking, Sword). row = opponent position, column = held direction\n");
        for (const auto& c : std::vector<std::array<double, 3>>{{1620, 1850, 1}, {1700, 1850, 1}, {1800, 1850, 1},
                                                               {2000, 1850, 1}, {1380, 1850, 1}, {1500, 1700, 0},
                                                               {1560, 1700, 0}}) {
            const bot::Body me = body(1500, 1850, 1, true);
            bot::Body op = body(c[0], c[1], -1, c[2] > 0.5);
            op.heroId = 3;
            std::printf("  opponent x %.0f y %.0f %s\n", c[0], c[1], c[2] > 0.5 ? "grounded" : "airborne");
            for (int i = 0; i < 6; ++i) {
                now += 1000.0;
                const std::string r = ctl.assistProbe(now, me, op, w, dx[i], dy[i]);
                std::printf("    %-9s -> %s\n", dirs[i], r.substr(0, 110).c_str());
            }
        }
        // v8.63: the opponent's dodge is on cooldown (in the cases above it is ready: the ready-dodge gate does not press).
        for (const double cx : {1620.0, 1700.0, 1380.0}) {
            const bot::Body me = body(1500, 1850, 1, true);
            bot::Body op = body(cx, 1850, -1, true);
            op.dodgeCd = true;
            std::printf("  opponent x %.0f grounded, its dodge on cooldown\n", cx);
            for (int i = 0; i < 3; ++i) {
                now += 1000.0;
                const std::string r = ctl.assistProbe(now, me, op, w, dx[i], dy[i]);
                std::printf("    %-9s -> %s\n", dirs[i], r.c_str());
            }
        }
        // v8.57: me in the air (y 1600), opponent on the ground below; damage 40 / 250 (KO threshold).
        for (const double dmg : {40.0, 250.0}) {
            for (const auto& c : std::vector<std::array<double, 2>>{{1500, 1850}, {1560, 1850}, {1700, 1850}}) {
                bot::Body me = body(1500, 1600, 1, false);
                me.vx = 0.0, me.vy = 0.0;
                bot::Body op = body(c[0], c[1], -1, true);
                op.damage = dmg;
                std::printf("  me airborne x 1500 y 1600 | opponent x %.0f y %.0f grounded, damage %.0f\n", c[0], c[1], dmg);
                for (int i = 0; i < 6; ++i) {
                    now += 1000.0;
                    const std::string r = ctl.assistProbe(now, me, op, w, dx[i], dy[i]);
                    std::printf("    %-9s -> %s\n", dirs[i], r.substr(0, 110).c_str());
                }
            }
        }
        // Same positions on the ground, damage 250: heavy only for KO
        for (const auto& c : std::vector<std::array<double, 2>>{{1620, 1850}, {1700, 1850}}) {
            const bot::Body me = body(1500, 1850, 1, true);
            bot::Body op = body(c[0], c[1], -1, true);
            op.damage = 250.0;
            std::printf("  me grounded | opponent x %.0f grounded, damage 250\n", c[0]);
            for (int i = 0; i < 5; ++i) {
                now += 1000.0;
                const std::string r = ctl.assistProbe(now, me, op, w, dx[i], dy[i]);
                std::printf("    %-9s -> %s\n", dirs[i], r.substr(0, 110).c_str());
            }
        }
        return 0;
    }

    // --gui-test=FOLDER : draws every page of the control window into a PNG (no game / window needed).
    // --gui-demo=SEC : opens the real window for SEC seconds (does not steal focus). Both take a separate user file with --user=FILE.
    if (args.flag("gui-test") || args.flag("gui-demo")) {
        SettingsStore store(cfg, args.flag("user").value_or("nbot.user.cfg"));
        GuiShared gsh;
        GuiShared::Status s;
        s.attached = true;
        s.focusOk = true;
        s.input = L"keyboard (SendInput)";
        gsh.setStatus(s);
        gsh.gamePid.store(12345);
        gsh.botReady.store(true);
        gsh.espAvail.store(true);
        gsh.espOn.store(true);
        gsh.autoDodge.store(true);
        gsh.maxDistance.store(cfg.f64Or("trigger.max_distance", -1.0));
        gsh.holdMs.store(cfg.f64Or("timing.hold_ms", 80.0));
        if (const auto out = args.flag("gui-test")) {
            std::string e;
            const float sc = args.flag("scale") ? std::stof(*args.flag("scale")) : 1.f;
            const bool ok = Gui::renderTest(&gsh, &store, strs::widen(*out), sc, e);
            std::printf("gui-test: %s %s\n", ok ? "written" : "COULD NOT WRITE", e.c_str());
            return ok ? 0 : 1;
        }
        Gui gui;
        if (!gui.start(&gsh, &store, true, L"v8.63")) {
            std::printf("gui-demo: could not open the window\n");
            return 1;
        }
        ::Sleep(static_cast<DWORD>(std::stoi(*args.flag("gui-demo")) * 1000));
        gui.stop();
        return 0;
    }

    if (probeMode) return runProbe(args, cfg);
    // In normal operation the log is also written to a file; the previous run becomes .prev.log.
    ::MoveFileExW(L"nbot.log", L"nbot.prev.log", MOVEFILE_REPLACE_EXISTING);
    lg::g_file = ::_fsopen("nbot.log", "w", _SH_DENYNO);  // so it can be read while running
    LOGI("config: %s (log: nbot.log)", cfgPath.c_str());
    lg::startAsync();  // so the main loop does not block while writing to the console/file
    // v8.54: GUI settings are in nbot.user.cfg, applied over nbot.cfg (nbot.cfg is not modified).
    SettingsStore store(cfg, "nbot.user.cfg");
    if (!store.lastError().empty()) {
        LOGW("could not read user settings: %s", store.lastError().c_str());
    } else if (store.overrideCount() > 0) {
        LOGI("user settings: %zu values (nbot.user.cfg)", store.overrideCount());
    }
    GuiShared gsh;
    Gui gui;
    {
        const Config eff = store.effective();
        if (eff.boolOr("ui.enabled", true)) {
            if (gui.start(&gsh, &store, eff.boolOr("ui.start_visible", true), L"v8.63")) {
                LOGI("control window on (F7 show / hide)");
            } else {
                LOGW("could not open the control window, hotkeys only");
            }
        }
    }
    int rc = 0;
    for (bool first = true;; first = false) {
        const Config eff = store.effective();
        rc = runAutoDodge(eff, store, gsh, gui, first);
        if (rc != kRestartRc || g_quit) break;
        store.clearRestart();
        LOGI("---- restart (same process, new settings) ----");
    }
    gui.stop();
    if (rc == kRestartRc) rc = 0;
    lg::stopAsync();
    if (lg::g_file != nullptr) {
        std::fclose(lg::g_file);
        lg::g_file = nullptr;
    }
    return rc;
}
