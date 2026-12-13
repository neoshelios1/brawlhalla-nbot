# Nbot user guide

This guide walks through building Nbot, the first run, each mode, the settings that matter most, training
the hit-probability model from your own matches, and what to do after a Brawlhalla update.

> Using bots or automation in online matches is against the Brawlhalla Terms of Service and can get your
> account banned. Try everything offline first (training room, vs. CPU).

Contents:

1. [Build](#1-build)
2. [First run](#2-first-run)
3. [Hotkeys](#3-hotkeys)
4. [Modes](#4-modes)
5. [Control panel and config files](#5-control-panel-and-config-files)
6. [Settings worth knowing](#6-settings-worth-knowing)
7. [Logs, recordings and the report card](#7-logs-recordings-and-the-report-card)
8. [Training the live hit model](#8-training-the-live-hit-model)
9. [After a game update](#after-a-game-update)
10. [Troubleshooting](#10-troubleshooting)

---

## 1. Build

You need Visual Studio 2022 **or** Build Tools for Visual Studio 2022 with the
**"Desktop development with C++"** workload (it includes MSVC v143 and the C++ CMake tools). The IDE is not required.

1. Put the repository on a **short path**, for example `C:\nbot`. MSVC stops when an object-file path
   passes ~250 characters; `build.bat` checks this and warns you.
2. Double-click `build.bat`. It locates the compiler with `vswhere`, sets up `vcvars64`, and builds with
   CMake + Ninja.
3. Output in `build\`:
   - `nbot.exe` - the program
   - `dummy_target.exe` - a small test process for checking the memory reader without the game
   - `nbot.cfg`, `dummy_target.cfg` and the data tables are copied next to the exe

Manual build from a "Developer PowerShell for VS 2022":

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
```

```powershell
cmake --build build
```

The data tables in `config\*.csv` must sit next to `nbot.exe`. If you run the exe from `build\`, copy
them there once:

```powershell
Copy-Item .\config\*.csv .\build\
```

## 2. First run

1. Start Brawlhalla.
2. Run `build\nbot.exe`. It reads `nbot.cfg` from its own folder (or `--config=PATH`) and writes its log to
   `nbot.log` next to the exe (the previous run is kept as `nbot.prev.log`).
3. A console window and the **control panel** open. The panel never takes focus from the game.
4. Nbot attaches to `Brawlhalla.exe` (`process.name`) and starts scanning for the fighters once a match is
   running. The console and log show what it found.
5. Enter a training room or a match against a CPU and turn on a mode with its hotkey.

Run as administrator if attaching fails (`OpenProcess` error in the log).

Nbot only sends keys while the game window is in front (`safety.require_foreground = true`) and releases
every held key when you toggle a mode off, switch windows or quit.

## 3. Hotkeys

| Key | Action | Config key |
|---|---|---|
| F6 | Autoplay bot on / off | `hotkey.bot_vk` |
| F5 | Auto attack (assist) on / off | `hotkey.assist_vk` |
| F8 | Auto-dodge on / off | `hotkey.toggle_vk` |
| F3 | ESP overlay show / hide | `hotkey.esp_vk` |
| F7 | Control panel show / hide | `hotkey.panel_vk` |
| F10 | Online position scan | `hotkey.scan_vk` |
| F11 | Keyboard-to-virtual-gamepad forwarder on / off (only with `fwd.enabled = true`) | `hotkey.forward_vk` |
| F9 | Quit | `hotkey.quit_vk` |

Values are Windows virtual-key codes (F1 = `0x70` ... F12 = `0x7B`). You can also rebind them in the panel.
In the training room the game uses F7/F8 for its own tools; rebind if they clash.

Nbot presses **your** in-game bindings: it reads them from the game's `bhKeybinds.sol`
(`bot.sol_*` select which slot to use).

## 4. Modes

### Autoplay bot (F6)

The bot plays on its own. Each tick (about every 16 ms game frame) it:

- reads both fighters (position, velocity, facing, damage, stocks, weapon, current power and frame,
  dodge / stun / recovery state) and the stage (ground segments, platforms, blast zones, items);
- simulates every candidate attack frame by frame against the opponent's predicted path and picks the one
  that connects first and safest;
- handles recovery (jumps, recovery, wall jumps), edge-guarding, weapon and crate pickup, dashing,
  spacing and baiting;
- learns combos and move outcomes against the current opponent (`combo_learned.csv`, `advantage_learned.csv`,
  `config/bot_move_book.csv`).

Auto-dodge is used for defense while the bot plays, so turn F8 on as well.

### Auto attack / assist (F5)

You play; Nbot only presses attack keys when an attack will connect.

- It looks at the direction you are holding, works out which move the game will perform (side / down /
  neutral, ground / air), simulates it, and presses light or heavy only if it hits.
- Heavy attacks (signatures, recovery, ground pound) are used for KOs only by default
  (`bot.assist_heavy_ko_only`).
- In the air with no direction held it can use a down-air on an opponent below you (`bot.assist_air_down`).
- **Turn-around** (`bot.assist_turn`): if the opponent is behind you, Nbot presses the direction toward
  them for the attack. During that short moment your movement keys (directions, up, jump) are overridden by a
  keyboard hook and restored right after the attack starts (`bot.assist_turn_hold_ms`, capped by
  `bot.assist_turn_cap_ms`).
- Your own mouse buttons are respected: left = light, right = heavy (`bot.assist_mouse`); while you hold one,
  the assist does not press.
- Each pick passes two filters:
  - the **live hit model** (`bot.assist_live_model`, threshold `bot.assist_live_min_p`, default 0.45);
  - the **ready-dodge gate** (`bot.assist_dodge_gate`): when the opponent is free and has dodge ready, the
    probability is multiplied by `1 - (this opponent's measured dodge rate)`.
- With F6 on, the bot plays and the assist is inactive.

### Auto-dodge (F8)

- Detects the start frame of the opponent's attack from memory and dodges if the attack can reach you
  (distance gate `trigger.max_distance`, move reach tables).
- Knows the game's dodge state and cooldown, so it does not waste presses while dodge is unavailable, and
  re-presses (up to `trigger.max_retries`) if the game did not accept a press.
- Chooses a dodge direction away from the hitbox when that is safer (`bot.dodge_dir*`).
- `safety.dry_run = true` logs what it would do without pressing anything.

### ESP overlay (F3)

A transparent click-through window over the game. Toggle the layers with `esp.*`:
paths, ground segments, blast lines, hitboxes, hurtboxes, items, the assist's current pick, resources
(dodge / jumps / recovery) and the current target.

## 5. Control panel and config files

- `nbot.cfg` is the full configuration. Every key has a comment above it explaining what it does, where
  the value came from, and whether it was measured or is an `ASSUMPTION`.
- The panel's **All settings** page lists every key the code reads, with its default and the cfg comment.
  Changes you make in the panel are saved to **`nbot.user.cfg`**, which overrides `nbot.cfg`. Delete
  `nbot.user.cfg` to go back to the defaults.
- Bot settings apply immediately; settings marked "restart" apply after **Restart** in the panel.

## 6. Settings worth knowing

| Key | Default | Meaning |
|---|---|---|
| `safety.dry_run` | false | Log decisions, send no keys. |
| `safety.require_foreground` | true | Send keys only while the game window is focused. |
| `safety.start_enabled` | false | Start with auto-dodge already on. |
| `input.backend` | keyboard | `keyboard` (SendInput). Writing input into game memory (`as3`) is disabled; the game treats it as an input violation. |
| `trigger.max_distance` | see cfg | Auto-dodge ignores attacks that start farther than this. |
| `bot.assist_live_min_p` | 0.45 | Minimum hit probability for an assist attack. Higher = fewer, surer attacks. |
| `bot.assist_dodge_gate` | true | Hold back attacks into an opponent whose dodge is ready, scaled by their dodge rate. |
| `bot.assist_turn` | true | Let the assist turn you toward the opponent. |
| `bot.assist_heavy_ko_only` | true | Heavy attacks in assist mode only when they can KO. |
| `bot.assist_free` | true | Assist also attacks a free (not stunned, not lagging) opponent when the sim says it hits. |
| `bot.assist_mouse` | true | Respect your mouse light / heavy buttons. |
| `record.enabled` | true | Write a per-match CSV recording (about 2 MB per 3-minute match). |
| `esp.enabled` | true | Enable the overlay (F3 toggles visibility). |

The cfg comments document several hundred more `bot.*` keys (edge-guard, recovery, combo buffer, dash,
dodge timing, KO thresholds and so on).

## 7. Logs, recordings and the report card

- `nbot.log` - every decision with its reason. Each bot / assist attack is followed by a result line
  (hit / whiff / not accepted by the game), so you can see why it attacked and whether it landed.
- Recordings: `recordings\rec-YYYYMMDD-HHMMSS.csv` (folder set by `record.dir`), one row per frame (positions,
  velocities, states, attacks, damage, weapon, stage bounds, bot decision).
- `match_results.csv` - one line per finished match.
- `tools/report_card.py` builds a summary from recordings and logs (damage, KOs, bot state time, offstage
  episodes, hit rate per opening):

```powershell
python tools/report_card.py build/recordings build/nbot.log
```

```powershell
python tools/report_card.py --compare build/recordings_old build/recordings
```

## 8. Training the live hit model

The assist's hit model (`config/bot_assist_live.csv`) is a small logistic regression trained on real
assist attacks and their outcomes. Every assist pick and its result is appended to `assist_live.csv`
(next to the exe), so the model can be retrained from your own matches:

```powershell
python tools/train_assist_live.py --csv build/assist_live.csv --out config/bot_assist_live.csv
```

Then copy the new `bot_assist_live.csv` next to `nbot.exe` and restart. The script prints the
cross-validated AUC and the hit rate / pick share at several thresholds; pick `bot.assist_live_min_p` from that table.
It needs Python 3 and `numpy`.

## After a game update

Brawlhalla patches can move the fields Nbot reads. Symptoms: the log says the fighters were not found,
values look wrong (position 0, damage never changes), or modes do nothing.

- All offsets are in `nbot.cfg` (`memory.*`, `native.*`), each with a note on how it was found.
- The `probe` subcommands help to find them again; they only read memory and never send keys:

```powershell
.\build\nbot.exe --help
```

```powershell
.\build\nbot.exe probe entity
```

```powershell
.\build\nbot.exe probe dump <address> --len=256
```

```powershell
.\build\nbot.exe probe watch <address> --type=i32 --hz=1000 --sec=60
```

- In an online match the object layout can differ; press **F10** (online position scan) and follow the
  prompts in the console (stand still, walk right, stand still).
- `dummy_target.exe` + `dummy_target.cfg` let you check the reader end-to-end without the game.

## 10. Troubleshooting

| Problem | What to check |
|---|---|
| Build stops with a path-length error | Move the folder to a short path such as `C:\nbot`. |
| `OpenProcess` failed | Run `nbot.exe` as administrator. |
| Nothing happens in game | Is the game window focused? Is the mode on (panel shows it)? Look at `nbot.log`. |
| Bot presses the wrong keys | Your bindings are read from `bhKeybinds.sol`; check `bot.sol_*` slots in `nbot.cfg`. |
| Assist attacks too rarely | Lower `bot.assist_live_min_p` (e.g. 0.40) or turn off `bot.assist_dodge_gate`. |
| Assist whiffs too often | Raise `bot.assist_live_min_p`, retrain the model with your own matches (section 8). |
| F7 / F8 clash with training-room tools | Rebind `hotkey.panel_vk` / `hotkey.toggle_vk`. |
| Everything broke after a patch | See [After a game update](#after-a-game-update). |
