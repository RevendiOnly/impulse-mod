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
// Конфигурация (автоматически читается/обновляется в impulse.ini рядом с модом)
// ---------------------------------------------------------------------------
struct Config {
    float gain                = 1.00f;
    float motor_floor         = 0.08f;
    float max_trigger         = 1.00f;

    // Торможение / ABS (LT)
    float brake_gain          = 0.14f;
    float abs_freq_hz         = 15.0f;
    float abs_min_brake       = 0.55f;
    float abs_gain            = 0.25f;
    float abs_min_decel       = 3.0f;
    float abs_min_slip_deg    = 6.0f;
    float wheel_abs_gain      = 0.36f;

    // Разгон / пробуксовка / занос (RT)
    float launch_min_throttle = 0.75f;
    float launch_gain         = 0.45f;
    float launch_min_speed    = 1.0f;
    float launch_max_speed    = 22.0f;
    float drift_min_angle     = 8.0f;
    float drift_gain          = 0.55f;
    float drift_min_speed     = 8.0f;
    float wheel_drive_gain    = 0.55f;
    float wheel_side_gain     = 0.35f;

    // Переключения, повреждения, удары, приземления
    float shift_gain          = 0.00f;
    float damage_gain         = 0.22f;
    float impact_gain         = 0.60f;
    float landing_gain        = 0.55f;

    // Отклик поверхности дороги в стиле Forza
    float surface_bump_gain   = 0.28f;
    float surface_grain_gain  = 0.22f;

    // Пешком: упругое прицеливание и стрельба (без залипания при удержании)
    float aim_pull_gain       = 0.28f; // Нарастающее сопротивление хода при вскидывании (LT)
    float aim_lock_gain       = 0.30f; // Щелчок фиксации прицела на 62% хода (LT)
    float aim_hold_gain       = 0.00f; // Остаточный вес при статичном удержании (LT, 0 = тишина)
    float trigger_pull_gain   = 0.20f; // Натяжение свободного хода спуска (RT)
    float trigger_wall_gain   = 0.26f; // Щелчок ступеньки до выстрела (RT)
    float shot_gain           = 0.90f; // Отдача выстрела (RT)
    float shot_freq_hz        = 18.0f;

    bool  log_telemetry       = false;
};

static Config g_cfg{};

// ---------------------------------------------------------------------------
// Утилиты времени и математики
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
// Лог и impulse.ini рядом с модом
// ---------------------------------------------------------------------------
static std::string      g_dir_path;
static std::string      g_log_path = "impulse_log.txt";
static std::string      g_ini_path = "impulse.ini";
static CRITICAL_SECTION g_log_cs;
static bool             g_log_cs_init = false;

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
        fprintf(f, "--- ImpulseTriggersMod (Telemetry + Forza Surface + Weapons v3) ---\n");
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

static void WriteIniFloat(const char* section, const char* key, float val) {
    char buf[32]{};
    sprintf_s(buf, "%.2f", val);
    WritePrivateProfileStringA(section, key, buf, g_ini_path.c_str());
}

static float ReadOrAddIniFloat(const char* section, const char* key, float def) {
    char buf[64]{};
    DWORD n = GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), g_ini_path.c_str());
    if (n == 0) {
        WriteIniFloat(section, key, def);
        return def;
    }
    char* end = nullptr;
    float v = std::strtof(buf, &end);
    return (end != buf && std::isfinite(v)) ? v : def;
}

static void LoadOrCreateIni() {
    DWORD attr = GetFileAttributesA(g_ini_path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        FILE* f = nullptr;
        if (fopen_s(&f, g_ini_path.c_str(), "w") == 0 && f) {
            fprintf(f,
                "; Настройки вибро-курков Xbox (значения применяются при запуске игры)\n"
                "[General]\n"
                "gain=1.00\n"
                "log_telemetry=0\n"
                "weapons_preset_ver=3\n\n"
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
                "; Отклик на поверхность (кочки/поребрики и гравий/грунт)\n"
                "surface_bump_gain=0.28\n"
                "surface_grain_gain=0.22\n\n"
                "[Weapons]\n"
                "; Прицеливание (LT): сопротивление хода, щелчок фиксации, удержание (0 = тишина)\n"
                "aim_pull_gain=0.28\n"
                "aim_lock_gain=0.30\n"
                "aim_hold_gain=0.00\n"
                "; Стрельба (RT): ход спуска, ступенька до выстрела, отдача\n"
                "trigger_pull_gain=0.20\n"
                "trigger_wall_gain=0.26\n"
                "shot_gain=0.90\n"
            );
            fclose(f);
            LogFmt("Created default config: %s", g_ini_path.c_str());
        }
    } else {
        UINT ver = GetPrivateProfileIntA("General", "weapons_preset_ver", 1, g_ini_path.c_str());
        if (ver < 3) {
            WriteIniFloat("Weapons", "aim_pull_gain",     g_cfg.aim_pull_gain);
            WriteIniFloat("Weapons", "aim_lock_gain",     g_cfg.aim_lock_gain);
            WriteIniFloat("Weapons", "aim_hold_gain",     g_cfg.aim_hold_gain);
            WriteIniFloat("Weapons", "trigger_pull_gain", g_cfg.trigger_pull_gain);
            WriteIniFloat("Weapons", "trigger_wall_gain", g_cfg.trigger_wall_gain);
            WriteIniFloat("Weapons", "shot_gain",         g_cfg.shot_gain);
            WritePrivateProfileStringA("General", "weapons_preset_ver", "3", g_ini_path.c_str());
            LogFmt("Upgraded [Weapons] defaults in impulse.ini to preset v3");
        }
    }

    g_cfg.gain               = std::clamp(ReadOrAddIniFloat("General", "gain", g_cfg.gain), 0.0f, 2.0f);
    g_cfg.log_telemetry      = ReadOrAddIniFloat("General", "log_telemetry", 0.0f) >= 0.5f;

    g_cfg.brake_gain         = std::clamp(ReadOrAddIniFloat("Vehicle", "brake_gain", g_cfg.brake_gain), 0.0f, 1.0f);
    g_cfg.wheel_abs_gain     = std::clamp(ReadOrAddIniFloat("Vehicle", "wheel_abs_gain", g_cfg.wheel_abs_gain), 0.0f, 1.0f);
    g_cfg.wheel_drive_gain   = std::clamp(ReadOrAddIniFloat("Vehicle", "wheel_drive_gain", g_cfg.wheel_drive_gain), 0.0f, 1.0f);
    g_cfg.wheel_side_gain    = std::clamp(ReadOrAddIniFloat("Vehicle", "wheel_side_gain", g_cfg.wheel_side_gain), 0.0f, 1.0f);
    g_cfg.shift_gain         = std::clamp(ReadOrAddIniFloat("Vehicle", "shift_gain", g_cfg.shift_gain), 0.0f, 1.0f);
    g_cfg.damage_gain        = std::clamp(ReadOrAddIniFloat("Vehicle", "damage_gain", g_cfg.damage_gain), 0.0f, 1.0f);
    g_cfg.impact_gain        = std::clamp(ReadOrAddIniFloat("Vehicle", "impact_gain", g_cfg.impact_gain), 0.0f, 1.0f);
    g_cfg.landing_gain       = std::clamp(ReadOrAddIniFloat("Vehicle", "landing_gain", g_cfg.landing_gain), 0.0f, 1.0f);

    g_cfg.surface_bump_gain  = std::clamp(ReadOrAddIniFloat("Surface", "surface_bump_gain", g_cfg.surface_bump_gain), 0.0f, 1.0f);
    g_cfg.surface_grain_gain = std::clamp(ReadOrAddIniFloat("Surface", "surface_grain_gain", g_cfg.surface_grain_gain), 0.0f, 1.0f);

    g_cfg.aim_pull_gain      = std::clamp(ReadOrAddIniFloat("Weapons", "aim_pull_gain", g_cfg.aim_pull_gain), 0.0f, 1.0f);
    g_cfg.aim_lock_gain      = std::clamp(ReadOrAddIniFloat("Weapons", "aim_lock_gain", g_cfg.aim_lock_gain), 0.0f, 1.0f);
    g_cfg.aim_hold_gain      = std::clamp(ReadOrAddIniFloat("Weapons", "aim_hold_gain", g_cfg.aim_hold_gain), 0.0f, 1.0f);
    g_cfg.trigger_pull_gain  = std::clamp(ReadOrAddIniFloat("Weapons", "trigger_pull_gain", g_cfg.trigger_pull_gain), 0.0f, 1.0f);
    g_cfg.trigger_wall_gain  = std::clamp(ReadOrAddIniFloat("Weapons", "trigger_wall_gain", g_cfg.trigger_wall_gain), 0.0f, 1.0f);
    g_cfg.shot_gain          = std::clamp(ReadOrAddIniFloat("Weapons", "shot_gain", g_cfg.shot_gain), 0.0f, 1.5f);
}

// ---------------------------------------------------------------------------
// Адреса билда 1.0.2.1 (из scripthook.rs, impulse.rs, wheels.rs, vehicle.rs)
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

// vehicle.rs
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
static constexpr uint32_t WEAPON_UNARMED_HASH    = 0xa2719263U;
static constexpr uint32_t PED_IN_VEHICLE_BIT     = 0x20U;
static constexpr uint8_t  ENTITY_TYPE_VEHICLE    = 2;
static constexpr uint8_t  ENTITY_TYPE_PED        = 3;
static constexpr uint32_t INVALID_HANDLE_IDX     = 0x0001ffffU;

// wheels.rs
static constexpr uint64_t RVA_COMP_WIDTH         = 0x0abbdfe4ULL;
static constexpr uint64_t RVA_COMP_MAP           = 0x0abbdff0ULL;
static constexpr uint64_t RVA_COMP_POOLS         = 0x0abbe000ULL;
static constexpr uint32_t COMP_WHEELS            = 50;
static constexpr uint64_t WHEELS_SIZE            = 0x400ULL;
static constexpr uint64_t RVA_WHEELS_VTABLE      = 0x6545ed0ULL;
static constexpr size_t   MOST_WHEELS            = 16;

// ---------------------------------------------------------------------------
// Безопасное чтение памяти (ReadProcessMemory)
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
// Проверка нативов по stub_hash (из scripthook.rs)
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
// Вызов игровых нативов (из scripthook.rs)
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
// Чтение состояния игрока, оружия и колёс (из vehicle.rs + wheels.rs)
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

static bool IsPlayerArmed(uint64_t base) {
    uint64_t player = 0;
    if (!ReadVal(base + RVA_LOCAL_PLAYER, player) || !PtrOk(player)) return false;
    uint8_t etype = 0;
    if (!ReadVal(player + 0x30ULL, etype) || etype != ENTITY_TYPE_PED) return false;
    uint32_t ped_handle = 0;
    if (!ReadVal(player + 0x9cULL, ped_handle)) return false;

    uint64_t comp = 0, elem_size = 0;
    if (!PedCompWithSize(base, ped_handle, PED_COMP_WEAPON, comp, elem_size)) return false;
    if (elem_size < PED_WEAPON_HASH_OFF + 4) return false;

    uint32_t weapon_hash = WEAPON_UNARMED_HASH;
    if (!ReadVal(comp + PED_WEAPON_HASH_OFF, weapon_hash)) return false;
    return weapon_hash != 0 && weapon_hash != WEAPON_UNARMED_HASH;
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
// Физика колёс (точный порт wheels.rs)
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
    uint64_t   last
