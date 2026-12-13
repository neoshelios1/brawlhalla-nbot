#include "Probe.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <vector>

#include "GamepadInput.hpp"
#include "Input.hpp"
#include "Log.hpp"
#include "Strings.hpp"

namespace probe {

namespace {

bool looksLikeRealFloat(double v) {
    if (!std::isfinite(v)) return false;
    if (v == 0.0) return true;
    const double a = std::fabs(v);
    return a > 1.0e-6 && a < 1.0e9;
}

std::string hexPtr(std::uintptr_t p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(p));
    return buf;
}

} // namespace

std::optional<ValueType> parseType(const std::string& s) {
    if (s == "i32" || s == "int" || s == "int32") return ValueType::I32;
    if (s == "u32" || s == "uint32") return ValueType::U32;
    if (s == "f32" || s == "float") return ValueType::F32;
    if (s == "f64" || s == "double") return ValueType::F64;
    if (s == "ptr" || s == "pointer") return ValueType::Ptr;
    return std::nullopt;
}

const char* typeName(ValueType t) {
    switch (t) {
        case ValueType::I32: return "i32";
        case ValueType::U32: return "u32";
        case ValueType::F32: return "f32";
        case ValueType::F64: return "f64";
        case ValueType::Ptr: return "ptr";
    }
    return "?";
}

std::size_t typeSize(ValueType t, int pointerSize) {
    switch (t) {
        case ValueType::I32:
        case ValueType::U32:
        case ValueType::F32: return 4;
        case ValueType::F64: return 8;
        case ValueType::Ptr: return (pointerSize == 4) ? 4u : 8u;
    }
    return 4;
}

std::string formatValue(ValueType t, const unsigned char* buf, int pointerSize) {
    char out[64];
    switch (t) {
        case ValueType::I32: {
            std::int32_t v{};
            std::memcpy(&v, buf, sizeof(v));
            std::snprintf(out, sizeof(out), "%d (0x%08X)", v, static_cast<unsigned>(v));
            return out;
        }
        case ValueType::U32: {
            std::uint32_t v{};
            std::memcpy(&v, buf, sizeof(v));
            std::snprintf(out, sizeof(out), "%u (0x%08X)", v, v);
            return out;
        }
        case ValueType::F32: {
            float v{};
            std::memcpy(&v, buf, sizeof(v));
            std::snprintf(out, sizeof(out), "%.4f", static_cast<double>(v));
            return out;
        }
        case ValueType::F64: {
            double v{};
            std::memcpy(&v, buf, sizeof(v));
            std::snprintf(out, sizeof(out), "%.6f", v);
            return out;
        }
        case ValueType::Ptr: {
            if (pointerSize == 4) {
                std::uint32_t v{};
                std::memcpy(&v, buf, sizeof(v));
                std::snprintf(out, sizeof(out), "0x%08X", v);
            } else {
                std::uint64_t v{};
                std::memcpy(&v, buf, sizeof(v));
                std::snprintf(out, sizeof(out), "0x%016llX", static_cast<unsigned long long>(v));
            }
            return out;
        }
    }
    return "?";
}

int runKeyTest(const Process& proc, std::uint16_t vk, double holdMs, int count, double gapMs,
               bool useScancode) {
    std::printf("\n" "key test: vk=0x%02X  hold=%.0f ms  %d times  gap %.0f ms  mode=%s" "\n",
                vk, holdMs, count, gapMs, useScancode ? "scancode" : "vk");
    std::fflush(stdout);

    for (int i = 0; i < 200 && !input::isForeground(proc.pid()); ++i) {
        if (i == 0) {
            std::printf("game is not in the foreground, waiting..." "\n");
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!input::isForeground(proc.pid())) {
        LOGE("game did not come to the foreground, no key sent");
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));

    input::HeldKeys keys;
    for (int i = 0; i < count; ++i) {
        if (!input::isForeground(proc.pid())) {
            LOGW("focus lost, stopped");
            break;
        }
        const double t = lg::elapsed_ms();
        input::sendKeyEx(vk, true, useScancode);
        std::this_thread::sleep_for(
            std::chrono::milliseconds(static_cast<long long>(holdMs)));
        input::sendKeyEx(vk, false, useScancode);
        std::printf("[%9.1f] press %d/%d" "\n", t, i + 1, count);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(gapMs)));
    }
    std::printf("done" "\n");
    std::fflush(stdout);
    return 0;
}

int runPadCheck() {
    // xinput1_4.dll is loaded dynamically: the same version the game loads.
    HMODULE xi = ::LoadLibraryW(L"xinput1_4.dll");
    if (xi == nullptr) xi = ::LoadLibraryW(L"xinput1_3.dll");
    if (xi == nullptr) {
        LOGE("could not load the xinput dll");
        return 1;
    }
    struct XIGamepad {
        unsigned short wButtons;
        unsigned char bLeftTrigger, bRightTrigger;
        short sThumbLX, sThumbLY, sThumbRX, sThumbRY;
    };
    struct XIState {
        unsigned long dwPacketNumber;
        XIGamepad Gamepad;
    };
    using GetStateFn = unsigned long(__stdcall*)(unsigned long, XIState*);
    auto getState = reinterpret_cast<GetStateFn>(
        reinterpret_cast<void*>(::GetProcAddress(xi, "XInputGetState")));
    if (getState == nullptr) {
        LOGE("XInputGetState not found");
        return 1;
    }

    std::printf("\n" "--- before the pad is plugged in ---" "\n");
    for (unsigned long i = 0; i < 4; ++i) {
        XIState st{};
        const unsigned long rc = getState(i, &st);
        std::printf("  slot %lu: %s" "\n", i, rc == 0 ? "FULL" : "empty");
    }

    GamepadInput pad;
    std::string err;
    if (!pad.connect(err)) {
        LOGE("sanal pad acilamadi: %s", err.c_str());
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    std::printf("\n" "--- after the pad is plugged in ---" "\n");
    int padSlot = -1;
    for (unsigned long i = 0; i < 4; ++i) {
        XIState st{};
        const unsigned long rc = getState(i, &st);
        std::printf("  slot %lu: %s" "\n", i, rc == 0 ? "FULL" : "empty");
        if (rc == 0 && padSlot < 0) padSlot = static_cast<int>(i);
    }
    if (padSlot < 0) {
        std::printf("\n" "RESULT: the virtual pad is NOT VISIBLE in XInput. The game cannot see it either." "\n");
        return 0;
    }
    std::printf("\n" "virtual pad is visible in XInput slot %d" "\n", padSlot);

    // Do the buttons reflect correctly in XInput?
    const char* names[] = {"a", "b", "x", "y", "lb", "rb"};
    for (const char* n : names) {
        const std::uint16_t mask = GamepadInput::buttonFromName(n);
        pad.setButton(mask, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        XIState st{};
        getState(static_cast<unsigned long>(padSlot), &st);
        const unsigned short seen = st.Gamepad.wButtons;
        pad.setButton(mask, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        std::printf("  %-3s sent -> XInput wButtons=0x%04X  %s" "\n", n, seen,
                    (seen & mask) ? "OK" : "GORULMEDI");
    }
    for (int side = 0; side < 2; ++side) {
        pad.setTrigger(side == 1, 255);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        XIState st{};
        getState(static_cast<unsigned long>(padSlot), &st);
        pad.setTrigger(side == 1, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        std::printf("  %-3s sent -> LT=%u RT=%u  %s" "\n", side == 1 ? "rt" : "lt",
                    st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger,
                    ((side == 1 ? st.Gamepad.bRightTrigger : st.Gamepad.bLeftTrigger) > 128)
                        ? "OK"
                        : "GORULMEDI");
    }
    std::printf("\n" "If all are OK, the pad is visible through the API the game uses." "\n");
    std::fflush(stdout);
    return 0;
}

int runPadHold(double seconds, const std::string& pressButton, double everyMs) {
    const std::uint16_t mask =
        pressButton.empty() ? 0 : GamepadInput::buttonFromName(pressButton);
    if (!pressButton.empty() && mask == 0) {
        LOGE("unknown button: %s (%s)", pressButton.c_str(), GamepadInput::buttonNames());
        return 1;
    }

    GamepadInput pad;
    std::string err;
    if (!pad.connect(err)) {
        LOGE("sanal pad acilamadi: %s", err.c_str());
        return 1;
    }
    std::printf("\n" "Virtual Xbox 360 pad plugged in. It will stay alive for %.0f seconds." "\n",
                seconds);
    if (mask != 0) {
        std::printf("Button '%s' will be pressed every %.0f ms." "\n", pressButton.c_str(),
                    everyMs);
    }
    std::fflush(stdout);

    const double t0 = lg::elapsed_ms();
    int lastPrinted = -1;
    double nextPress = 1000.0;
    int presses = 0;
    while (lg::elapsed_ms() - t0 < seconds * 1000.0) {
        const double el = lg::elapsed_ms() - t0;
        const int sec = static_cast<int>(el / 1000.0);
        if (sec % 15 == 0 && sec != lastPrinted) {
            std::printf("[%4d s] pad plugged in, %d presses sent" "\n", sec, presses);
            std::fflush(stdout);
            lastPrinted = sec;
        }
        if (mask != 0 && el >= nextPress) {
            pad.setButton(mask, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            pad.setButton(mask, false);
            ++presses;
            nextPress = el + everyMs;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::printf("time is up, unplugging the pad" "\n");
    std::fflush(stdout);
    return 0;
}

int runModules(const Process& proc) {
    std::vector<ModuleInfo> mods;
    if (!proc.enumModules(mods)) {
        LOGE("could not get the module list");
        return 1;
    }

    std::printf("\ntarget pid %lu, %d-bit, %zu modules\n\n", proc.pid(), proc.pointerSize() * 8,
                mods.size());
    std::printf("%-40s %-18s %-12s %s\n", "module", "base", "size (dec)", "size (hex)");
    std::printf("%-40s %-18s %-12s %s\n", "----------------------------------------",
                "------------------", "------------", "----------");
    for (const auto& m : mods) {
        std::printf("%-40s %-18s %-12zu 0x%zX\n", strs::narrow(m.name).c_str(),
                    hexPtr(m.base).c_str(), m.size, m.size);
    }
    std::printf("\nFor the config: memory.module = <module name>, memory.module_size = <size (dec)>\n");
    std::printf("Note: size is the build identity. If the game updates, this value changes and\n"
                "     the tool detects that the offsets are invalid and shuts itself down.\n\n");
    std::fflush(stdout);
    return 0;
}

int runDump(const Process& proc, std::uintptr_t address, std::size_t length) {
    if (length < 8) length = 8;
    if (length > 4096) length = 4096;
    length = (length + 7) & ~static_cast<std::size_t>(7);

    std::vector<unsigned char> buf(length, 0);
    if (!proc.readRaw(address, buf.data(), buf.size())) {
        LOGE("could not read: %s (%zu bytes). The address may be invalid, the page uncommitted, or "
             "the object moved.",
             hexPtr(address).c_str(), buf.size());
        return 1;
    }

    std::printf("\ndump %s, %zu bytes (target %d-bit)\n", hexPtr(address).c_str(), buf.size(),
                proc.pointerSize() * 8);
    std::printf("off      | bytes                   | i32 [lo, hi]              | f32 [lo, hi]"
                "           | f64              | ptr?\n");
    std::printf("---------+-------------------------+---------------------------+--------------"
                "----------+------------------+-----\n");

    for (std::size_t off = 0; off + 8 <= buf.size(); off += 8) {
        const unsigned char* p = buf.data() + off;

        char bytes[64] = {};
        for (int i = 0; i < 8; ++i) {
            std::snprintf(bytes + i * 3, sizeof(bytes) - static_cast<std::size_t>(i) * 3, "%02X ",
                          p[i]);
        }

        std::int32_t i0{}, i1{};
        std::memcpy(&i0, p, 4);
        std::memcpy(&i1, p + 4, 4);

        float f0{}, f1{};
        std::memcpy(&f0, p, 4);
        std::memcpy(&f1, p + 4, 4);

        double d{};
        std::memcpy(&d, p, 8);

        // Implausible floats are printed as "-": so the table alignment is not broken and
        // meaningless values like 2.1e35 do not create noise.
        char f32a[16], f32b[16];
        if (looksLikeRealFloat(static_cast<double>(f0))) {
            std::snprintf(f32a, sizeof(f32a), "%10.3f", static_cast<double>(f0));
        } else {
            std::snprintf(f32a, sizeof(f32a), "%10s", "-");
        }
        if (looksLikeRealFloat(static_cast<double>(f1))) {
            std::snprintf(f32b, sizeof(f32b), "%10.3f", static_cast<double>(f1));
        } else {
            std::snprintf(f32b, sizeof(f32b), "%10s", "-");
        }
        char f32v[40];
        std::snprintf(f32v, sizeof(f32v), "%s,%s", f32a, f32b);

        char f64v[24];
        if (looksLikeRealFloat(d)) {
            std::snprintf(f64v, sizeof(f64v), "%16.4f", d);
        } else {
            std::snprintf(f64v, sizeof(f64v), "%16s", "-");
        }

        std::uintptr_t cand = 0;
        if (proc.pointerSize() == 4) {
            std::uint32_t v{};
            std::memcpy(&v, p, 4);
            cand = v;
        } else {
            std::uint64_t v{};
            std::memcpy(&v, p, 8);
            cand = static_cast<std::uintptr_t>(v);
        }
        const bool ptrLike = proc.plausiblePointer(cand);

        std::printf("+0x%04zX | %-23s | %11d,%11d | %-24s | %-16s | %s\n", off, bytes, i0, i1,
                    f32v, f64v, ptrLike ? "y" : "-");
    }

    std::printf("\nHow to read:\n");
    std::printf("  - When looking for the position, look at the f64 column (AS3 Number = double). Move the\n");
    std::printf("    character and take the dump again: the f64 that changes is X or Y.\n");
    std::printf("  - When looking for the state, look at the i32 column: a small integer that changes when attacking.\n");
    std::printf("  - The +0x.... value on the left is directly the memory.off_* value in the config\n");
    std::printf("    (if you gave the dump address as the START of the object).\n\n");
    std::fflush(stdout);
    return 0;
}

int runWatch(const Process& proc, std::uintptr_t address, ValueType type, double hz,
             double durationSec) {
    const std::size_t sz = typeSize(type, proc.pointerSize());
    if (hz <= 0.0) hz = 500.0;
    if (durationSec <= 0.0) durationSec = 60.0;
    const double periodMs = 1000.0 / hz;

    std::printf("\nwatch %s, type %s (%zu bytes), %.0f Hz, %.0f seconds\n", hexPtr(address).c_str(),
                typeName(type), sz, hz, durationSec);
    std::printf("F7 = MARK line (to mark an action), F9 = finish\n");
    std::printf("Usage: press F7, then immediately do a light attack; the first change in the log\n");
    std::printf("after MARK is that action's state value.\n\n");
    std::fflush(stdout);

    std::vector<unsigned char> cur(sz, 0), prev(sz, 0);
    bool havePrev = false;
    double lastChangeMs = 0.0;
    std::uint64_t failures = 0;
    std::uint64_t changes = 0;

    struct Stat {
        std::uint64_t count = 0;
        double firstMs = 0.0;
        double lastMs = 0.0;
    };
    std::map<std::string, Stat> seen;

    input::KeyEdge markKey(VK_F7);
    input::KeyEdge quitKey(VK_F9);

    const double t0 = lg::elapsed_ms();
    while (true) {
        const double t = lg::elapsed_ms();
        if ((t - t0) >= durationSec * 1000.0) break;
        if (quitKey.pressed()) {
            std::printf("\n[%9.1f] --- F9: finished ---\n", t - t0);
            break;
        }
        if (markKey.pressed()) {
            std::printf("[%9.1f] ========== MARK ==========\n", t - t0);
            std::fflush(stdout);
        }

        if (!proc.alive()) {
            LOGE("process closed");
            break;
        }

        if (!proc.readRaw(address, cur.data(), cur.size())) {
            ++failures;
            if (failures == 1 || failures % 500 == 0) {
                std::printf("[%9.1f] read error (#%llu) - the address may have become invalid\n",
                            t - t0, static_cast<unsigned long long>(failures));
                std::fflush(stdout);
            }
            havePrev = false;
            std::this_thread::sleep_for(
                std::chrono::microseconds(static_cast<long long>(periodMs * 1000.0)));
            continue;
        }

        const std::string text = formatValue(type, cur.data(), proc.pointerSize());
        auto& stat = seen[text];
        if (stat.count == 0) stat.firstMs = t - t0;
        stat.lastMs = t - t0;
        ++stat.count;

        if (!havePrev) {
            std::printf("[%9.1f] initial value: %s\n", t - t0, text.c_str());
            std::fflush(stdout);
            prev = cur;
            havePrev = true;
            lastChangeMs = t;
        } else if (std::memcmp(cur.data(), prev.data(), sz) != 0) {
            const std::string before = formatValue(type, prev.data(), proc.pointerSize());
            std::printf("[%9.1f] +%7.1f ms  %s  ->  %s\n", t - t0, t - lastChangeMs,
                        before.c_str(), text.c_str());
            std::fflush(stdout);
            prev = cur;
            lastChangeMs = t;
            ++changes;
        }

        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>(periodMs * 1000.0)));
    }

    std::printf("\n--- summary: %llu changes, %llu read errors, %zu distinct values ---\n",
                static_cast<unsigned long long>(changes), static_cast<unsigned long long>(failures),
                seen.size());
    std::printf("%-28s %-10s %-12s %s\n", "value", "samples", "first seen", "last seen");
    for (const auto& [text, stat] : seen) {
        std::printf("%-28s %-10llu %-12.1f %.1f\n", text.c_str(),
                    static_cast<unsigned long long>(stat.count), stat.firstMs, stat.lastMs);
    }
    std::printf("\nFor the config: memory.attack_states = <values seen during attack startup, "
                "comma-separated>\n");
    std::printf("Take only the value seen on the attack's START frame; a value seen during recovery\n"
                "would trigger dodge late.\n\n");
    std::fflush(stdout);
    return 0;
}

int runEntityScan(const Process& proc, const EntityLayout& L, std::size_t maxHits) {
    std::vector<MemRegion> regions;
    if (!proc.enumRegions(regions)) {
        LOGE("could not read memory regions");
        return 1;
    }

    std::uint64_t maxOff = L.offStore;
    maxOff = (L.offState > maxOff) ? L.offState : maxOff;
    maxOff = (L.offId > maxOff) ? L.offId : maxOff;
    maxOff = (L.offTeam > maxOff) ? L.offTeam : maxOff;
    const std::size_t need = static_cast<std::size_t>(maxOff) + 8;

    std::size_t scannedBytes = 0, hits = 0, regionsUsed = 0;
    std::printf("\nscanning %zu regions (candidate object = store ptr + plausible state/id/team)\n\n",
                regions.size());
    std::printf("%-18s %-6s %-6s %-6s %-18s %-7s| first 8 doubles in the vector\n", "object", "state",
                "id", "team", "vector", "ofs");
    std::fflush(stdout);

    std::vector<unsigned char> buf;
    for (const auto& r : regions) {
        if (r.size < need) continue;
        if (r.size > (256u << 20)) continue;  // skip extremely large regions
        buf.resize(r.size);
        if (!proc.readRaw(r.base, buf.data(), buf.size())) continue;
        ++regionsUsed;
        scannedBytes += r.size;

        for (std::size_t o = 0; o + need <= buf.size(); o += 8) {
            std::uint64_t store = 0;
            std::memcpy(&store, buf.data() + o + L.offStore, 8);
            if (!proc.plausiblePointer(static_cast<std::uintptr_t>(store))) continue;

            std::int32_t state = 0, id = 0, team = 0;
            std::memcpy(&state, buf.data() + o + L.offState, 4);
            std::memcpy(&id, buf.data() + o + L.offId, 4);
            std::memcpy(&team, buf.data() + o + L.offTeam, 4);
            if (state < 0 || state > 255) continue;
            if (id < 0 || id > 4095) continue;
            if (team < 0 || team > 8) continue;

            unsigned char peek[64]{};
            if (!proc.readRaw(static_cast<std::uintptr_t>(store), peek, sizeof(peek))) continue;

            // store + vecOff -> vector object -> it must contain a plausible coordinate.
            std::uint64_t vec = 0;
            std::memcpy(&vec, peek + static_cast<std::size_t>(L.vecOff), 8);
            if (!proc.plausiblePointer(static_cast<std::uintptr_t>(vec))) continue;
            unsigned char vbuf[96]{};
            if (!proc.readRaw(static_cast<std::uintptr_t>(vec), vbuf, sizeof(vbuf))) continue;
            double coord = 0.0;
            int coordOff = -1;
            for (int k = 0; k < 12; ++k) {
                double d{};
                std::memcpy(&d, vbuf + static_cast<std::size_t>(k) * 8, 8);
                if (std::isfinite(d) && std::fabs(d) >= 50.0 && std::fabs(d) <= 100000.0) {
                    coord = d;
                    coordOff = k * 8;
                    break;
                }
            }
            if (coordOff < 0) continue;

            const std::uintptr_t obj = r.base + o;
            std::printf("%-18s %-6d %-6d %-6d %-18s vec+%02X |", hexPtr(obj).c_str(), state, id,
                        team, hexPtr(static_cast<std::uintptr_t>(vec)).c_str(), coordOff);
            for (int k = 0; k < 8; ++k) {
                double d{};
                std::memcpy(&d, vbuf + static_cast<std::size_t>(k) * 8, 8);
                if (std::isfinite(d) && std::fabs(d) > 0.001 && std::fabs(d) < 1.0e7) {
                    std::printf(" %.1f", d);
                } else {
                    std::printf(" -");
                }
            }
            std::printf("\n");
            std::fflush(stdout);
            if (++hits >= maxHits) {
                std::printf("\n(reached the limit of %zu candidates)\n", maxHits);
                return 0;
            }
        }
    }

    std::printf("\n%zu regions, %.1f MB scanned, %zu candidates found\n", regionsUsed,
                static_cast<double>(scannedBytes) / (1024.0 * 1024.0), hits);
    std::fflush(stdout);
    return 0;
}

int runChain(const Process& proc, const std::wstring& moduleName, std::uint64_t rva,
             const std::vector<std::uint64_t>& offsets) {
    if (offsets.empty()) {
        LOGE("chain is empty: give at least one offset (the last offset is not an offset inside the object, "
             "it is the final addition that reaches the object)");
        return 1;
    }

    ModuleInfo m{};
    if (!proc.findModule(moduleName, m)) {
        LOGE("module not found: %s (list with probe modules)", strs::narrow(moduleName).c_str());
        return 1;
    }
    std::printf("\nmodule %s base=%s size=%zu\n", strs::narrow(m.name).c_str(),
                hexPtr(m.base).c_str(), m.size);

    const std::uintptr_t base = m.base + static_cast<std::uintptr_t>(rva);
    if (!proc.inModule(m, base, static_cast<std::size_t>(proc.pointerSize()))) {
        LOGE("static_rva is outside the module: %s. Did you give an RVA, or a VA/file offset?",
             hexPtr(base).c_str());
        return 1;
    }
    std::printf("anchor  = base + 0x%llX = %s\n", static_cast<unsigned long long>(rva),
                hexPtr(base).c_str());

    std::uintptr_t cur = base;
    for (std::size_t i = 0; i + 1 < offsets.size(); ++i) {
        const std::uintptr_t at = cur + static_cast<std::uintptr_t>(offsets[i]);
        const auto next = proc.readPtr(at);
        if (!next) {
            LOGE("hop %zu failed: [%s + 0x%llX] = [%s] could not be read or is not a plausible pointer",
                 i, hexPtr(cur).c_str(), static_cast<unsigned long long>(offsets[i]),
                 hexPtr(at).c_str());
            LOGE("the chain is invalid in this build. If the match was restarted, the object may have moved "
                 "(AVM2 GC) -> it means there is no static chain.");
            return 1;
        }
        std::printf("hop %-2zu : [%s + 0x%-6llX] -> %s\n", i, hexPtr(cur).c_str(),
                    static_cast<unsigned long long>(offsets[i]), hexPtr(*next).c_str());
        cur = *next;
    }

    const std::uintptr_t object = cur + static_cast<std::uintptr_t>(offsets.back());
    std::printf("object  = %s + 0x%llX = %s\n", hexPtr(cur).c_str(),
                static_cast<unsigned long long>(offsets.back()), hexPtr(object).c_str());

    unsigned char peek[16]{};
    if (proc.readRaw(object, peek, sizeof(peek))) {
        std::printf("the first 16 bytes are readable: the chain works.\n");
        std::printf("Next: probe dump %s --len=256  (for off_state / off_pos_x/y)\n",
                    hexPtr(object).c_str());
    } else {
        std::printf("WARNING: the object address could not be read. The last offset may be wrong.\n");
    }
    std::printf("\nVerification: end the match / restart it and close/open the game, then run this command again.\n"
                "If it works in both cases, the chain is static and can go into the config.\n\n");
    std::fflush(stdout);
    return 0;
}

} // namespace probe
