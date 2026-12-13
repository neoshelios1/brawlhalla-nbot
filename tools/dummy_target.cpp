// dummy_target.exe - the tool's test target. NOTHING TO DO WITH THE GAME.
//
// Purpose: to verify Nbot's entire memory path (module identity, static anchor,
// pointer chain, state field, position fields, edge detection, distance
// gate, dodge timing) on a target whose CORRECT ANSWER you know.
//
// All offsets/values printed here are THIS PROGRAM's own values;
// they say nothing about Brawlhalla.
//
// The structure it imitates:
//   g_players (static, .data)  ->  [0] = own character, [1] = opponent
//   each one a FakeCharacter on the heap
// So the chain: module_base + rva(g_players) -> [+0x0] -> object

#include <windows.h>
#include <mmsystem.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

struct FakeCharacter {
    std::uint32_t magic;   // +0x00  fixed signature
    std::uint32_t pad0;    // +0x04
    double        x;       // +0x08  imitates an AS3 Number
    double        y;       // +0x10
    std::int32_t  state;   // +0x18  imitates an AS3 int
    std::int32_t  pad1;    // +0x1C
};

// Static anchor: exactly what the tool expects as "static_rva".
FakeCharacter* g_players[2] = {nullptr, nullptr};

// State values of the imitated attack frames.
constexpr std::int32_t kIdle = 0;
constexpr std::int32_t kStartup = 12;    // <-- the value that must go into attack_states
constexpr std::int32_t kActive = 27;
constexpr std::int32_t kRecovery = 40;   // <-- if triggered here, the dodge is too late

constexpr double kStartupMs = 120.0;
constexpr double kActiveMs = 80.0;
constexpr double kRecoveryMs = 300.0;
constexpr double kAttackPeriodMs = 3000.0;

std::uintptr_t imageBase() { return reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr)); }

std::uint32_t imageSize() {
    const std::uintptr_t base = imageBase();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

double nowMs() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

int main() {
    // 1 ms timer resolution: otherwise sleep_for(1ms) takes ~15 ms and
    // the imitated attack frames do not keep the durations printed above.
    ::timeBeginPeriod(1);

    auto* self = new FakeCharacter{0x5AFE5AFE, 0, 0.0, 0.0, kIdle, 0};
    auto* opponent = new FakeCharacter{0x0B0B0B0B, 0, 0.0, 0.0, kIdle, 0};
    g_players[0] = self;
    g_players[1] = opponent;

    const std::uintptr_t base = imageBase();
    const std::uintptr_t anchor = reinterpret_cast<std::uintptr_t>(&g_players[0]);
    const std::uintptr_t rva = anchor - base;

    std::printf("dummy_target  pid=%lu  pointer=%zu byte\n", ::GetCurrentProcessId(),
                sizeof(void*));
    std::printf("image base = 0x%llX   SizeOfImage = %u (0x%X)\n",
                static_cast<unsigned long long>(base), imageSize(), imageSize());
    std::printf("anchor &g_players = 0x%llX  ->  static_rva = 0x%llX\n",
                static_cast<unsigned long long>(anchor), static_cast<unsigned long long>(rva));
    std::printf("self     object = 0x%llX\n", reinterpret_cast<unsigned long long>(self));
    std::printf("opponent object = 0x%llX\n", reinterpret_cast<unsigned long long>(opponent));
    std::printf("offsetof: x=+0x%zX  y=+0x%zX  state=+0x%zX\n", offsetof(FakeCharacter, x),
                offsetof(FakeCharacter, y), offsetof(FakeCharacter, state));

    std::printf("\n---- paste into nbot.cfg (THIS PROGRAM's values) ----\n");
    std::printf("process.name          = dummy_target.exe\n");
    std::printf("memory.module         = dummy_target.exe\n");
    std::printf("memory.module_size    = %u\n", imageSize());
    std::printf("memory.static_rva     = 0x%llX\n", static_cast<unsigned long long>(rva));
    std::printf("memory.chain_self     = 0x0,0x0\n");
    std::printf("memory.chain_opponent = 0x%zX,0x0\n", sizeof(void*));
    std::printf("memory.off_state      = 0x%zX\n", offsetof(FakeCharacter, state));
    std::printf("memory.off_pos_x      = 0x%zX\n", offsetof(FakeCharacter, x));
    std::printf("memory.off_pos_y      = 0x%zX\n", offsetof(FakeCharacter, y));
    std::printf("memory.pos_is_double  = true\n");
    std::printf("memory.attack_states  = %d\n", kStartup);
    std::printf("trigger.max_distance  = -1        # try without a gate first, then set 300\n");
    std::printf("safety.dry_run        = true\n");
    std::printf("safety.require_foreground = false # the console window belongs to conhost\n");
    std::printf("-------------------------------------------------------------\n\n");

    std::printf("Opponent attacks every %.0f ms: %d (%.0fms) -> %d (%.0fms) -> %d (%.0fms) "
                "-> %d\n",
                kAttackPeriodMs, kStartup, kStartupMs, kActive, kActiveMs, kRecovery, kRecoveryMs,
                kIdle);
    std::printf("The opponent's x oscillates between 0..1500, own character x=0 fixed.\n");
    std::printf("Close with Ctrl+C.\n\n");
    std::fflush(stdout);

    double nextAttack = 500.0;
    double attackStart = -1.0;
    std::int32_t lastPrinted = -1;

    for (;;) {
        const double t = nowMs();

        // The opponent approaches and recedes: to test the distance gate.
        const double phase = std::fmod(t, 10000.0) / 10000.0;          // 0..1
        const double tri = (phase < 0.5) ? (phase * 2.0) : (2.0 - phase * 2.0);
        opponent->x = tri * 1500.0;
        opponent->y = 0.0;
        self->x = 0.0;
        self->y = 0.0;

        if (attackStart < 0.0 && t >= nextAttack) {
            attackStart = t;
            nextAttack = t + kAttackPeriodMs;
        }

        std::int32_t state = kIdle;
        if (attackStart >= 0.0) {
            const double dt = t - attackStart;
            if (dt < kStartupMs) {
                state = kStartup;
            } else if (dt < kStartupMs + kActiveMs) {
                state = kActive;
            } else if (dt < kStartupMs + kActiveMs + kRecoveryMs) {
                state = kRecovery;
            } else {
                attackStart = -1.0;
                state = kIdle;
            }
        }
        opponent->state = state;

        if (state != lastPrinted) {
            std::printf("[%9.1f ms] opponent.state = %-3d   x = %7.1f   distance = %7.1f\n", t,
                        state, opponent->x, opponent->x);
            std::fflush(stdout);
            lastPrinted = state;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
