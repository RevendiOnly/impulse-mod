#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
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
// Конфигурация (автоматически читается/создаётся в impulse.ini рядом с модом)
// ---------------------------------------------------------------------------
struct Config {
    float gain               = 1.00f;
    float motor_floor        = 0.08f;
    float max_trigger        = 1.00f;

    // Торможение / ABS (LT)
    float brake_gain         = 0.14f;
    float abs_freq_hz        = 15.0f;
    float abs_min_brake      = 0.55f;
    float abs_gain           = 0.25f;
    float abs_min_decel      = 3.0f;
    float abs_min_slip_deg   = 6.0f;
    float wheel_abs_gain     = 0.36f;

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
    float shift_gain          = 0.00f; // По умолчанию выключено
    float damage_gain         = 0.22f;
    float impact_gain         = 0.60f;
    float landing_gain        = 0.55f;

    // Отклик поверхности дороги в стиле Forza (кочки/поребрики + гравий/грунт)
    float surface_bump_gain   = 0.28f;
    float surface_grain_gain  = 0.22f;

    // Пешком: прицеливание и стрельба
    float aim_click_gain      = 0.15f;
    float shot_gain           = 0.95f;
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
        fprintf(f, "--- ImpulseTriggersMod (Telemetry + Forza Surface + Weapons) ---\n");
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

static float ReadIniFloat(const char* section, const char* key, float def) {
    char buf[64]{};
    DWORD n = GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), g_ini_path.c_str());
    if (n == 0) return def;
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
                "log_telemetry=0\n\n"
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
                "; Прицеливание (короткий щелчок на LT, 0 = выкл) и отдача стрельбы (RT)\n"
                "aim_click_gain=0.15\n"
                "shot_gain=0.95\n"
            );
            fclose(f);
            LogFmt("Created default config: %s", g_ini_path.c_str());
        }
    }

    g_cfg.gain               = std::clamp(ReadIniFloat("General", "gain", g_cfg.gain), 0.0f, 2.0f);
    g_cfg.log_telemetry      = ReadIniFloat("General", "log_telemetry", 0.0f) >= 0.5f;

    g_cfg.brake_gain         = std::clamp(ReadIniFloat("Vehicle", "brake_gain", g_cfg.brake_gain), 0.0f, 1.0f);
    g_cfg.wheel_abs_gain     = std::clamp(ReadIniFloat("Vehicle", "wheel_abs_gain", g_cfg.wheel_abs_gain), 0.0f, 1.0f);
    g_cfg.wheel_drive_gain   = std::clamp(ReadIniFloat("Vehicle", "wheel_drive_gain", g_cfg.wheel_drive_gain), 0.0f, 1.0f);
    g_cfg.wheel_side_gain    = std::clamp(ReadIniFloat("Vehicle", "wheel_side_gain", g_cfg.wheel_side_gain), 0.0f, 1.0f);
    g_cfg.shift_gain         = std::clamp(ReadIniFloat("Vehicle", "shift_gain", g_cfg.shift_gain), 0.0f, 1.0f);
    g_cfg.damage_gain        = std::clamp(ReadIniFloat("Vehicle", "damage_gain", g_cfg.damage_gain), 0.0f, 1.0f);
    g_cfg.impact_gain        = std::clamp(ReadIniFloat("Vehicle", "impact_gain", g_cfg.impact_gain), 0.0f, 1.0f);
    g_cfg.landing_gain       = std::clamp(ReadIniFloat("Vehicle", "landing_gain", g_cfg.landing_gain), 0.0f, 1.0f);

    g_cfg.surface_bump_gain  = std::clamp(ReadIniFloat("Surface", "surface_bump_gain", g_cfg.surface_bump_gain), 0.0f, 1.0f);
    g_cfg.surface_grain_gain = std::clamp(ReadIniFloat("Surface", "surface_grain_gain", g_cfg.surface_grain_gain), 0.0f, 1.0f);

    g_cfg.aim_click_gain     = std::clamp(ReadIniFloat("Weapons", "aim_click_gain", g_cfg.aim_click_gain), 0.0f, 1.0f);
    g_cfg.shot_gain          = std::clamp(ReadIniFloat("Weapons", "shot_gain", g_cfg.shot_gain), 0.0f, 1.5f);
}

// ---------------------------------------------------------------------------
// Адреса билда 1.0.2.1 (из scripthook.rs, impulse.rs, wheels.rs, vehicle.rs)
// ---------------------------------------------------------------------------
static constexpr uint64_t RVA_SCRIPT_UPDATE      = 0x4f677a0ULL;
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
// Модель отдачи транспорта (точный порт impulse.rs + вертикальные кочки)
// ---------------------------------------------------------------------------
struct VehicleSample {
    bool      valid = false;
    bool      airborne = false;
    float     speed = 0.0f;
    float     local[3]{}; // [lateral, forward, vertical]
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

        // Мелкие кочки и поребрики по скачку вертикальной скорости подвески (когда на земле)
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

        // Левый курок: лёгкое сопротивление педали + 15 Гц ABS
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

        // Правый курок: пробуксовка ведущих колёс, боковой снос, переключения, повреждение двигателя
        float rt = 0.0f;
        if (s.slip.valid) {
            float to = 0.0f;
            if (!s.airborne && throttle > 0.1f && s.slip.drive > 0.0f) {
                float even = std::clamp((s.slip.drive - 0.10f) / 0.75f, 0.0f, 1.0f);
                float fast = 1.0f - 0.5f * eased(speed, 5.0f, 25.0f);
                to
