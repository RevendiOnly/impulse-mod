# ImpulseTriggersMod (Xbox Impulse Triggers for Build 1.0.2.1)

A standalone C++ `.dll` / `.asi` plugin that adds Xbox One / Xbox Series impulse trigger feedback via `Windows.Gaming.Input` to **VODKA** (`vodka-continued.exe`, build `1.0.2.1` / `larp-image-b99f876b74d4a77f.dll`).

Built on the vehicle & wheel physics model from **ImpulseTriggersVI** (`okone1995`) and **Suspect Native**, extended with a Forza-style road surface layer and on-foot weapon trigger feedback.

---

## Features

### Driving & Vehicle Physics (Live Telemetry)
Reads vehicle state (`SCRIPT_UPDATE`) and per-wheel slip data directly from the game in real time:
- **Braking & ABS (`LT`):** Light pedal resistance while braking and 15 Hz ABS pulses when wheels lock or slip under hard braking.
- **Traction & Drift (`RT`):** Wheelspin on driven wheels and sideways slide feedback during drifts.
- **Impacts & Landings (`LT` + `RT`):** Short pulses on crashes, hard hits, and landing from jumps.
- **Engine Damage (`RT`):** Subtle shake under throttle when engine health is below 40%.
- **Gear Shifts Disabled by Default:** Upshift pulses are turned off (`shift_gain=0.00`) to avoid distracting trigger bumps during normal acceleration (can be re-enabled in `impulse.ini`).

### Road Surface Feedback (Forza-Style)
- **Bumps & Curbs (`LT` + `RT`):** Instant feedback from suspension/vertical velocity changes and low-frequency rumble (`game_low`) while tires are on the ground.
- **Gravel, Dirt & Rough Roads (`LT` + `RT`):** Speed-scaled granular texture derived from sustained high-frequency rumble (`game_high`), filtered so short shift jolts don't trigger it.

### On-Foot Aiming & Shooting
Activates **only** while actively playing and holding a weapon (completely silent in menus, pause screen, and while unarmed):
- **Aiming (`LT`):** Progressive, velocity-tracked trigger resistance across the pull (`4%–88%`), followed by a crisp lock-in pulse at `62%`. Automatically goes silent when held still (no stuck vibration or sensor jitter).
- **Trigger Pull & Break (`RT`):** Light progressive resistance during the pre-travel pull and a crisp wall click at `38%` before firing.
- **Gunshots & Recoil (`RT` + subtle `LT`):** Punchy trigger pulses for single shots and modulated rumble for automatic fire.

---

## Requirements
- **Windows 10 / 11** (64-bit)
- **Xbox One or Xbox Series X|S controller** connected via **USB** or the **Xbox Wireless Adapter** *(standard Bluetooth drivers often do not expose impulse trigger motors to `Windows.Gaming.Input`)*
- **Single Xbox controller connected** (`Windows.Gaming.Input` takes control of all 4 motors only when 1 gamepad is detected)
- **VODKA** running game build `1.0.2.1` (`larp-image-b99f876b74d4a77f.dll`)

---

## Installation
1. Download `ImpulseTriggersMod.dll` from the latest **Release** (or **Actions → Artifacts**).
2. Place `ImpulseTriggersMod.dll` into your VODKA `mods` / `plugins` folder *(rename the extension to `.asi` if your loader requires it)*.
3. Launch the game. On first run, the mod automatically creates `impulse.ini` and `impulse_log.txt` next to the DLL.

---

## Configuration (`impulse.ini`)
All values can be tuned in Notepad and take effect on the next game launch:

| Section | Key | Default | Description |
| :--- | :--- | :---: | :--- |
| `[General]` | `gain` | `1.00` | Master trigger feedback multiplier (`0.00–2.00`) |
| `[General]` | `log_telemetry` | `0` | Write live vehicle/wheel telemetry to `impulse_log.txt` once per second |
| `[Vehicle]` | `brake_gain` | `0.14` | Light left-trigger resistance during normal braking |
| `[Vehicle]` | `wheel_abs_gain` | `0.36` | 15 Hz ABS pulse strength when wheels slip/lock |
| `[Vehicle]` | `wheel_drive_gain` | `0.55` | Right-trigger wheelspin strength on driven wheels |
| `[Vehicle]` | `wheel_side_gain` | `0.35` | Right-trigger sideways drift feedback |
| `[Vehicle]` | `shift_gain` | `0.00` | Upshift pulse strength (`0.00` = disabled) |
| `[Vehicle]` | `damage_gain` | `0.22` | Engine damage shake under throttle |
| `[Vehicle]` | `impact_gain` | `0.60` | Crash / impact pulse strength (both triggers) |
| `[Vehicle]` | `landing_gain` | `0.55` | Landing pulse strength after being airborne |
| `[Surface]` | `surface_bump_gain` | `0.28` | Bumps, potholes, and curbs (both triggers) |
| `[Surface]` | `surface_grain_gain` | `0.22` | Gravel, dirt, and rough road texture (both triggers) |
| `[Weapons]` | `aim_pull_gain` | `0.28` | Progressive `LT` resistance while aiming in |
| `[Weapons]` | `aim_lock_gain` | `0.30` | Lock-in click pulse on `LT` at 62% pull |
| `[Weapons]` | `aim_hold_gain` | `0.00` | Static hold rumble on `LT` (`0.00` = silent when held) |
| `[Weapons]` | `trigger_pull_gain` | `0.20` | Progressive `RT` pre-travel resistance |
| `[Weapons]` | `trigger_wall_gain` | `0.26` | Crisp wall click on `RT` at 38% pull |
| `[Weapons]` | `shot_gain` | `0.90` | Weapon shot recoil pulse strength |

---

## Building from Source
A GitHub Actions workflow (`.github/workflows/build.yml`) is included and automatically builds `ImpulseTriggersMod.dll` on Windows using MSVC and [MinHook](https://github.com/TsudaKageyu/minhook).

---

## Credits & License
- **ImpulseTriggersVI** by `okone1995` (GPL-3.0) — vehicle feedback model and wheel slip detection logic.
- **Suspect Native / Darner** (GPL-3.0-or-later) — build `1.0.2.1` script hook layout, native hash verification, and vehicle/player state offsets.
- **MinHook** by `TsudaKageyu` (BSD-2-Clause) — API hooking library.

This project is licensed under the **GNU General Public License v3.0 (GPL-3.0)**.
