# Brawlhalla Nbot

**Nbot** is an external autoplay bot, auto-dodge and attack assist for **Brawlhalla** on Windows.
It reads the game state from memory (read-only), simulates hitboxes frame by frame, and plays through
ordinary keyboard input (`SendInput`), the same way a player's keyboard does. Nothing is injected into the game.

> Not affiliated with or endorsed by Blue Mammoth Games or Ubisoft. Using bots or automation in online
> matches is against the Brawlhalla Terms of Service and can get your account banned. Use it offline,
> against CPU bots, in training mode, or for research, at your own risk.

---

## Features

| Hotkey | Feature | What it does |
|---|---|---|
| **F6** | **Autoplay bot** | Plays the match by itself: movement, recovery, edge-guarding, weapon pickup, combos, punishes, KO finishers. |
| **F5** | **Auto attack (assist)** | You move, Nbot attacks. It picks the light/heavy/aerial/signature attack that the simulation says will connect, and turns your character around if needed. |
| **F8** | **Auto-dodge** | Detects the opponent's attack start frame and dodges (direction-aware), with retry if the game drops the press. |
| **F3** | **ESP overlay** | Draws hitboxes, hurtboxes, predicted paths, blast zones, items and the bot's current decision over the game window. |
| **F7** | **Control panel** | Settings window (every config key, live). Clicking it does not steal focus from the game. |
| **F10** | Online position scan | Finds the position fields when an online match uses a different object layout. |
| **F9** | Quit | Releases every held key and exits. |

Under the hood:

- **Frame-by-frame hitbox simulation** built from the game's own power data (`config/bot_hitbox_frames.csv`,
  `bot_powers.csv`, `bot_moves.csv`): start-up, active frames, end lag, combo chains, charge, projectiles.
- **Opponent prediction**: physics path, constant-velocity and air-path models; dodge state and cooldown,
  stun, end lag, offstage, recovery usage.
- **Learning from your matches**: combo book, move book, hit-advantage book and a live hit-probability
  model (logistic regression) that is retrained from real match outcomes with `tools/train_assist_live.py`.
- **Per-opponent dodge-rate estimate**: the assist holds back attacks that a ready-to-dodge opponent keeps dodging.
- **Keybinds are read from the game** (`bhKeybinds.sol`), so the bot presses the keys you have bound.
- **Logs and recordings** (`nbot.log`, per-match CSV recordings) for every decision, with hit / whiff outcome.

## Requirements

- Windows 10 or 11, x64
- Brawlhalla (Steam)
- To build: Visual Studio 2022 or **Build Tools for Visual Studio 2022** with the
  "Desktop development with C++" workload (MSVC v143 + C++ CMake tools)
- Optional: Python 3 with `numpy` for the training / analysis scripts in `tools/`

## Quick start

1. Clone or download this repository to a **short path**, e.g. `C:\nbot` (MSVC fails on object paths over ~250 characters).
2. Double-click **`build.bat`**. Output: `build\nbot.exe` (config and data files are copied next to it).
3. Start Brawlhalla, then run `build\nbot.exe`. The control panel opens.
4. Enter a match (training room or vs. CPU first) and press **F6** (autoplay), **F5** (auto attack) or **F8** (auto-dodge).

Full walkthrough, settings and troubleshooting: **[docs/GUIDE.md](docs/GUIDE.md)**.

## Repository layout

```
src/        C++20 sources (bot brain, simulation, memory reader, input, GUI, ESP overlay)
config/     nbot.cfg (all settings, documented inline) and the game-data / learned tables (*.csv)
tools/      Python scripts: model training, match report card, settings catalog generator, test target
vendor/     ViGEmClient (MIT) for the optional virtual gamepad backend
docs/       User guide
```

Main source files:

| File | Role |
|---|---|
| `src/Bot.cpp` | Bot brain: decision loop, attack selection, assist, recovery, edge-guard, learning books |
| `src/Sim.cpp`, `src/Predict.cpp` | Movement physics and opponent path prediction |
| `src/EntityScan.cpp` | Finds fighters and level data in the Adobe AIR (AVM2) heap |
| `src/EntityAttackDetector.cpp` | Attack-start detection that drives the auto-dodge |
| `src/BotInput.cpp`, `src/Input.cpp` | Keyboard output through `SendInput` |
| `src/DirectionGuard.cpp` | Low-level keyboard hook that briefly overrides your movement keys while the assist turns you around |
| `src/Gui.cpp`, `src/Esp.cpp`, `src/Visual.cpp` | Control panel, ESP overlay, status window |
| `src/main.cpp` | Entry point, hotkeys, probe / test modes |

## Game updates

Brawlhalla patches can move the memory fields Nbot reads. All offsets live in `config/nbot.cfg`
(`memory.*`, `native.*`) with notes on how each was found. When something breaks after a patch, see
"After a game update" in the [guide](docs/GUIDE.md#after-a-game-update).

## Status

- Version **v8.63**. Developed and tested on Windows 11 with the Steam build of Brawlhalla (December 2026).
- Hit-rate and tuning numbers in `config/nbot.cfg` comments come from logged matches; values marked
  `ASSUMPTION` were not measured.

## Credits

- [ViGEmClient](https://github.com/nefarius/ViGEmClient) (MIT) by Nefarius Software Solutions.
