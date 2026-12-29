#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#include <tlhelp32.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <MinHook.h>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

using namespace winrt;
using namespace Windows::Gaming::Input;

static constexpr float TAU = 6.28318530717958647692f;

// ---------------------------------------------------------------------------
// Weapon classes & per-class trigger profiles (hashes from build 1.0.2.1)
// ---------------------------------------------------------------------------
enum class WeaponClass : uint8_t {
    Unarmed = 0,
    Pistol,
    SMG,
    Rifle,
    Shotgun,
    Sniper,
    Heavy,
    MeleeOrTool
};

struct WeaponProfile {
    float    aim_pull     = 0.28f; // Progressive LT resistance while aiming in
    float    aim_lock     = 0.30f; // Crisp LT lock-in pulse
    float    lock_at      = 0.62f; // LT travel threshold for lock-in pulse
    uint64_t lock_ms      = 65;    // LT lock-in pulse duration
    float    trigger_pull = 0.20f; // Progressive RT pre-travel resistance
    float    trigger_wall = 0.26f; // Crisp RT wall click before break
    float    wall_at      = 0.38f; // RT travel threshold for wall click
    uint64_t wall_ms      = 50;    // RT wall click duration
    float    shot_gain    = 1.15f; // RT gunshot recoil pulse strength
    uint64_t shot_ms      = 90;    // RT gunshot pulse duration
    float    shot_freq_hz = 14.0f; // Auto-fire recoil kick frequency (Hz)
    float    lt_bleed     = 0.10f; // Minimal recoil echo on LT while aiming & firing
};

static const char* WeaponClassName(WeaponClass cls) {
    switch (cls) {
    case WeaponClass::Unarmed:     return "Unarmed";
    case WeaponClass::Pistol:      return "Pistol";
    case WeaponClass::SMG:         return "SMG";
    case WeaponClass::Rifle:       return "Rifle";
    case WeaponClass::Shotgun:     return "Shotgun";
    case WeaponClass::Sniper:      return "Sniper";
    case WeaponClass::Heavy:       return "Heavy";
    case WeaponClass::MeleeOrTool: return "Melee/Tool";
    }
    return "Unknown";
}

static WeaponClass ClassifyWeapon(uint32_t hash) {
    // Unarmed (both known unarmed hashes + 0)
    if (hash == 0U || hash == 0xa2719263U || hash == 0x5595784fU) {
        return WeaponClass::Unarmed;
    }

    switch (hash) {
    // Handguns (14)
    case 0xf591e1d5U: // Coil Shocker
    case 0x63701876U: // Duke 1922
    case 0x63900e61U: // Duke Mustang .357
    case 0x29eb8ae0U: // Fairview Kalinga .50
    case 0xb46f4efeU: // Girardi ES18
    case 0x362c337eU: // Girardi ES9
    case 0xb0942fb7U: // Hawk & Little .38
    case 0x796a1f2aU: // Hawk & Little Morgan
    case 0x5875b5dcU: // Klose K17
    case 0x58a6daa2U: // Klose K17 MCD
    case 0x9fcad864U: // Schlamm DRX
    case 0xa96d4140U: // Scorpio Akulus
    case 0xa0f6d6a7U: // Scorpio Nipper .38
    case 0x40c2bfb8U: // Wortham WCR1
        return WeaponClass::Pistol;

    // SMGs (8)
    case 0x78f78badU: // AdB PD-90
    case 0x5ea6e528U: // BZI Vatra
    case 0x3b209582U: // Deever Tech DSG
    case 0x42a2194aU: // Schlamm DW-9
    case 0x9b877501U: // Vom Feuer VF5
    case 0xedda1bf8U: // Vom Feuer VF5C
    case 0x241c85a2U: // Wortham W-10
    case 0x817f229bU: // Zhang Wu Type 9
        return WeaponClass::SMG;

    // Shotguns (11)
    case 0x73c0e6bdU: // Fortune & Son Gorse 425
    case 0xf238661cU: // Fortune & Son Moreland 850
    case 0x2e40179cU: // Girardi AZ1200
    case 0xa4c51aaeU: // Girardi Super400
    case 0x218cbd7dU: // Girardi Verro
    case 0x8a47693cU: // Goodwin Comshot 12
    case 0x62315124U: // Kozlov KVGA-12
    case 0x6ee185acU: // Mason & Keen Longshot
    case 0xdd26fa33U: // Mason & Keen Shortstraw
    case 0x3a7f4de1U: // Shrewsbury Drifter
    case 0xf6a49c8cU: // Shrewsbury Hobo
        return WeaponClass::Shotgun;

    // Assault & Tactical Rifles (9)
    case 0xd20c3144U: // AdB FRA
    case 0x298d4e30U: // Duke 556
    case 0x1cdd313eU: // Hillinger Heathen
    case 0x01b42dd9U: // Kozlov Hind
    case 0x5dd5e66dU: // Kozlov KZ-59
    case 0xb371b958U: // Vom Feuer VF-G1
    case 0xacbf3e81U: // Hillinger M306
    case 0xcf339c0dU: // Hillinger M306 TMR
    case 0x77080f3eU: // Wortham W-14
        return WeaponClass::Rifle;

    // Sniper Rifles (7)
    case 0xf6f083a9U: // Fairview FF-50
    case 0x2f824957U: // Fairview FF-SR
    case 0x13a8dc79U: // Fortune & Son Laird 350
    case 0xe685e32fU: // Hawk & Little Mediator
    case 0x3db03763U: // Shrewsbury SM-69
    case 0xc4e9d4edU: // Shrewsbury SMS-01
    case 0x5694b416U: // Wortham W-22
        return WeaponClass::Sniper;

    // LMGs & Launchers (5)
    case 0xd1882243U: // AdB M350
    case 0xf2fb85f4U: // Goodwin LMG 6
    case 0x7115d13aU: // Deever Tech GLR40
    case 0x1fef3cbdU: // Hauners H-AT
    case 0x9a605b86U: // Hillinger Boomer
        return WeaponClass::Heavy;

    // Throwables (9)
    case 0x665a20b5U: // Basketball
    case 0x82ace2d4U: // Flash Grenade
    case 0x300aea9fU: // Football
    case 0xc24e18bfU: // Frag Grenade
    case 0x9bfbea47U: // Mini Football
    case 0x517ab3f0U: // Molotov
    case 0x25eae03cU: // Sticky Bomb
    case 0xc35c9bf1U: // Volleyball
    case 0x48281305U: // Wheee Disc
    // Melee (33)
    case 0xa856495aU: // Aluminum Bat
    case 0x29e48687U: // Baseball Bat
    case 0x304358edU: // Baton
    case 0xe9578d10U: // Brass Knuckles
    case 0x8d6185fcU: // Bushcraft Knife
    case 0x98e79c22U: // Chef's Knife
    case 0x3bb4edf6U: // Claw Hammer
    case 0xd5b28de0U: // Cleaver
    case 0x92b24a47U: // Club Hammer
    case 0x4969611cU: // Combat Knife
    case 0xd39bacd9U: // Crowbar
    case 0xec26da4aU: // Diving Knife
    case 0xbb98e9a9U: // EDC Knife
    case 0x1f1a340cU: // Fillet Knife
    case 0x74fbf8d2U: // Golf Club (Classic)
    case 0x0208ac5fU: // Golf Club (Driver)
    case 0x1d1eabbbU: // Golf Club (Iron)
    case 0x2b14d923U: // Golf Club (Wedge)
    case 0x6b992eeeU: // Hunting Knife
    case 0xed6e6008U: // Machete
    case 0x72e7b75cU: // Mallet
    case 0x2edafb4bU: // Pipe
    case 0x2ada4ba0U: // Pipe Wrench
    case 0x25dcbaccU: // Pool Cue
    case 0xfb1f3128U: // Shovel
    case 0x027df103U: // Sledgehammer
    case 0x44b3e022U: // Spade
    case 0xa17b7528U: // Survival Knife
    case 0x3def9f33U: // Switchblade
    case 0x7b806aceU: // Tennis Racket
    case 0xc64cc482U: // Torque Wrench
    case 0x8a545ec9U: // Vegetable Knife
    case 0x535741a4U: // Wrench
    // Tools (5)
    case 0x9b1c613cU: // Binoculars
    case 0xa6023444U: // Camera
    case 0xccca787dU: // Fishing Rod
    case 0xa2fb1caeU: // Gas Can
    case 0xd17e2826U: // Metal Detector
        return WeaponClass::MeleeOrTool;

    default:
        // Fallback for any unlisted firearm / mission weapon
        return WeaponClass::Rifle;
    }
}

// ---------------------------------------------------------------------------
// Configuration (auto-created, upgraded, and hot-reloaded from impulse.ini)
// ---------------------------------------------------------------------------
struct Config {
    float gain                = 1.00f;
    float motor_floor         = 0.08f;
    float max_trigger         = 1.00f;
    bool  hot_reload          = true;
    bool  log_telemetry       = false;

    // Braking / ABS (LT)
    float brake_gain          = 0.14f;
    float abs_freq_hz         = 15.0f;
    float abs_min_brake       = 0.55f;
    float abs_gain            = 0.25f;
    float abs_min_decel       = 3.0f;
    float abs_min_slip_deg    = 6.0f;
    float wheel_abs_gain      = 0.36f;

    // Launch / Wheelspin / Drift (RT)
    float launch_min_throttle = 0.75f;
    float launch_gain         = 0.45f;
    float launch_min_speed    = 1.0f;
    float launch_max_speed    = 22.0f;
    float drift_min_angle     = 8.0f;
    float drift_gain          = 0.55f;
    float drift_min_speed     = 8.0f;
    float wheel_drive_gain    = 0.55f;
    float wheel_side_gain     = 0.35f;

    // Shifts, Engine Damage, Impacts, Landings
    float shift_gain          = 0.00f;
    float damage_gain         = 0.22f;
    float impact_gain         = 0.60f;
    float landing_gain        = 0.55f;

    // Forza-style road surface feedback
    float surface_bump_gain   = 0.28f;
    float surface_grain_gain  = 0.22f;

    // On-foot weapons global controls + flat fallback
    bool  weapon_profiles     = true;
    float aim_hold_gain       = 0.00f; // Global static hold rumble on LT (0.00 = silent)
    WeaponProfile flat_weapon{ 0.28f, 0.30f, 0.62f, 65, 0.20f, 0.26f, 0.38f, 50, 1.15f, 90, 14.0f, 0.10f };

    // Per-class weapon profiles (RT-focused gunfire, minimal LT recoil echo)
    WeaponProfile wp_pistol  { 0.18f, 0.22f, 0.55f, 45, 0.16f, 0.24f, 0.32f, 40, 1.00f,  75, 12.0f, 0.08f };
    WeaponProfile wp_smg     { 0.22f, 0.25f, 0.58f, 50, 0.18f, 0.22f, 0.35f, 40, 0.95f,  60, 22.0f, 0.08f };
    WeaponProfile wp_rifle   { 0.28f, 0.30f, 0.62f, 65, 0.20f, 0.26f, 0.38f, 50, 1.15f,  90, 14.0f, 0.10f };
    WeaponProfile wp_shotgun { 0.34f, 0.36f, 0.68f, 80, 0.26f, 0.34f, 0.45f, 60, 1.30f, 165,  8.0f, 0.16f };
    WeaponProfile wp_sniper  { 0.38f, 0.40f, 0.72f, 85, 0.24f, 0.34f, 0.48f, 55, 1.30f, 155,  8.0f, 0.14f };
    WeaponProfile wp_heavy   { 0.42f, 0.42f, 0.75f, 90, 0.28f, 0.35f, 0.45f, 60, 1.35f, 160, 10.0f, 0.18f };

    const WeaponProfile& ProfileFor(WeaponClass cls) const {
        if (!weapon_profiles) return flat_weapon;
        switch (cls) {
        case WeaponClass::Pistol:  return wp_pistol;
        case WeaponClass::SMG:     return wp_smg;
        case WeaponClass::Rifle:   return wp_rifle;
        case WeaponClass::Shotgun: return wp_shotgun;
        case WeaponClass::Sniper:  return wp_sniper;
        case WeaponClass::Heavy:   return wp_heavy;
        default:                   return wp_rifle;
        }
    }
};

// Lock-free double-buffered configuration for thread-safe hot-reload
static Config           g_cfg_slots[2]{};
static std::atomic<int> g_cfg_idx{ 0 };

static const Config& ActiveConfig() {
    return g_cfg_slots[g_cfg_idx.load(std::memory_order_acquire)];
}

// ---------------------------------------------------------------------------
// Time and math utilities
// ---------------------------------------------------------------------------
static uint64_t now_ms() {
    static auto start = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start
        ).count()
    );
}

static float eased(float v, float onset, float full) {
    float t = std::clamp((v - onset) / (full - onset), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static float follow(float cur, float to, float dt, float up, float down) {
    float tc = (to > cur) ? up : down;
    return cur + (to - cur) * (1.0f - std::exp(-dt / tc));
}

static float shape(float v, const Config& c) {
    if (std::isnan(v) || v <= 0.0f || c.gain <= 0.0f) return 0.0f;
    v *= c.gain;
    if (v < 0.02f) return 0.0f;
    return std::clamp(std::max(v, c.motor_floor), 0.0f, c.max_trigger);
}

struct Pulse {
    uint64_t start = 0;
    uint64_t end = 0;
    float strength = 0.0f;

    float at(uint64_t now) const {
        if (end <= start || now >= end) return 0.0f;
        float t = static_cast<float>(now - start) / static_cast<float>(end - start);
        return strength * (1.0f - std::clamp(t, 0.0f, 1.0f));
    }

    static Pulse start_pulse(uint64_t now, uint64_t ms, float s) {
        return { now, now + ms, s };
    }
};

// ---------------------------------------------------------------------------
// Thread-safe logging and impulse.ini next to the mod
// ---------------------------------------------------------------------------
static std::string      g_dir_path;
static std::string      g_log_path = "impulse_log.txt";
static std::string      g_ini_path = "impulse.ini";
static CRITICAL_SECTION g_log_cs;
static bool             g_log_cs_init = false;
static FILETIME         g_ini_mtime{};
static bool             g_ini_mtime_valid = false;

static void InitPaths(HMODULE hMod) {
    char path[MAX_PATH]{};
    if (GetModuleFileNameA(hMod, path, MAX_PATH) > 0) {
        std::string s(path);
        size_t pos = s.find_last_of("\\/");
        if (pos != std::string::npos) {
            g_dir_path = s.substr(0, pos + 1);
            g_log_path = g_dir_path + "impulse_log.txt";
            g_ini_path = g_dir_path + "impulse.ini";
        }
    }
}

static void ResetLogFile() {
    if (!g_log_cs_init) return;
    EnterCriticalSection(&g_log_cs);
    FILE* f = nullptr;
    if (fopen_s(&f, g_log_path.c_str(), "w") == 0 && f) {
        fprintf(f, "--- ImpulseTriggersMod v1.2 (Telemetry + Forza Surface + RT-Focused Weapons) ---\n");
        fclose(f);
    }
    LeaveCriticalSection(&g_log_cs);
}

static void LogFmt(const char* fmt, ...) {
    if (!g_log_cs_init) return;
    EnterCriticalSection(&g_log_cs);
    FILE* f = nullptr;
    if (fopen_s(&f, g_log_path.c_str(), "a") == 0 && f) {
        va_list args;
        va_start(args, fmt);
        fprintf(f, "[%llu ms] ", static_cast<unsigned long long>(now_ms()));
        vfprintf(f, fmt, args);
        fprintf(f, "\n");
        va_end(args);
        fclose(f);
    }
    LeaveCriticalSection(&g_log_cs);
}

static bool GetIniMTime(FILETIME& out) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(g_ini_path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    out = fad.ftLastWriteTime;
    return true;
}

static void WriteIniFloat(const char* section, const char* key, float val) {
    char buf[32]{};
    sprintf_s(buf, "%.2f", val);
    WritePrivateProfileStringA(section, key, buf, g_ini_path.c_str());
}

static void WriteIniInt(const char* section, const char* key, int val) {
    char buf[32]{};
    sprintf_s(buf, "%d", val);
    WritePrivateProfileStringA(section, key, buf, g_ini_path.c_str());
}

static float ReadIniFloat(const char* section, const char* key, float def, bool write_missing) {
    char buf[64]{};
    DWORD n = GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), g_ini_path.c_str());
    if (n == 0) {
        if (write_missing) WriteIniFloat(section, key, def);
        return def;
    }
    char* end = nullptr;
    float v = std::strtof(buf, &end);
    return (end != buf && std::isfinite(v)) ? v : def;
}

static uint64_t ReadIniMs(const char* section, const char* key, uint64_t def, uint64_t lo, uint64_t hi, bool write_missing) {
    char buf[64]{};
    DWORD n = GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), g_ini_path.c_str());
    if (n == 0) {
        if (write_missing) WriteIniInt(section, key, static_cast<int>(def));
        return def;
    }
    char* end = nullptr;
    long v = std::strtol(buf, &end, 10);
    if (end == buf || v < 0) return def;
    return std::clamp(static_cast<uint64_t>(v), lo, hi);
}

static void UpgradeWeaponRecoilIni(const char* section, const WeaponProfile& p) {
    WriteIniFloat(section, "shot_gain",    p.shot_gain);
    WriteIniInt(section,   "shot_ms",      static_cast<int>(p.shot_ms));
    WriteIniFloat(section, "shot_freq_hz", p.shot_freq_hz);
    WriteIniFloat(section, "lt_bleed",     p.lt_bleed);
}

static void LoadWeaponProfileIni(const char* section, WeaponProfile& p, bool write_missing) {
    p.aim_pull     = std::clamp(ReadIniFloat(section, "aim_pull",     p.aim_pull,     write_missing), 0.0f, 1.0f);
    p.aim_lock     = std::clamp(ReadIniFloat(section, "aim_lock",     p.aim_lock,     write_missing), 0.0f, 1.0f);
    p.trigger_pull = std::clamp(ReadIniFloat(section, "trigger_pull", p.trigger_pull, write_missing), 0.0f, 1.0f);
    p.trigger_wall = std::clamp(ReadIniFloat(section, "trigger_wall", p.trigger_wall, write_missing), 0.0f, 1.0f);
    p.shot_gain    = std::clamp(ReadIniFloat(section, "shot_gain",    p.shot_gain,    write_missing), 0.0f, 1.5f);
    p.shot_ms      = ReadIniMs(section, "shot_ms", p.shot_ms, 20, 300, write_missing);
    p.shot_freq_hz = std::clamp(ReadIniFloat(section, "shot_freq_hz", p.shot_freq_hz, write_missing), 4.0f, 40.0f);
    p.lt_bleed     = std::clamp(ReadIniFloat(section, "lt_bleed",     p.lt_bleed,     write_missing), 0.0f, 1.0f);
}

static void LoadIniIntoConfig(bool is_startup) {
    Config c{}; // starts from clean defaults

    if (is_startup) {
        DWORD attr = GetFileAttributesA(g_ini_path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            FILE* f = nullptr;
            if (fopen_s(&f, g_ini_path.c_str(), "w") == 0 && f) {
                fprintf(f,
                    "; Xbox Impulse Triggers settings (hot-reloads automatically while playing)\n"
                    "[General]\n"
                    "gain=1.00\n"
                    "hot_reload=1\n"
                    "log_telemetry=0\n"
                    "weapons_preset_ver=5\n\n"
                    "[Vehicle]\n"
                    "brake_gain=0.14\n"
                    "wheel_abs_gain=0.36\n"
                    "wheel_drive_gain=0.55\n"
                    "wheel_side_gain=0.35\n"
                    "shift_gain=0.00\n"
                    "damage_gain=0.22\n"
                    "impact_gain=0.60\n"
                    "landing_gain=0.55\n\n"
                    "[Surface]\n"
                    "; Road surface feedback (bumps/curbs and gravel/dirt roads)\n"
                    "surface_bump_gain=0.28\n"
                    "surface_grain_gain=0.22\n\n"
                    "[Weapons]\n"
                    "; weapon_profiles=1 enables per-class tuning below (0 uses flat values)\n"
                    "weapon_profiles=1\n"
                    "aim_hold_gain=0.00\n"
                    "aim_pull_gain=0.28\n"
                    "aim_lock_gain=0.30\n"
                    "trigger_pull_gain=0.20\n"
                    "trigger_wall_gain=0.26\n"
                    "shot_gain=1.15\n\n"
                    "[Weapon.Pistol]\n"
                    "aim_pull=0.18\n"
                    "aim_lock=0.22\n"
                    "trigger_pull=0.16\n"
                    "trigger_wall=0.24\n"
                    "shot_gain=1.00\n"
                    "shot_ms=75\n"
                    "shot_freq_hz=12.00\n"
                    "lt_bleed=0.08\n\n"
                    "[Weapon.SMG]\n"
                    "aim_pull=0.22\n"
                    "aim_lock=0.25\n"
                    "trigger_pull=0.18\n"
                    "trigger_wall=0.22\n"
                    "shot_gain=0.95\n"
                    "shot_ms=60\n"
                    "shot_freq_hz=22.00\n"
                    "lt_bleed=0.08\n\n"
                    "[Weapon.Rifle]\n"
                    "aim_pull=0.28\n"
                    "aim_lock=0.30\n"
                    "trigger_pull=0.20\n"
                    "trigger_wall=0.26\n"
                    "shot_gain=1.15\n"
                    "shot_ms=90\n"
                    "shot_freq_hz=14.00\n"
                    "lt_bleed=0.10\n\n"
                    "[Weapon.Shotgun]\n"
                    "aim_pull=0.34\n"
                    "aim_lock=0.36\n"
                    "trigger_pull=0.26\n"
                    "trigger_wall=0.34\n"
                    "shot_gain=1.30\n"
                    "shot_ms=165\n"
                    "shot_freq_hz=8.00\n"
                    "lt_bleed=0.16\n\n"
                    "[Weapon.Sniper]\n"
                    "aim_pull=0.38\n"
                    "aim_lock=0.40\n"
                    "trigger_pull=0.24\n"
                    "trigger_wall=0.34\n"
                    "shot_gain=1.30\n"
                    "shot_ms=155\n"
                    "shot_freq_hz=8.00\n"
                    "lt_bleed=0.14\n\n"
                    "[Weapon.Heavy]\n"
                    "aim_pull=0.42\n"
                    "aim_lock=0.42\n"
                    "trigger_pull=0.28\n"
                    "trigger_wall=0.35\n"
                    "shot_gain=1.35\n"
                    "shot_ms=160\n"
                    "shot_freq_hz=10.00\n"
                    "lt_bleed=0.18\n"
                );
                fclose(f);
                LogFmt("Created default config: %s", g_ini_path.c_str());
            }
        } else {
            UINT ver = GetPrivateProfileIntA("General", "weapons_preset_ver", 1, g_ini_path.c_str());
            if (ver < 5) {
                if (ver < 3) {
                    WriteIniFloat("Weapons", "aim_pull_gain",     c.flat_weapon.aim_pull);
                    WriteIniFloat("Weapons", "aim_lock_gain",     c.flat_weapon.aim_lock);
                    WriteIniFloat("Weapons", "aim_hold_gain",     c.aim_hold_gain);
                    WriteIniFloat("Weapons", "trigger_pull_gain", c.flat_weapon.trigger_pull);
                    WriteIniFloat("Weapons", "trigger_wall_gain", c.flat_weapon.trigger_wall);
                }
                WriteIniFloat("Weapons", "shot_gain", c.flat_weapon.shot_gain);
                UpgradeWeaponRecoilIni("Weapon.Pistol",  c.wp_pistol);
                UpgradeWeaponRecoilIni("Weapon.SMG",     c.wp_smg);
                UpgradeWeaponRecoilIni("Weapon.Rifle",   c.wp_rifle);
                UpgradeWeaponRecoilIni("Weapon.Shotgun", c.wp_shotgun);
                UpgradeWeaponRecoilIni("Weapon.Sniper",  c.wp_sniper);
                UpgradeWeaponRecoilIni("Weapon.Heavy",   c.wp_heavy);
                WritePrivateProfileStringA("General", "weapons_preset_ver", "5", g_ini_path.c_str());
                LogFmt("Upgraded impulse.ini to preset v5 (RT-focused gunfire, minimal LT recoil echo)");
            }
        }
    }

    const bool wm = is_startup;
    c.gain               = std::clamp(ReadIniFloat("General", "gain", c.gain, wm), 0.0f, 2.0f);
    c.hot_reload         = ReadIniFloat("General", "hot_reload", 1.0f, wm) >= 0.5f;
    c.log_telemetry      = ReadIniFloat("General", "log_telemetry", 0.0f, wm) >= 0.5f;

    c.brake_gain         = std::clamp(ReadIniFloat("Vehicle", "brake_gain", c.brake_gain, wm), 0.0f, 1.0f);
    c.wheel_abs_gain     = std::clamp(ReadIniFloat("Vehicle", "wheel_abs_gain", c.wheel_abs_gain, wm), 0.0f, 1.0f);
    c.wheel_drive_gain   = std::clamp(ReadIniFloat("Vehicle", "wheel_drive_gain", c.wheel_drive_gain, wm), 0.0f, 1.0f);
    c.wheel_side_gain    = std::clamp(ReadIniFloat("Vehicle", "wheel_side_gain", c.wheel_side_gain, wm), 0.0f, 1.0f);
    c.shift_gain         = std::clamp(ReadIniFloat("Vehicle", "shift_gain", c.shift_gain, wm), 0.0f, 1.0f);
    c.damage_gain        = std::clamp(ReadIniFloat("Vehicle", "damage_gain", c.damage_gain, wm), 0.0f, 1.0f);
    c.impact_gain        = std::clamp(ReadIniFloat("Vehicle", "impact_gain", c.impact_gain, wm), 0.0f, 1.0f);
    c.landing_gain       = std::clamp(ReadIniFloat("Vehicle", "landing_gain", c.landing_gain, wm), 0.0f, 1.0f);

    c.surface_bump_gain  = std::clamp(ReadIniFloat("Surface", "surface_bump_gain", c.surface_bump_gain, wm), 0.0f, 1.0f);
    c.surface_grain_gain = std::clamp(ReadIniFloat("Surface", "surface_grain_gain", c.surface_grain_gain, wm), 0.0f, 1.0f);

    c.weapon_profiles          = ReadIniFloat("Weapons", "weapon_profiles", 1.0f, wm) >= 0.5f;
    c.aim_hold_gain            = std::clamp(ReadIniFloat("Weapons", "aim_hold_gain", c.aim_hold_gain, wm), 0.0f, 1.0f);
    c.flat_weapon.aim_pull     = std::clamp(ReadIniFloat("Weapons", "aim_pull_gain", c.flat_weapon.aim_pull, wm), 0.0f, 1.0f);
    c.flat_weapon.aim_lock     = std::clamp(ReadIniFloat("Weapons", "aim_lock_gain", c.flat_weapon.aim_lock, wm), 0.0f, 1.0f);
    c.flat_weapon.trigger_pull = std::clamp(ReadIniFloat("Weapons", "trigger_pull_gain", c.flat_weapon.trigger_pull, wm), 0.0f, 1.0f);
    c.flat_weapon.trigger_wall = std::clamp(ReadIniFloat("Weapons", "trigger_wall_gain", c.flat_weapon.trigger_wall, wm), 0.0f, 1.0f);
    c.flat_weapon.shot_gain    = std::clamp(ReadIniFloat("Weapons", "shot_gain", c.flat_weapon.shot_gain, wm), 0.0f, 1.5f);

    LoadWeaponProfileIni("Weapon.Pistol",  c.wp_pistol,  wm);
    LoadWeaponProfileIni("Weapon.SMG",     c.wp_smg,     wm);
    LoadWeaponProfileIni("Weapon.Rifle",   c.wp_rifle,   wm);
    LoadWeaponProfileIni("Weapon.Shotgun", c.wp_shotgun, wm);
    LoadWeaponProfileIni("Weapon.Sniper",  c.wp_sniper,  wm);
    LoadWeaponProfileIni("Weapon.Heavy",   c.wp_heavy,   wm);

    int cur = g_cfg_idx.load(std::memory_order_relaxed);
    int next = 1 - cur;
    g_cfg_slots[next] = c;
    g_cfg_idx.store(next, std::memory_order_release);

    FILETIME mt{};
    if (GetIniMTime(mt)) {
        g_ini_mtime = mt;
        g_ini_mtime_valid = true;
    }
}

static void CheckHotReloadIni() {
    if (!ActiveConfig().hot_reload) return;
    FILETIME mt{};
    if (!GetIniMTime(mt)) return;
    if (!g_ini_mtime_valid || CompareFileTime(&mt, &g_ini_mtime) != 0) {
        Sleep(40); // Let the editor finish flushing the file
        LoadIniIntoConfig(false);
        LogFmt("Hot-reloaded impulse.ini (gain=%.2f, weapon_profiles=%d)",
               ActiveConfig().gain, ActiveConfig().weapon_profiles ? 1 : 0);
    }
}

// ---------------------------------------------------------------------------
// Build 1.0.2.1 RVAs (from scripthook.rs, impulse.rs, wheels.rs, vehicle.rs)
// ---------------------------------------------------------------------------
static constexpr uint64_t RVA_SCRIPT_UPDATE       = 0x4f677a0ULL;
static constexpr uint8_t  UPDATE_ALL_PROLOGUE[12] = {
    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x28
};

struct NativeDef {
    const char* name;
    uint64_t    rva;
    uint64_t    hash;
};

static constexpr NativeDef N_PLAYER_PED_ID             = { "PLAYER_PED_ID",             0x4504480ULL, 0x6471f11ff69d8a77ULL };
static constexpr NativeDef N_GET_VEHICLE_PED_IS_IN     = { "GET_VEHICLE_PED_IS_IN",     0x4bf5050ULL, 0xe5d157829f6b52feULL };
static constexpr NativeDef N_GET_ENTITY_SPEED          = { "GET_ENTITY_SPEED",          0x3c0a900ULL, 0x5acc207e04945aefULL };
static constexpr NativeDef N_GET_ENTITY_SPEED_VECTOR   = { "GET_ENTITY_SPEED_VECTOR",   0x3c0a880ULL, 0x95be623a0d24f67eULL };
static constexpr NativeDef N_IS_ENTITY_IN_AIR          = { "IS_ENTITY_IN_AIR",          0x3c0ded0ULL, 0xb68dff497791c813ULL };
static constexpr NativeDef N_GET_VEHICLE_ENGINE_HEALTH = { "GET_VEHICLE_ENGINE_HEALTH", 0x4a865d0ULL, 0xbc4ddf7e6f240053ULL };

static constexpr NativeDef ALL_NATIVES[6] = {
    N_PLAYER_PED_ID,
    N_GET_VEHICLE_PED_IS_IN,
    N_GET_ENTITY_SPEED,
    N_GET_ENTITY_SPEED_VECTOR,
    N_IS_ENTITY_IN_AIR,
    N_GET_VEHICLE_ENGINE_HEALTH,
};

// vehicle.rs offsets
static constexpr uint64_t RVA_UI_FRONTEND_ACTIVE = 0x09848c01ULL;
static constexpr uint64_t RVA_USER_PAUSE         = 0x0abbe2e0ULL;
static constexpr uint64_t RVA_MENU_PAUSE         = 0x0abbe2e1ULL;
static constexpr uint64_t RVA_SYS_PAUSE          = 0x07446278ULL;
static constexpr uint64_t RVA_LOCAL_PLAYER       = 0x0ab56e38ULL;
static constexpr uint64_t RVA_PED_COMP_STRIDE    = 0x0abbeeccULL;
static constexpr uint64_t RVA_PED_COMP_MAP       = 0x0abbeed8ULL;
static constexpr uint64_t RVA_PED_COMP_POOLS     = 0x0abbeee8ULL;
static constexpr uint32_t PED_COMP_VEH_ALT       = 0x46;
static constexpr uint32_t PED_COMP_VEHICLE       = 0x47;
static constexpr uint32_t PED_COMP_WEAPON        = 0x4b;
static constexpr uint64_t PED_WEAPON_HASH_OFF    = 0x1714ULL;
static constexpr uint32_t PED_IN_VEHICLE_BIT     = 0x20U;
static constexpr uint8_t  ENTITY_TYPE_VEHICLE    = 2;
static constexpr uint8_t  ENTITY_TYPE_PED        = 3;
static constexpr uint32_t INVALID_HANDLE_IDX     = 0x0001ffffU;

// wheels.rs offsets
static constexpr uint64_t RVA_COMP_WIDTH         = 0x0abbdfe4ULL;
static constexpr uint64_t RVA_COMP_MAP           = 0x0abbdff0ULL;
static constexpr uint64_t RVA_COMP_POOLS         = 0x0abbe000ULL;
static constexpr uint32_t COMP_WHEELS            = 50;
static constexpr uint64_t WHEELS_SIZE            = 0x400ULL;
static constexpr uint64_t RVA_WHEELS_VTABLE      = 0x6545ed0ULL;
static constexpr size_t   MOST_WHEELS            = 16;

// ---------------------------------------------------------------------------
// Safe memory reads via ReadProcessMemory
// ---------------------------------------------------------------------------
static bool ReadMem(uint64_t addr, void* out, size_t size) {
    if (addr < 0x10000ULL || (addr >> 47) != 0) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, size, &got) != 0 && got == size;
}

template <typename T>
static bool ReadVal(uint64_t addr, T& out) {
    return ReadMem(addr, &out, sizeof(T));
}

static bool PtrOk(uint64_t at)    { return at >= 0x10000ULL && (at >> 47) == 0 && (at & 3ULL) == 0; }
static bool PtrOkU16(uint64_t at) { return at >= 0x10000ULL && (at >> 47) == 0 && (at & 1ULL) == 0; }

static float ReadF32LE(const uint8_t* b, size_t at) {
    float v = 0.0f;
    memcpy(&v, b + at, sizeof(v));
    return v;
}

static uint32_t ReadU32LE(const uint8_t* b, size_t at) {
    uint32_t v = 0;
    memcpy(&v, b + at, sizeof(v));
    return v;
}

static uint64_t ReadU64LE(const uint8_t* b, size_t at) {
    uint64_t v = 0;
    memcpy(&v, b + at, sizeof(v));
    return v;
}

// ---------------------------------------------------------------------------
// Native handler verification via stub_hash (from scripthook.rs)
// ---------------------------------------------------------------------------
static bool StubHash(uint64_t base, uint64_t img_size, uint64_t at, uint64_t& out_hash) {
    if (at < base || at + 64 > base + img_size) return false;
    uint8_t code[64]{};
    if (!ReadMem(at, code, sizeof(code))) return false;

    size_t guard = SIZE_MAX;
    for (size_t i = 0; i + 10 <= sizeof(code); ++i) {
        if (code[i] == 0x83 && code[i + 1] == 0x79 && code[i + 2] == 0x10 && code[i + 3] == 0x00) {
            guard = i;
            break;
        }
    }
    if (guard == SIZE_MAX) return false;

    uint64_t target = 0;
    size_t limit = std::min(guard + 16, sizeof(code) - 1);
    for (size_t j = guard + 4; j < limit; ++j) {
        if (code[j] == 0x78) {
            int8_t rel8 = static_cast<int8_t>(code[j + 1]);
            target = static_cast<uint64_t>(static_cast<int64_t>(at + j + 2) + rel8);
            break;
        }
        if (j + 6 <= sizeof(code) && code[j] == 0x0f && code[j + 1] == 0x88) {
            int32_t rel32 = 0;
            memcpy(&rel32, code + j + 2, 4);
            target = static_cast<uint64_t>(static_cast<int64_t>(at + j + 6) + rel32);
            break;
        }
    }
    if (target < base || target + 26 > base + img_size) return false;

    uint8_t branch[26]{};
    if (!ReadMem(target, branch, sizeof(branch))) return false;

    for (size_t j = 0; j < 16; ++j) {
        if (branch[j] == 0x48 && branch[j + 1] >= 0xb8 && branch[j + 1] <= 0xbf) {
            uint64_t h = ReadU64LE(branch, j + 2);
            if (h != 0) {
                out_hash = h;
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Script native invocation context (from scripthook.rs)
// ---------------------------------------------------------------------------
struct alignas(16) NativeContext {
    uint64_t* args_at;
    uint64_t* ret_at;
    int32_t   count;
    uint32_t  reserved;
    uint64_t  _pad;
    uint64_t  args[32];
    uint64_t  ret[4];
};

static_assert(offsetof(NativeContext, count) == 0x10, "NativeContext::count offset");
static_assert(offsetof(NativeContext, args)  == 0x20, "NativeContext::args offset");
static_assert(offsetof(NativeContext, ret)   == 0x120, "NativeContext::ret offset");

struct NativeRet {
    uint64_t v[4];
};

static float F32Low(uint64_t word) {
    uint32_t bits = static_cast<uint32_t>(word & 0xFFFFFFFFULL);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static NativeRet CallNative(uint64_t base, uint64_t rva, const uint64_t* args, int count) {
    NativeContext c{};
    int n = std::min(count, 32);
    c.count = n;
    for (int i = 0; i < n; ++i) c.args[i] = args[i];
    c.args_at = c.args;
    c.ret_at  = c.ret;
    using Handler_t = void(__fastcall*)(NativeContext*);
    auto fn = reinterpret_cast<Handler_t>(base + rva);
    fn(&c);
    NativeRet out{};
    for (int i = 0; i < 4; ++i) out.v[i] = c.ret[i];
    return out;
}

// ---------------------------------------------------------------------------
// Player, weapon, and vehicle component readers (from vehicle.rs + wheels.rs)
// ---------------------------------------------------------------------------
static bool InPlay(uint64_t base) {
    uint8_t ui = 1, up = 1, mp = 1, sp = 1;
    uint64_t lp = 0;
    if (!ReadVal(base + RVA_UI_FRONTEND_ACTIVE, ui) || ui != 0) return false;
    if (!ReadVal(base + RVA_USER_PAUSE, up) || up != 0) return false;
    if (!ReadVal(base + RVA_MENU_PAUSE, mp) || mp != 0) return false;
    if (!ReadVal(base + RVA_SYS_PAUSE, sp) || sp != 0) return false;
    if (!ReadVal(base + RVA_LOCAL_PLAYER, lp) || !PtrOk(lp)) return false;
    return true;
}

static bool EcsSlotPtrWithSize(uint32_t ent_idx, uint32_t stride, uint64_t map, uint64_t pools,
                               uint32_t comp_id, uint64_t& out_ptr, uint64_t& out_size) {
    if (ent_idx == INVALID_HANDLE_IDX || stride < 1 || stride > 512 || comp_id >= stride ||
        !PtrOkU16(map) || !PtrOk(pools)) {
        return false;
    }
    uint16_t slot = 0xffff;
    uint64_t slot_addr = map + (static_cast<uint64_t>(ent_idx) * stride + comp_id) * 2ULL;
    if (!ReadVal(slot_addr, slot) || slot == 0xffff) return false;

    uint64_t entry[2]{};
    if (!ReadMem(pools + static_cast<uint64_t>(comp_id) * 16ULL, entry, sizeof(entry))) return false;
    uint64_t pool_base = entry[0];
    uint64_t elem_size = entry[1];
    if (!PtrOk(pool_base) || elem_size < 1 || elem_size > 0x40000ULL) return false;

    uint64_t comp = pool_base + static_cast<uint64_t>(slot) * elem_size;
    if (!PtrOk(comp)) return false;
    out_ptr = comp;
    out_size = elem_size;
    return true;
}

static bool PedCompWithSize(uint64_t base, uint32_t ped_handle, uint32_t comp_id,
                            uint64_t& out_ptr, uint64_t& out_size) {
    if ((ped_handle & 0x003e0000U) != 0x00060000U) return false;
    uint32_t stride = 0;
    uint64_t map = 0, pools = 0;
    if (!ReadVal(base + RVA_PED_COMP_STRIDE, stride)) return false;
    if (!ReadVal(base + RVA_PED_COMP_MAP, map)) return false;
    if (!ReadVal(base + RVA_PED_COMP_POOLS, pools)) return false;
    return EcsSlotPtrWithSize(ped_handle & INVALID_HANDLE_IDX, stride, map, pools, comp_id, out_ptr, out_size);
}

static uint32_t EquippedWeaponHash(uint64_t base) {
    uint64_t player = 0;
    if (!ReadVal(base + RVA_LOCAL_PLAYER, player) || !PtrOk(player)) return 0;
    uint8_t etype = 0;
    if (!ReadVal(player + 0x30ULL, etype) || etype != ENTITY_TYPE_PED) return 0;
    uint32_t ped_handle = 0;
    if (!ReadVal(player + 0x9cULL, ped_handle)) return 0;

    uint64_t comp = 0, elem_size = 0;
    if (!PedCompWithSize(base, ped_handle, PED_COMP_WEAPON, comp, elem_size)) return 0;
    if (elem_size < PED_WEAPON_HASH_OFF + 4) return 0;

    uint32_t weapon_hash = 0;
    if (!ReadVal(comp + PED_WEAPON_HASH_OFF, weapon_hash)) return 0;
    return weapon_hash;
}

static bool PlayersVehicle(uint64_t base, uint64_t& out_entity, uint32_t& out_handle) {
    uint64_t player = 0;
    if (!ReadVal(base + RVA_LOCAL_PLAYER, player) || !PtrOk(player)) return false;
    uint8_t etype = 0;
    if (!ReadVal(player + 0x30ULL, etype) || etype != ENTITY_TYPE_PED) return false;
    uint32_t ped_handle = 0;
    if (!ReadVal(player + 0x9cULL, ped_handle)) return false;

    uint64_t veh = 0;
    uint64_t comp = 0, sz = 0;
    if (PedCompWithSize(base, ped_handle, PED_COMP_VEHICLE, comp, sz)) {
        uint32_t flags = 0;
        uint64_t vptr = 0;
        if (ReadVal(comp + 0x10ULL, flags) && (flags & PED_IN_VEHICLE_BIT) != 0 &&
            ReadVal(comp + 0x898ULL, vptr) && PtrOk(vptr)) {
            uint8_t vtype = 0;
            if (ReadVal(vptr + 0x30ULL, vtype) && vtype == ENTITY_TYPE_VEHICLE) {
                veh = vptr;
            }
        }
    }
    if (veh == 0 && PedCompWithSize(base, ped_handle, PED_COMP_VEH_ALT, comp, sz)) {
        uint8_t b = 0;
        uint64_t vptr = 0;
        if (ReadVal(comp + 0xdb2ULL, b) && (b & 1) != 0 &&
            ReadVal(comp + 0xda0ULL, vptr) && PtrOk(vptr)) {
            uint8_t vtype = 0;
            if (ReadVal(vptr + 0x30ULL, vtype) && vtype == ENTITY_TYPE_VEHICLE) {
                veh = vptr;
            }
        }
    }
    if (veh == 0) return false;

    veh &= ~0x0fULL;
    uint32_t vhandle = 0;
    if (!ReadVal(veh + 0x9cULL, vhandle)) return false;
    out_entity = veh;
    out_handle = vhandle;
    return true;
}

// ---------------------------------------------------------------------------
// Per-wheel slip physics (ported from wheels.rs)
// ---------------------------------------------------------------------------
struct WheelData {
    uint64_t address = 0;
    bool     driven = false;
    bool     touches = false;
    float    rolling = 0.0f;
    float    road = 0.0f;
    float    slip = 0.0f;
    float    side = 0.0f;
    bool     consistent = false;
};

enum class WheelEvent : uint8_t { None, Spin, Brake, Lock };

struct WheelSlip {
    bool  valid = false;
    float drive = 0.0f;
    float brake = 0.0f;
    float side  = 0.0f;
};

struct WheelSeen {
    uint64_t   address = 0;
    uint64_t   last_ms = 0;
    WheelEvent kind = WheelEvent::None;
    uint64_t   since_ms = 0;
    uint32_t   times = 0;
    WheelEvent found = WheelEvent::None;
};

static bool DecodeWheel(uint64_t address, float omega, const uint8_t slip_buf[0x40],
                        uint32_t flags, float radius, uint32_t contacts, WheelData& out) {
    float side   = ReadF32LE(slip_buf, 0x00);
    float along  = ReadF32LE(slip_buf, 0x04);
    float across = ReadF32LE(slip_buf, 0x30);
    float road   = ReadF32LE(slip_buf, 0x34);

    if (!std::isfinite(omega) || !std::isfinite(radius) || !std::isfinite(side) ||
        !std::isfinite(along) || !std::isfinite(across) || !std::isfinite(road) ||
        radius < 0.1f || radius > 3.0f || std::fabs(omega) > 1000.0f ||
        std::fabs(along) > 10.001f || std::max(std::fabs(across), std::fabs(road)) > 300.0f ||
        contacts > 16) {
        return false;
    }

    float rolling  = omega * radius;
    float expected = std::clamp((rolling - road) / std::max(std::fabs(road), 0.3f), -10.0f, 10.0f);
    float way      = std::copysign(1.0f, (std::fabs(road) > 0.3f) ? road : rolling);

    out.address    = address;
    out.driven     = (flags & 0x10U) != 0;
    out.touches    = contacts != 0;
    out.rolling    = rolling;
    out.road       = road;
    out.slip       = along * way;
    out.side       = side;
    out.consistent = std::fabs(along - expected) <= (0.08f + 0.15f * std::fabs(along));
    return true;
}

static WheelEvent ClassifyWheel(const WheelData& w, float throttle, float brake, WheelEvent before) {
    if (!w.touches || !w.consistent) return WheelEvent::None;
    float road    = std::fabs(w.road);
    float rolling = std::fabs(w.rolling);
    float braking = (w.road < -1.0f) ? throttle : brake;

    if (braking > 0.1f && road >= 3.0f) {
        if (w.slip <= -0.85f && rolling <= std::max(road * 0.1f, 0.4f)) {
            return WheelEvent::Lock;
        }
        float from = (before == WheelEvent::Brake || before == WheelEvent::Lock) ? -0.10f : -0.18f;
        if (w.slip <= from && road - std::min(rolling, road) >= 1.0f) {
            return WheelEvent::Brake;
        }
    }
    float from = (before == WheelEvent::Spin) ? 0.10f : 0.18f;
    if (w.driven && w.slip >= from && rolling - road >= 1.0f && (road >= 1.0f || rolling >= 3.0f)) {
        return WheelEvent::Spin;
    }
    return WheelEvent::None;
}

struct WheelDetector {
    uint32_t  vehicle = 0;
    WheelSeen seen[MOST_WHEELS]{};

    WheelSlip Update(uint32_t veh_handle, const WheelData* wheels, size_t count,
                     float throttle, float brake, uint64_t now) {
        if (veh_handle != vehicle) {
            *this = WheelDetector{};
            vehicle = veh_handle;
        }
        WheelSlip out{};
        out.valid = true;

        bool spins = false;
        float drive = 0.0f, side = 0.0f;
        uint32_t driven = 0;

        size_t n = std::min(count, MOST_WHEELS);
        for (size_t i = 0; i < n; ++i) {
            const WheelData& w = wheels[i];
            WheelSeen& s = seen[i];

            if (s.address != w.address || (now > s.last_ms && now - s.last_ms > 300)) {
                s = WheelSeen{};
                s.address = w.address;
                s.since_ms = now;
            }
            s.last_ms = now;

            WheelEvent does = ClassifyWheel(w, throttle, brake, s.found);
            WheelEvent kind = (does == WheelEvent::Lock) ? WheelEvent::Brake : does;
            if (kind != s.kind) {
                s.kind = kind;
                s.since_ms = now;
                s.times = 0;
            }
            s.times++;
            uint64_t lasted = (now >= s.since_ms) ? (now - s.since_ms) : 0;
            bool sure = s.times >= 2 && (lasted >= 80 || (kind == WheelEvent::Spin && w.slip >= 0.65f && lasted >= 25));
            s.found = sure ? does : WheelEvent::None;

            if (!w.touches || !w.consistent) continue;

            if (s.found == WheelEvent::Spin) spins = true;
            if (s.found == WheelEvent::Brake || s.found == WheelEvent::Lock) {
                out.brake = std::max(out.brake, std::clamp(-w.slip, 0.0f, 1.0f));
            }
            if (w.driven) {
                driven++;
                drive += std::clamp(w.slip, 0.0f, 1.0f);
                side  += std::fabs(w.side);
            }
        }
        if (driven > 0) {
            out.drive = spins ? (drive / static_cast<float>(driven)) : 0.0f;
            out.side  = side / static_cast<float>(driven);
        }
        return out;
    }

    WheelSlip Read(uint64_t base, float throttle, float brake, uint64_t now) {
        uint64_t entity = 0;
        uint32_t handle = 0;
        if (!PlayersVehicle(base, entity, handle)) return {};
        if ((handle & 0x003e0000U) != 0x00040000U) return {};

        uint32_t stride = 0;
        uint64_t map = 0, pools = 0;
        if (!ReadVal(base + RVA_COMP_WIDTH, stride) ||
            !ReadVal(base + RVA_COMP_MAP, map) ||
            !ReadVal(base + RVA_COMP_POOLS, pools)) {
            return {};
        }

        uint64_t comp = 0, size = 0;
        if (!EcsSlotPtrWithSize(handle & INVALID_HANDLE_IDX, stride, map, pools, COMP_WHEELS, comp, size)) {
            return {};
        }
        if (size != WHEELS_SIZE) return {};

        uint8_t head[0xa0]{};
        if (!ReadMem(comp, head, sizeof(head))) return {};
        uint32_t count = ReadU32LE(head, 0x94);
        if (ReadU64LE(head, 0x00) != base + RVA_WHEELS_VTABLE ||
            (ReadU64LE(head, 0x08) & ~15ULL) != entity ||
            count < 1 || count > MOST_WHEELS) {
            return {};
        }

        uint64_t list = ReadU64LE(head, 0x98);
        WheelData wheels[MOST_WHEELS]{};
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t waddr = 0;
            if (!ReadVal(list + 8ULL * i, waddr)) return {};
            uint8_t meta[0x40]{};
            if (!ReadMem(waddr + 0x1160ULL, meta, sizeof(meta))) return {};
            if ((ReadU64LE(meta, 0x00) & ~15ULL) != entity || ReadU64LE(meta, 0x28) != waddr) {
                return {};
            }

            float omega = 0.0f, radius = 0.0f;
            uint32_t contacts = 0;
            uint8_t slip_buf[0x40]{};
            if (!ReadVal(waddr + 0x14ULL, omega) ||
                !ReadMem(waddr + 0xb60ULL, slip_buf, sizeof(slip_buf)) ||
                !ReadVal(waddr + 0x1290ULL, radius) ||
                !ReadVal(waddr + 0xa0ULL, contacts)) {
                return {};
            }
            if (!DecodeWheel(waddr, omega, slip_buf, ReadU32LE(meta, 0x38), radius, contacts, wheels[i])) {
                return {};
            }
        }
        return Update(handle, wheels, count, throttle, brake, now);
    }
};

// ---------------------------------------------------------------------------
// Vehicle feedback model (ported from impulse.rs + vertical surface bumps)
// ---------------------------------------------------------------------------
struct VehicleSample {
    bool      valid = false;
    bool      airborne = false;
    float     speed = 0.0f;
    float     local[3]{};
    float     engine_health = 1.0f;
    float     throttle = 0.0f;
    float     brake = 0.0f;
    uint64_t  now = 0;
    WheelSlip slip{};
};

static uint32_t GearForSpeed(float speed) {
    if (speed < 5.0f)  return 1;
    if (speed < 12.0f) return 2;
    if (speed < 22.0f) return 3;
    if (speed < 35.0f) return 4;
    return 5;
}

struct VehicleEngine {
    bool     have_prev = false;
    uint64_t prev_ms = 0;
    float    prev_speed = 0.0f;
    float    prev_forward = 0.0f;
    float    prev_vertical = 0.0f;
    float    a_long = 0.0f;
    bool     was_air = false;
    uint32_t prev_gear = 1;
    float    abs_phase = 0.0f;
    float    damage_phase = 0.0f;
    float    wheel_lt = 0.0f;
    float    wheel_rt = 0.0f;
    Pulse    shift{};
    Pulse    impact{};
    Pulse    landing{};
    Pulse    bump{};

    void Reset() { *this = VehicleEngine{}; }

    void Update(const VehicleSample& s, const Config& c, float& out_lt, float& out_rt, float& out_bump) {
        out_lt = 0.0f;
        out_rt = 0.0f;
        out_bump = 0.0f;
        if (!s.valid) {
            Reset();
            return;
        }
        float lateral  = s.local[0];
        float forward  = s.local[1];
        float vertical = s.local[2];

        if (!have_prev) {
            Reset();
            have_prev = true;
            prev_ms = s.now;
            prev_speed = s.speed;
            prev_forward = forward;
            prev_vertical = vertical;
            was_air = s.airborne;
            prev_gear = GearForSpeed(s.speed);
            return;
        }

        float dt = (s.now > prev_ms) ? (static_cast<float>(s.now - prev_ms) / 1000.0f) : 0.0f;
        if (dt <= 0.0001f || dt > 0.15f) dt = 1.0f / 60.0f;
        prev_ms = s.now;

        float speed = std::max(s.speed, 0.0f);
        float slip_deg = std::atan2(std::fabs(lateral), std::max(std::fabs(forward), 2.5f)) * (180.0f / 3.14159265f);
        float raw_long = (forward - prev_forward) / dt;
        a_long += (std::clamp(raw_long, -60.0f, 60.0f) - a_long) * 0.25f;

        float drop = prev_speed - speed;
        if (!s.airborne && drop > 5.0f && c.impact_gain > 0.0f) {
            impact = Pulse::start_pulse(s.now, 250, c.impact_gain * std::clamp(drop / 20.0f, 0.3f, 1.0f));
        }
        if (was_air && !s.airborne && c.landing_gain > 0.0f) {
            landing = Pulse::start_pulse(s.now, 180, c.landing_gain * std::clamp(std::fabs(prev_vertical) / 15.0f, 0.2f, 1.0f));
        }

        if (!was_air && !s.airborne && speed > 2.0f && c.surface_bump_gain > 0.0f) {
            float dv_z = std::fabs(vertical - prev_vertical);
            if (dv_z > 0.65f) {
                float spd_k = eased(speed, 2.0f, 12.0f);
                float strength = c.surface_bump_gain * eased(dv_z, 0.65f, 3.8f) * spd_k;
                if (strength > bump.at(s.now)) {
                    bump = Pulse::start_pulse(s.now, 85, strength);
                }
            }
        }

        uint32_t gear = GearForSpeed(speed);
        if (gear > prev_gear && s.throttle > 0.25f && c.shift_gain > 0.0f) {
            shift = Pulse::start_pulse(s.now, 120, c.shift_gain * s.throttle);
        }
        prev_gear = gear;

        float throttle = std::clamp(s.throttle, 0.0f, 1.0f);
        float brake    = std::clamp(s.brake, 0.0f, 1.0f);

        float lt = 0.0f;
        if (!s.airborne && brake > 0.18f && speed > 3.0f) {
            lt = c.brake_gain * brake;
        }
        float abs_lvl = 0.0f;
        if (s.slip.valid) {
            float to = (!s.airborne && brake > 0.1f && speed > 3.0f) ? eased(s.slip.brake, 0.08f, 0.55f) : 0.0f;
            wheel_lt = follow(wheel_lt, to, dt, 0.06f, 0.12f);
            if (wheel_lt > 0.002f) abs_lvl = c.wheel_abs_gain * wheel_lt;
        } else if (!s.airborne && brake > c.abs_min_brake && speed > 3.0f &&
                   (a_long < -c.abs_min_decel || slip_deg > c.abs_min_slip_deg)) {
            abs_lvl = c.abs_gain * brake;
        }
        if (abs_lvl > 0.0f) {
            abs_phase += TAU * std::max(c.abs_freq_hz, 1.0f) * dt;
            if (abs_phase > TAU) abs_phase -= TAU;
            lt = std::max(lt, abs_lvl * (0.5f + 0.5f * std::sin(abs_phase)));
        }

        float rt = 0.0f;
        if (s.slip.valid) {
            float to = 0.0f;
            if (!s.airborne && throttle > 0.1f && s.slip.drive > 0.0f) {
                float even = std::clamp((s.slip.drive - 0.10f) / 0.75f, 0.0f, 1.0f);
                float fast = 1.0f - 0.5f * eased(speed, 5.0f, 25.0f);
                to = c.wheel_drive_gain * (0.55f * even + 0.45f * eased(s.slip.drive, 0.10f, 0.85f)) * fast;
            }
            if (!s.airborne && speed > c.drift_min_speed) {
                to = std::max(to, c.wheel_side_gain * eased(s.slip.side, 0.25f, 0.75f) * std::clamp(speed / 15.0f, 0.0f, 1.0f));
            }
            wheel_rt = follow(wheel_rt, to, dt, 0.16f, 0.26f);
            rt = wheel_rt;
        } else {
            wheel_lt = 0.0f;
            wheel_rt = 0.0f;
            if (!s.airborne && throttle > c.launch_min_throttle &&
                speed >= c.launch_min_speed && speed < c.launch_max_speed && a_long > 1.0f) {
                rt = std::max(rt, c.launch_gain * throttle * std::clamp((a_long - 1.0f) / 5.0f, 0.0f, 1.0f));
            }
            if (!s.airborne && speed > c.drift_min_speed && slip_deg > c.drift_min_angle) {
                float ang = std::clamp((slip_deg - c.drift_min_angle) / std::max(35.0f - c.drift_min_angle, 1.0f), 0.0f, 1.0f);
                rt = std::max(rt, c.drift_gain * ang * std::clamp(speed / 15.0f, 0.0f, 1.0f));
            }
        }

        if (s.engine_health < 0.4f && throttle > 0.1f && c.damage_gain > 0.0f) {
            damage_phase += TAU * 9.0f * dt;
            if (damage_phase > TAU) damage_phase -= TAU;
            rt = std::max(rt, c.damage_gain * ((0.4f - s.engine_health) / 0.4f) * throttle * (0.5f + 0.5f * std::sin(damage_phase)));
        }

        rt = std::max(rt, shift.at(s.now));
        float both = std::max(impact.at(s.now), landing.at(s.now));
        lt = std::max(lt, both);
        rt = std::max(rt, both);

        prev_speed = speed;
        prev_forward = forward;
        prev_vertical = vertical;
        was_air = s.airborne;

        out_lt = lt;
        out_rt = rt;
        out_bump = bump.at(s.now);
    }
};

// ---------------------------------------------------------------------------
// Shared atomic state between threads (script thread <-> WGI output thread)
// ---------------------------------------------------------------------------
static HMODULE               g_hModule = nullptr;
static HANDLE                g_thread  = nullptr;
static std::atomic<bool>     g_running{ false };
static std::atomic<bool>     g_wgi_driving{ false };
static std::atomic<bool>     g_xinput_fired{ false };
static std::atomic<bool>     g_script_hooked{ false };
static std::atomic<bool>     g_script_faulted{ false };
static std::atomic<uint64_t> g_title_base{ 0 };

static std::atomic<float>    g_pad_lt{ 0.0f };
static std::atomic<float>    g_pad_rt{ 0.0f };

static std::atomic<float>    g_game_low{ 0.0f };
static std::atomic<float>    g_game_high{ 0.0f };

static std::atomic<bool>     g_in_play{ false };
static std::atomic<bool>     g_in_vehicle{ false };
static std::atomic<bool>     g_airborne{ false };
static std::atomic<uint32_t> g_weapon_hash{ 0 };
static std::atomic<bool>     g_wheels_ok{ false };
static std::atomic<float>    g_veh_speed{ 0.0f };
static std::atomic<float>    g_veh_lt{ 0.0f };
static std::atomic<float>    g_veh_rt{ 0.0f };
static std::atomic<float>    g_veh_bump{ 0.0f };

static VehicleEngine         g_engine{};
static WheelDetector         g_wheels{};
static std::atomic<uint64_t> g_last_telem_log{ 0 };

// ---------------------------------------------------------------------------
// SCRIPT_UPDATE hook (runs on the game's script thread right after update)
// ---------------------------------------------------------------------------
using ScriptUpdate_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                             uint64_t, uint64_t, uint64_t, uint64_t);
static ScriptUpdate_t g_orig_ScriptUpdate = nullptr;

static void ScriptTickInternal() {
    uint64_t base = g_title_base.load(std::memory_order_acquire);
    if (!base || !g_running.load(std::memory_order_acquire) || !g_wgi_driving.load(std::memory_order_acquire)) {
        g_engine.Reset();
        g_veh_lt.store(0.0f, std::memory_order_relaxed);
        g_veh_rt.store(0.0f, std::memory_order_relaxed);
        g_veh_bump.store(0.0f, std::memory_order_relaxed);
        return;
    }

    if (!InPlay(base)) {
        g_in_play.store(false, std::memory_order_relaxed);
        g_in_vehicle.store(false, std::memory_order_relaxed);
        g_weapon_hash.store(0, std::memory_order_relaxed);
        g_veh_lt.store(0.0f, std::memory_order_relaxed);
        g_veh_rt.store(0.0f, std::memory_order_relaxed);
        g_veh_bump.store(0.0f, std::memory_order_relaxed);
        g_engine.Reset();
        return;
    }
    g_in_play.store(true, std::memory_order_relaxed);

    VehicleSample sample{};
    NativeRet ped = CallNative(base, N_PLAYER_PED_ID.rva, nullptr, 0);
    if (ped.v[0] != 0 || ped.v[1] != 0) {
        uint64_t veh_args[3] = { ped.v[0], ped.v[1], 0 };
        NativeRet veh = CallNative(base, N_GET_VEHICLE_PED_IS_IN.rva, veh_args, 3);
        if (veh.v[0] != 0 || veh.v[1] != 0) {
            uint64_t v_args[2]  = { veh.v[0], veh.v[1] };
            uint64_t sv_args[3] = { veh.v[0], veh.v[1], 1 };

            float speed  = F32Low(CallNative(base, N_GET_ENTITY_SPEED.rva, v_args, 2).v[0]);
            bool  air    = (CallNative(base, N_IS_ENTITY_IN_AIR.rva, v_args, 2).v[0] & 0xffULL) != 0;
            float health = F32Low(CallNative(base, N_GET_VEHICLE_ENGINE_HEALTH.rva, v_args, 2).v[0]);
            NativeRet lv = CallNative(base, N_GET_ENTITY_SPEED_VECTOR.rva, sv_args, 3);

            float brake    = g_pad_lt.load(std::memory_order_relaxed);
            float throttle = g_pad_rt.load(std::memory_order_relaxed);
            uint64_t now   = now_ms();

            sample.valid         = true;
            sample.airborne      = air;
            sample.speed         = std::isfinite(speed) ? speed : 0.0f;
            sample.local[0]      = F32Low(lv.v[0]);
            sample.local[1]      = F32Low(lv.v[0] >> 32);
            sample.local[2]      = F32Low(lv.v[1]);
            sample.engine_health = (health > 1.0f) ? (health / 1000.0f) : health;
            sample.throttle      = throttle;
            sample.brake         = brake;
            sample.now           = now;
            sample.slip          = g_wheels.Read(base, throttle, brake, now);
        }
    }

    g_in_vehicle.store(sample.valid, std::memory_order_relaxed);
    g_airborne.store(sample.airborne, std::memory_order_relaxed);
    g_veh_speed.store(sample.speed, std::memory_order_relaxed);
    g_wheels_ok.store(sample.slip.valid, std::memory_order_relaxed);

    uint32_t whash = sample.valid ? 0U : EquippedWeaponHash(base);
    g_weapon_hash.store(whash, std::memory_order_relaxed);

    const Config& cfg = ActiveConfig();
    float lt = 0.0f, rt = 0.0f, bump = 0.0f;
    g_engine.Update(sample, cfg, lt, rt, bump);
    g_veh_lt.store(lt, std::memory_order_relaxed);
    g_veh_rt.store(rt, std::memory_order_relaxed);
    g_veh_bump.store(bump, std::memory_order_relaxed);

    if (cfg.log_telemetry) {
        uint64_t now = now_ms();
        uint64_t prev_log = g_last_telem_log.load(std::memory_order_relaxed);
        if (now >= prev_log + 1000 && g_last_telem_log.compare_exchange_weak(prev_log, now)) {
            WeaponClass wcls = ClassifyWeapon(whash);
            LogFmt("TELEM veh=%d air=%d spd=%.1f wheels=%d(d=%.2f b=%.2f s=%.2f) wep=0x%08X(%s) out=(%.2f,%.2f) bump=%.2f",
                sample.valid ? 1 : 0, sample.airborne ? 1 : 0, sample.speed,
                sample.slip.valid ? 1 : 0, sample.slip.drive, sample.slip.brake, sample.slip.side,
                whash, WeaponClassName(wcls), lt, rt, bump);
        }
    }
}

static void ScriptTickSEH() {
    __try {
        ScriptTickInternal();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_script_faulted.store(true, std::memory_order_release);
    }
}

static uint64_t __fastcall Hooked_ScriptUpdate(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                               uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8) {
    uint64_t ret = g_orig_ScriptUpdate(a1, a2, a3, a4, a5, a6, a7, a8);
    static thread_local bool in_tick = false;
    if (!in_tick && !g_script_faulted.load(std::memory_order_relaxed)) {
        in_tick = true;
        ScriptTickSEH();
        in_tick = false;
    }
    return ret;
}

static bool TryFindAndHookTitleImage() {
    if (g_script_hooked.load(std::memory_order_acquire)) return true;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return false;

    uint64_t found_base = 0;
    uint64_t found_size = 0;
    std::string found_name;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            if (me.modBaseSize < 0x05000000U) continue;
            uint64_t base = reinterpret_cast<uint64_t>(me.modBaseAddr);
            uint64_t size = static_cast<uint64_t>(me.modBaseSize);

            uint8_t pro[12]{};
            if (!ReadMem(base + RVA_SCRIPT_UPDATE, pro, sizeof(pro))) continue;
            if (memcmp(pro, UPDATE_ALL_PROLOGUE, sizeof(UPDATE_ALL_PROLOGUE)) != 0) continue;

            bool all_ok = true;
            for (const auto& n : ALL_NATIVES) {
                uint64_t h = 0;
                if (!StubHash(base, size, base + n.rva, h) || h != n.hash) {
                    all_ok = false;
                    break;
                }
            }
            if (all_ok) {
                found_base = base;
                found_size = size;
                for (const wchar_t* p = me.szModule; *p; ++p) {
                    found_name.push_back(*p < 128 ? static_cast<char>(*p) : '?');
                }
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);

    if (!found_base) return false;

    g_title_base.store(found_base, std::memory_order_release);
    void* target = reinterpret_cast<void*>(found_base + RVA_SCRIPT_UPDATE);
    MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(Hooked_ScriptUpdate),
                                 reinterpret_cast<void**>(&g_orig_ScriptUpdate));
    if (st != MH_OK) {
        LogFmt("SCRIPT_UPDATE MH_CreateHook failed: %d", static_cast<int>(st));
        return false;
    }
    st = MH_EnableHook(target);
    if (st != MH_OK) {
        LogFmt("SCRIPT_UPDATE MH_EnableHook failed: %d", static_cast<int>(st));
        return false;
    }

    g_script_hooked.store(true, std::memory_order_release);
    LogFmt("SUCCESS: Telemetry active on %s (base=0x%016llX, size=0x%llX, 6/6 natives verified)",
           found_name.c_str(), static_cast<unsigned long long>(found_base),
           static_cast<unsigned long long>(found_size));
    return true;
}

// ---------------------------------------------------------------------------
// MinHook trampolines for XInputSetState
// ---------------------------------------------------------------------------
using XInputSetState_t = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);

static constexpr int    MAX_HOOKS = 4;
static void*            g_hooked_targets[MAX_HOOKS]{};
static XInputSetState_t g_orig_funcs[MAX_HOOKS]{};
static int              g_hook_count = 0;

static DWORD HandleXInputSetState(int idx, DWORD dwUserIndex, XINPUT_VIBRATION* pVibration) {
    if (dwUserIndex == 0 && pVibration) {
        float low  = std::clamp(static_cast<float>(pVibration->wLeftMotorSpeed) / 65535.0f, 0.0f, 1.0f);
        float high = std::clamp(static_cast<float>(pVibration->wRightMotorSpeed) / 65535.0f, 0.0f, 1.0f);

        g_game_low.store(low, std::memory_order_relaxed);
        g_game_high.store(high, std::memory_order_relaxed);

        if (!g_xinput_fired.exchange(true, std::memory_order_acq_rel)) {
            LogFmt("SUCCESS: XInputSetState[%d] active", idx);
        }
        if (g_wgi_driving.load(std::memory_order_acquire)) {
            return ERROR_SUCCESS;
        }
    }
    auto orig = g_orig_funcs[idx];
    return orig ? orig(dwUserIndex, pVibration) : ERROR_DEVICE_NOT_CONNECTED;
}

static DWORD WINAPI Hooked_XInput_0(DWORD u, XINPUT_VIBRATION* v) { return HandleXInputSetState(0, u, v); }
static DWORD WINAPI Hooked_XInput_1(DWORD u, XINPUT_VIBRATION* v) { return HandleXInputSetState(1, u, v); }
static DWORD WINAPI Hooked_XInput_2(DWORD u, XINPUT_VIBRATION* v) { return HandleXInputSetState(2, u, v); }
static DWORD WINAPI Hooked_XInput_3(DWORD u, XINPUT_VIBRATION* v) { return HandleXInputSetState(3, u, v); }

static void* const g_detours[MAX_HOOKS] = {
    reinterpret_cast<void*>(Hooked_XInput_0),
    reinterpret_cast<void*>(Hooked_XInput_1),
    reinterpret_cast<void*>(Hooked_XInput_2),
    reinterpret_cast<void*>(Hooked_XInput_3),
};

static bool AlreadyHooked(void* fn) {
    for (int i = 0; i < g_hook_count; ++i) {
        if (g_hooked_targets[i] == fn) return true;
    }
    return false;
}

static void HookAllXInputDlls() {
    const char* dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "XInputUap.dll" };
    for (const char* name : dlls) {
        if (g_hook_count >= MAX_HOOKS) break;
        HMODULE mod = GetModuleHandleA(name);
        if (!mod) continue;

        void* fn = reinterpret_cast<void*>(GetProcAddress(mod, "XInputSetState"));
        if (!fn || AlreadyHooked(fn)) continue;

        int slot = g_hook_count;
        if (MH_CreateHook(fn, g_detours[slot], reinterpret_cast<void**>(&g_orig_funcs[slot])) == MH_OK &&
            MH_EnableHook(fn) == MH_OK) {
            g_hooked_targets[slot] = fn;
            g_hook_count++;
            LogFmt("Hooked XInputSetState in %s (slot %d)", name, slot);
        }
    }
}

// ---------------------------------------------------------------------------
// Main Windows.Gaming.Input output loop (~83 Hz, 12 ms period)
// ---------------------------------------------------------------------------
static void ImpulseLoop() {
    ResetLogFile();
    LoadIniIntoConfig(true);

    bool com_ok = false;
    try {
        init_apartment(apartment_type::multi_threaded);
        com_ok = true;
    } catch (...) {}

    MH_STATUS mh = MH_Initialize();
    LogFmt("MH_Initialize status=%d", static_cast<int>(mh));
    HookAllXInputDlls();

    Gamepad pad{ nullptr };

    float    prev_low        = 0.0f;
    float    prev_high       = 0.0f;

    float    shot_phase      = 0.0f; // [0..1) sawtooth kick cycle for auto-fire on RT
    float    grain_phase     = 0.0f;
    float    lt_tex_phase    = 0.0f;
    float    rt_tex_phase    = 0.0f;
    float    surface_smooth  = 0.0f;
    float    lt_pull_smooth  = 0.0f;
    float    rt_pull_smooth  = 0.0f;

    // Monotonic trigger peaks (catch slow pulls while ignoring sensor jitter)
    float    lt_peak         = 0.0f;
    float    rt_peak         = 0.0f;
    bool     aim_locked      = false;
    bool     rt_wall_passed  = false;
    bool     rt_fired        = false;
    uint32_t last_wep_hash   = 0xFFFFFFFFU;
    int      wep_log_count   = 0;
    uint64_t high_hold_ms    = 0;
    uint64_t lt_moving_until = 0;
    uint64_t rt_moving_until = 0;

    Pulse aim_lock_pulse{};
    Pulse lt_recoil_pulse{};
    Pulse rt_wall_pulse{};
    Pulse shot_pulse{};
    Pulse foot_impact_pulse{};

    uint64_t prev_ms        = now_ms();
    uint64_t last_pad_check = 0;
    uint64_t last_scan      = 0;
    uint64_t last_ini_check = 0;
    bool     logged_pad     = false;
    bool     logged_fault   = false;
    bool     logged_wheels  = false;

    auto ResetWeaponState = [&]() {
        lt_peak         = 0.0f;
        rt_peak         = 0.0f;
        aim_locked      = false;
        rt_wall_passed  = false;
        rt_fired        = false;
        shot_phase      = 0.0f;
        lt_moving_until = 0;
        rt_moving_until = 0;
        lt_pull_smooth  = 0.0f;
        rt_pull_smooth  = 0.0f;
        aim_lock_pulse  = {};
        lt_recoil_pulse = {};
        rt_wall_pulse   = {};
    };

    while (g_running.load(std::memory_order_acquire)) {
        uint64_t now = now_ms();
        float dt = (now > prev_ms) ? (static_cast<float>(now - prev_ms) / 1000.0f) : 0.012f;
        if (dt <= 0.0001f || dt > 0.15f) dt = 0.012f;
        prev_ms = now;

        if (g_script_faulted.load(std::memory_order_relaxed) && !logged_fault) {
            logged_fault = true;
            LogFmt("WARNING: Exception caught in script tick; disabled script telemetry for safety.");
        }
        if (g_wheels_ok.load(std::memory_order_relaxed) && !logged_wheels) {
            logged_wheels = true;
            LogFmt("SUCCESS: Live wheel slip telemetry active (wheels.rs)");
        }

        if (now - last_scan >= 1000) {
            last_scan = now;
            if (!g_xinput_fired.load(std::memory_order_relaxed)) {
                HookAllXInputDlls();
            }
            if (!g_script_hooked.load(std::memory_order_relaxed)) {
                TryFindAndHookTitleImage();
            }
        }

        if (now - last_ini_check >= 1500) {
            last_ini_check = now;
            CheckHotReloadIni();
        }

        if (now - last_pad_check >= 2000 || !logged_pad) {
            last_pad_check = now;
            try {
                auto pads = Gamepad::Gamepads();
                uint32_t count = pads.Size();
                if (count == 1) {
                    pad = pads.GetAt(0);
                    if (!g_wgi_driving.exchange(true, std::memory_order_acq_rel) || !logged_pad) {
                        LogFmt("WGI gamepad active (count=1)");
                    }
                } else {
                    pad = nullptr;
                    if (g_wgi_driving.exchange(false, std::memory_order_acq_rel) || !logged_pad) {
                        LogFmt("WGI waiting for 1 gamepad (current count=%u)", count);
                    }
                }
                logged_pad = true;
            } catch (...) {
                pad = nullptr;
                g_wgi_driving.store(false, std::memory_order_release);
            }
        }

        if (pad && g_xinput_fired.load(std::memory_order_acquire)) {
            try {
                const Config& cfg = ActiveConfig();
                auto reading = pad.GetCurrentReading();

                float lt_in = static_cast<float>(reading.LeftTrigger);
                float rt_in = static_cast<float>(reading.RightTrigger);
                g_pad_lt.store(lt_in, std::memory_order_relaxed);
                g_pad_rt.store(rt_in, std::memory_order_relaxed);

                float game_low     = g_game_low.load(std::memory_order_relaxed);
                float game_high    = g_game_high.load(std::memory_order_relaxed);
                float total_rumble = std::max(game_low, game_high);
                float delta_low    = std::max(0.0f, game_low - prev_low);
                float delta_high   = std::max(0.0f, game_high - prev_high);

                float out_lt = 0.0f;
                float out_rt = 0.0f;

                bool script_ok = g_script_hooked.load(std::memory_order_acquire) &&
                                 !g_script_faulted.load(std::memory_order_relaxed);

                if (script_ok) {
                    bool in_play = g_in_play.load(std::memory_order_relaxed);
                    bool in_veh  = g_in_vehicle.load(std::memory_order_relaxed);

                    if (!in_play) {
                        ResetWeaponState();
                        high_hold_ms = 0;
                        surface_smooth = 0.0f;
                    } else if (in_veh) {
                        // ---------------------------------------------------
                        // IN VEHICLE: live wheel physics + Forza surface layer
                        // ---------------------------------------------------
                        ResetWeaponState();
                        out_lt = g_veh_lt.load(std::memory_order_relaxed);
                        out_rt = g_veh_rt.load(std::memory_order_relaxed);

                        bool  air   = g_airborne.load(std::memory_order_relaxed);
                        float speed = g_veh_speed.load(std::memory_order_relaxed);
                        float bump  = g_veh_bump.load(std::memory_order_relaxed);

                        float surface_lvl = 0.0f;
                        if (!air && speed > 1.5f) {
                            float spd_k = eased(speed, 1.5f, 12.0f);

                            float low_bump = 0.0f;
                            if (game_low > 0.035f && cfg.surface_bump_gain > 0.0f) {
                                low_bump = cfg.surface_bump_gain * std::clamp(game_low * 1.15f, 0.0f, 1.0f) * spd_k;
                            }
                            surface_lvl = std::max(low_bump, bump);

                            if (game_high > 0.04f) {
                                high_hold_ms += static_cast<uint64_t>(dt * 1000.0f);
                            } else {
                                high_hold_ms = 0;
                            }

                            bool is_surface_grain = (high_hold_ms >= 150) || (game_high > 0.04f && game_low > 0.035f);
                            float grain_target = 0.0f;
                            if (is_surface_grain && cfg.surface_grain_gain > 0.0f) {
                                float freq = std::clamp(12.0f + speed * 0.45f, 12.0f, 26.0f);
                                grain_phase += TAU * freq * dt;
                                if (grain_phase > TAU) grain_phase -= TAU;
                                float texture_mod = 0.72f + 0.28f * std::sin(grain_phase);
                                grain_target = cfg.surface_grain_gain * std::clamp(game_high * 1.25f, 0.0f, 1.0f) * spd_k * texture_mod;
                            }
                            surface_smooth = follow(surface_smooth, grain_target, dt, 0.05f, 0.14f);
                            surface_lvl = std::max(surface_lvl, surface_smooth);
                        } else {
                            high_hold_ms = 0;
                            surface_smooth = follow(surface_smooth, 0.0f, dt, 0.05f, 0.08f);
                        }

                        out_lt = std::max(out_lt, surface_lvl);
                        out_rt = std::max(out_rt, surface_lvl);
                    } else {
                        // ---------------------------------------------------
                        // ON FOOT: RT-focused gunfire + LT aiming w/ minimal recoil echo
                        // ---------------------------------------------------
                        high_hold_ms = 0;
                        surface_smooth = 0.0f;

                        uint32_t whash = g_weapon_hash.load(std::memory_order_relaxed);
                        WeaponClass wcls = ClassifyWeapon(whash);

                        if (whash != last_wep_hash) {
                            last_wep_hash = whash;
                            ResetWeaponState();
                            if (wep_log_count < 64 || cfg.log_telemetry) {
                                wep_log_count++;
                                LogFmt("Weapon switched: 0x%08X -> %s", whash, WeaponClassName(wcls));
                            }
                        }

                        bool is_firearm = (wcls != WeaponClass::Unarmed && wcls != WeaponClass::MeleeOrTool);
                        bool lt_held    = lt_in > 0.20f;
                        bool rt_held    = rt_in > 0.20f;

                        if (is_firearm) {
                            const WeaponProfile& prof = cfg.ProfileFor(wcls);

                            // Left trigger (LT): aiming resistance + lock-in click only (silent when held still)
                            if (lt_in < 0.04f) {
                                lt_peak = 0.0f;
                                lt_moving_until = 0;
                                aim_locked = false;
                            } else if (lt_in < lt_peak - 0.04f) {
                                lt_peak = lt_in;
                                lt_moving_until = 0;
                                if (lt_in < prof.lock_at * 0.55f) aim_locked = false;
                            } else if (lt_in > lt_peak + 0.007f) {
                                lt_peak = lt_in;
                                if (lt_in < 0.92f) {
                                    lt_moving_until = now + 260;
                                }
                            }

                            if (lt_in >= prof.lock_at && !aim_locked) {
                                aim_locked = true;
                                if (prof.aim_lock > 0.0f) {
                                    aim_lock_pulse = Pulse::start_pulse(now, prof.lock_ms, prof.aim_lock);
                                }
                            }

                            float lt_target = 0.0f;
                            if (lt_in > 0.04f && now < lt_moving_until && prof.aim_pull > 0.0f) {
                                float travel = eased(lt_in, 0.04f, 0.88f);
                                float freq = 18.0f + 16.0f * travel;
                                lt_tex_phase += TAU * freq * dt;
                                if (lt_tex_phase > TAU) lt_tex_phase -= TAU;
                                float tex = 0.88f + 0.12f * std::sin(lt_tex_phase);
                                lt_target = prof.aim_pull * (0.58f + 0.42f * travel) * tex;
                            }
                            if (aim_locked && cfg.aim_hold_gain > 0.0f) {
                                lt_target = std::max(lt_target, cfg.aim_hold_gain);
                            }

                            float lt_down_tc = (lt_in <= 0.04f) ? 0.03f : 0.06f;
                            lt_pull_smooth = follow(lt_pull_smooth, lt_target, dt, 0.02f, lt_down_tc);
                            out_lt = std::max(out_lt, lt_pull_smooth);

                            // Right trigger (RT): pre-travel pull to wall click, silent until shot
                            if (rt_in < 0.04f) {
                                rt_peak = 0.0f;
                                rt_moving_until = 0;
                                rt_wall_passed = false;
                                rt_fired = false;
                            } else if (rt_in < rt_peak - 0.04f) {
                                rt_peak = rt_in;
                                rt_moving_until = 0;
                                if (rt_in < 0.15f) {
                                    rt_wall_passed = false;
                                    rt_fired = false;
                                }
                            } else if (rt_in > rt_peak + 0.007f) {
                                rt_peak = rt_in;
                                if (!rt_wall_passed && !rt_fired && rt_in < prof.wall_at + 0.08f) {
                                    rt_moving_until = now + 220;
                                }
                            }

                            if (rt_in >= prof.wall_at && !rt_wall_passed) {
                                rt_wall_passed = true;
                                rt_moving_until = 0;
                                if (!rt_fired && total_rumble < 0.08f && prof.trigger_wall > 0.0f) {
                                    rt_wall_pulse = Pulse::start_pulse(now, prof.wall_ms, prof.trigger_wall);
                                }
                            }

                            float rt_target = 0.0f;
                            if (!rt_wall_passed && !rt_fired && total_rumble < 0.08f &&
                                rt_in > 0.04f && now < rt_moving_until && prof.trigger_pull > 0.0f) {
                                float pull = eased(rt_in, 0.04f, prof.wall_at);
                                float freq = 22.0f + 12.0f * pull;
                                rt_tex_phase += TAU * freq * dt;
                                if (rt_tex_phase > TAU) rt_tex_phase -= TAU;
                                float tex = 0.88f + 0.12f * std::sin(rt_tex_phase);
                                rt_target = prof.trigger_pull * (0.60f + 0.40f * pull) * tex;
                            }

                            if (rt_wall_passed || rt_fired || total_rumble >= 0.08f) {
                                rt_pull_smooth = follow(rt_pull_smooth, 0.0f, dt, 0.02f, 0.025f);
                            } else {
                                rt_pull_smooth = follow(rt_pull_smooth, rt_target, dt, 0.02f, 0.05f);
                            }
                            out_rt = std::max(out_rt, rt_pull_smooth);

                            // Gunfire: primary punchy kick on RT, minimal recoil echo on LT
                            if (rt_held && total_rumble > 0.08f && prof.shot_gain > 0.0f) {
                                rt_fired = true;
                                bool shot_spike = (delta_high > 0.04f || delta_low > 0.06f);
                                if (shot_spike) {
                                    float rumble_boost = std::pow(std::clamp(total_rumble, 0.0f, 1.0f), 0.72f);
                                    float power = std::clamp(rumble_boost * prof.shot_gain, 0.40f, 1.0f);
                                    shot_pulse = Pulse::start_pulse(now, prof.shot_ms, power);
                                }

                                // Sharp decaying sawtooth kick cycle so bursts feel like distinct shots
                                shot_phase += prof.shot_freq_hz * dt;
                                if (shot_phase >= 1.0f) shot_phase -= std::floor(shot_phase);
                                float kick = 0.38f + 0.62f * std::pow(std::clamp(1.0f - shot_phase, 0.0f, 1.0f), 1.8f);
                                float base_rumble = std::max(game_high * 0.75f + game_low * 0.35f, total_rumble * 0.80f);
                                float boosted = std::pow(std::clamp(base_rumble, 0.0f, 1.0f), 0.75f);
                                float sustained = std::clamp(boosted * prof.shot_gain * kick, 0.0f, 1.0f);
                                out_rt = std::max(out_rt, sustained);

                                // Minimal recoil echo on LT while aiming & firing (never overpowers RT)
                                if (lt_held && prof.lt_bleed > 0.0f) {
                                    if (shot_spike) {
                                        uint64_t lt_ms = std::min<uint64_t>(prof.shot_ms / 2 + 12, 65);
                                        float lt_pow = std::clamp(total_rumble * prof.lt_bleed, 0.0f, prof.lt_bleed);
                                        if (lt_pow >= 0.04f) {
                                            lt_recoil_pulse = Pulse::start_pulse(now, lt_ms, lt_pow);
                                        }
                                    }
                                    float lt_cont = std::clamp(total_rumble * prof.lt_bleed * 0.65f, 0.0f, prof.lt_bleed);
                                    out_lt = std::max(out_lt, lt_cont);
                                }
                            } else {
                                // Reset phase so the next burst or tap starts right on the peak kick
                                shot_phase = 0.0f;
                            }
                        } else {
                            // Unarmed, melee, throwables, and tools: no fake firearm trigger feel
                            ResetWeaponState();
                        }

                        // Explosions / heavy impacts near the player (also works for melee/throwables)
                        bool allow_impact = !is_firearm || !rt_held;
                        if (allow_impact && (delta_low > 0.30f || delta_high > 0.36f)) {
                            float power = std::clamp(total_rumble * cfg.impact_gain, 0.25f, 0.85f);
                            foot_impact_pulse = Pulse::start_pulse(now, 160, power);
                        }

                        out_lt = std::max({ out_lt, aim_lock_pulse.at(now), lt_recoil_pulse.at(now), foot_impact_pulse.at(now) });
                        out_rt = std::max({ out_rt, rt_wall_pulse.at(now), shot_pulse.at(now), foot_impact_pulse.at(now) });
                    }
                } else {
                    if (rt_in > 0.20f && total_rumble > 0.08f && (delta_high > 0.04f || delta_low > 0.06f)) {
                        float rumble_boost = std::pow(std::clamp(total_rumble, 0.0f, 1.0f), 0.72f);
                        shot_pulse = Pulse::start_pulse(now, 90, std::clamp(rumble_boost * cfg.flat_weapon.shot_gain, 0.40f, 1.0f));
                    }
                    out_rt = shot_pulse.at(now);
                }

                GamepadVibration vib{};
                vib.LeftMotor    = game_low;
                vib.RightMotor   = game_high;
                vib.LeftTrigger  = shape(out_lt, cfg);
                vib.RightTrigger = shape(out_rt, cfg);
                pad.Vibration(vib);

                prev_low  = game_low;
                prev_high = game_high;
            } catch (...) {
                pad = nullptr;
                g_wgi_driving.store(false, std::memory_order_release);
            }
        }

        Sleep(12);
    }

    if (pad && g_xinput_fired.load(std::memory_order_relaxed)) {
        try {
            GamepadVibration zero{};
            pad.Vibration(zero);
        } catch (...) {}
    }

    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    if (com_ok) {
        uninit_apartment();
    }
}

static DWORD WINAPI WorkerThread(LPVOID) {
    ImpulseLoop();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
        InitializeCriticalSection(&g_log_cs);
        g_log_cs_init = true;
        InitPaths(hModule);
        g_running.store(true, std::memory_order_release);
        g_thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
        break;
    case DLL_PROCESS_DETACH:
        g_running.store(false, std::memory_order_release);
        if (lpReserved == nullptr) {
            if (g_thread) {
                WaitForSingleObject(g_thread, 500);
                CloseHandle(g_thread);
                g_thread = nullptr;
            }
            if (g_log_cs_init) {
                DeleteCriticalSection(&g_log_cs);
                g_log_cs_init = false;
            }
        }
        break;
    }
    return TRUE;
}
