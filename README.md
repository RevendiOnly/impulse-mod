# ImpulseTriggersMod (Xbox Impulse Triggers for Build 1.0.2.1)

A standalone C++ `.dll` / `.asi` plugin that adds Xbox One / Xbox Series impulse trigger feedback via `Windows.Gaming.Input` to ports of game build `1.0.2.1` (`larp-image-b99f876b74d4a77f.dll`), including **VODKA** (`vodka-continued.exe`) and other loaders/ports that support `.dll` or `.asi` mods.

Built on the vehicle & wheel physics model from **ImpulseTriggersVI** (`okone1995`) and **Suspect Native**, extended with a Forza-style road surface layer, per-class weapon trigger profiles, and live `impulse.ini` hot-reload.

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

### On-Foot Aiming & Shooting (v1.1 / v1.2)
Activates **only** while actively playing on foot (completely silent in menus and pause screens):
- **Per-Class Weapon Profiles (101 weapons mapped):** Distinct aiming resistance, lock-in click, trigger pre-travel, wall break, shot duration (`shot_ms`), auto-fire cadence (`shot_freq_hz`), and recoil bleed across **Pistols, SMGs, Rifles, Shotguns, Snipers, and Heavy** weapons.
- **RT-Focused Gunfire Recoil:** Sharp decaying sawtooth kick cycle on `RT` for punchy single shots and bursts, with only a minimal recoil echo on `LT` while aiming.
- **No Fake Triggers for Non-Firearms:** Melee weapons, throwables, tools, and unarmed states do not trigger firearm pull/click feedback (they still react to explosions and heavy impacts).
- **Weapon Switch Logging:** Records detected weapon hashes and classes to `impulse_log.txt`.

---

## Requirements
- **Windows 10 / 11** (64-bit)
- **Xbox One or Xbox Series X|S controller** connected via **USB** or the **Xbox Wireless Adapter** *(standard Bluetooth drivers often do not expose impulse trigger motors to `Windows.Gaming.Input`)*
- **Single Xbox controller connected** (`Windows.Gaming.Input` takes control of all 4 motors only when 1 gamepad is detected)
- A moddable port running game build `1.0.2.1` (`larp-image-b99f876b74d4a77f.dll`)

---

## Installation
1. Download `ImpulseTriggersMod.dll` from the latest **Release** (or **Actions → Artifacts**).
2. Place `ImpulseTriggersMod.dll` into your port's `mods` / `plugins` folder *(rename to `.asi` if required by your loader)*.
3. Launch the game. On first run, the mod automatically creates `impulse.ini` and `impulse_log.txt` next to the DLL. Existing `[Vehicle]` and `[Surface]` entries are preserved when presets upgrade.

---

## Configuration (`impulse.ini`)
With `hot_reload=1`, edits saved in Notepad apply automatically in-game within ~1.5 seconds without restarting:

| Section | Key | Default | Description |
| :--- | :--- | :---: | :--- |
| `[General]` | `gain` | `1.00` | Master trigger feedback multiplier (`0.00–2.00`) |
| `[General]` | `hot_reload` | `1` | Reload `impulse.ini` automatically while playing |
| `[General]` | `log_telemetry` | `0` | Write live vehicle/wheel/weapon telemetry to `impulse_log.txt` once per second |
| `[Vehicle]` | `brake_gain` | `0.14` | Light left-trigger resistance during normal braking |
| `[Vehicle]` | `wheel_abs_gain` | `0.36` | 15 Hz ABS pulse strength when wheels slip/lock |
| `[Vehicle]` | `wheel_drive_gain` | `0.55` | Right-trigger wheelspin strength on driven wheels |
| `[Vehicle]` | `wheel_side_gain` | `0.35` | Right-trigger sideways drift feedback |
| `[Vehicle]` | `shift_gain` | `0.00` | Upshift pulse strength (`0.00` = disabled) |
| `[Vehicle]` | `damage_gain` | `0.22` | Engine damage shake under throttle |
| `[Vehicle]` | `impact_gain` | `0.60` | Crash / impact / explosion pulse strength |
| `[Vehicle]` | `landing_gain` | `0.55` | Landing pulse strength after being airborne |
| `[Surface]` | `surface_bump_gain` | `0.28` | Bumps, potholes, and curbs (both triggers) |
| `[Surface]` | `surface_grain_gain` | `0.22` | Gravel, dirt, and rough road texture (both triggers) |
| `[Weapons]` | `weapon_profiles` | `1` | Enable `[Weapon.*]` class profiles (`0` uses flat fallback values) |
| `[Weapons]` | `aim_hold_gain` | `0.00` | Static hold rumble on `LT` (`0.00` = silent when held) |
| `[Weapons]` | `aim_pull_gain` / `aim_lock_gain` | `0.28` / `0.30` | Fallback `LT` aiming resistance and lock-in pulse |
| `[Weapons]` | `trigger_pull_gain` / `trigger_wall_gain` | `0.20` / `0.26` | Fallback `RT` pre-travel resistance and wall click |
| `[Weapons]` | `shot_gain` | `1.15` | Fallback `RT` shot recoil strength |

### Per-Class Weapon Profiles (`[Weapon.*]`)
Each `[Weapon.Pistol]`, `[Weapon.SMG]`, `[Weapon.Rifle]`, `[Weapon.Shotgun]`, `[Weapon.Sniper]`, and `[Weapon.Heavy]` section exposes `aim_pull`, `aim_lock`, `trigger_pull`, `trigger_wall`, `shot_gain`, `shot_ms`, `shot_freq_hz`, and `lt_bleed`:

| Class | `shot_gain` (RT) | `shot_ms` | `shot_freq_hz` | `lt_bleed` (LT echo) |
| :--- | :---: | :---: | :---: | :---: |
| Pistol | `1.00` | `75` | `12.0` | `0.08` |
| SMG | `0.95` | `60` | `22.0` | `0.08` |
| Rifle | `1.15` | `90` | `14.0` | `0.10` |
| Shotgun | `1.30` | `165` | `8.0` | `0.16` |
| Sniper | `1.30` | `155` | `8.0` | `0.14` |
| Heavy | `1.35` | `160` | `10.0` | `0.18` |

---

## Building from Source
A GitHub Actions workflow (`.github/workflows/build.yml`) is included and automatically builds `ImpulseTriggersMod.dll` on Windows using MSVC and [MinHook](https://github.com/TsudaKageyu/minhook).

---

## Credits & License
- **ImpulseTriggersVI** by `okone1995` (GPL-3.0) — vehicle feedback model and wheel slip detection logic.
- **Suspect Native / Darner** (GPL-3.0-or-later) — build `1.0.2.1` script hook layout, native hash verification, weapon IDs, and vehicle/player state offsets.
- **MinHook** by `TsudaKageyu` (BSD-2-Clause) — API hooking library.

This project is licensed under the **GNU General Public License v3.0 (GPL-3.0)**.
