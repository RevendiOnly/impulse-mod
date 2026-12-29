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
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace winrt;
using namespace Windows::Gaming::Input;

// ---------------------------------------------------------------------------
// Конфигурация (база из impulse.rs + стрельба + фильтр передач)
// ---------------------------------------------------------------------------
struct Config {
    float gain                   = 1.0f;
    float abs_freq_hz            = 15.0f;
    float shot_freq_hz           = 18.0f;
    float abs_min_brake          = 0.55f;
    float abs_gain               = 0.34f;
    float brake_gain             = 0.14f;
    float shot_gain              = 0.95f;
    float impact_gain            = 0.70f;
    float motor_floor            = 0.08f;
    float max_trigger            = 1.0f;

    float shift_filter_threshold = 0.32f;
    uint64_t shift_filter_ms     = 200;
};

static constexpr float TAU = 6.28318530717958647692f;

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

static float shape(float v, const Config& c) {
    if (std::isnan(v) || v <= 0.0f || c.gain <= 0.0f) return 0.0f;
    v *= c.gain;
    if (v < 0.02f) return 0.0f;
    return std::clamp(std::max(v, c.motor_floor), 0.0f, c.max_trigger);
}

static uint64_t now_ms() {
    static auto start = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    ).count();
}

// ---------------------------------------------------------------------------
// Потокобезопасный лог рядом с самой DLL/ASI
// ---------------------------------------------------------------------------
static std::string      g_log_path = "impulse_log.txt";
static CRITICAL_SECTION g_log_cs;
static bool             g_log_cs_init = false;

static void InitLogPath(HMODULE hMod) {
    char path[MAX_PATH]{};
    if (GetModuleFileNameA(hMod, path, MAX_PATH) > 0) {
        std::string s(path);
        size_t pos = s.find_last_of("\\/");
        if (pos != std::string::npos) {
            g_log_path = s.substr(0, pos + 1) + "impulse_log.txt";
        }
    }
}

static void ResetLogFile() {
    if (!g_log_cs_init) return;
    EnterCriticalSection(&g_log_cs);
    FILE* f = nullptr;
    if (fopen_s(&f, g_log_path.c_str(), "w") == 0 && f) {
        fprintf(f, "--- ImpulseTriggersMod log (with memory diagnostics) ---\n");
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

// ---------------------------------------------------------------------------
// Глобальное состояние
// ---------------------------------------------------------------------------
static HMODULE               g_hModule = nullptr;
static HANDLE                g_thread  = nullptr;
static std::atomic<bool>     g_running{ false };
static std::atomic<bool>     g_wgi_driving{ false };
static std::atomic<bool>     g_hook_fired{ false };
static std::atomic<bool>     g_nonzero_logged{ false };
static std::atomic<uint64_t> g_first_nonzero_ms{ 0 };
static std::atomic<float>    g_game_low{ 0.0f };
static std::atomic<float>    g_game_high{ 0.0f };

// ---------------------------------------------------------------------------
// Диагностика адресов памяти из impulse.rs / wheels.rs / haptics.rs (Read-Only)
// ---------------------------------------------------------------------------
struct NativeCheck {
    const char* name;
    uint64_t    rva;
    uint64_t    hash;
};

static constexpr uint64_t SCRIPT_UPDATE_RVA   = 0x4f677a0ULL;
static constexpr uint64_t OUTPUT_STEP_RVA     = 0x4e59960ULL;
static constexpr uint64_t COMP_WIDTH_RVA      = 0x0abbdfe4ULL;
static constexpr uint64_t COMP_MAP_RVA        = 0x0abbdff0ULL;
static constexpr uint64_t COMP_POOLS_RVA      = 0x0abbe000ULL;
static constexpr uint64_t WHEELS_VTABLE_RVA   = 0x6545ed0ULL;
static constexpr uint64_t HAPTICS_MANAGER_RVA = 0x0a924088ULL;
static constexpr uint64_t PAD_HAPTICS_ID_RVA  = 0x0aa36944ULL;

static constexpr uint8_t OUTPUT_PROLOGUE[17] = {
    0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0xa0, 0x00,
    0x00, 0x00, 0x48, 0x8b, 0xb1, 0xb0, 0x07, 0x00, 0x00
};

static constexpr NativeCheck NATIVES[6] = {
    { "PLAYER_PED_ID",             0x4504480ULL, 0x6471f11ff69d8a77ULL },
    { "GET_VEHICLE_PED_IS_IN",     0x4bf5050ULL, 0xe5d157829f6b52feULL },
    { "GET_ENTITY_SPEED",          0x3c0a900ULL, 0x5acc207e04945aefULL },
    { "GET_ENTITY_SPEED_VECTOR",   0x3c0a880ULL, 0x95be623a0d24f67eULL },
    { "IS_ENTITY_IN_AIR",          0x3c0ded0ULL, 0xb68dff497791c813ULL },
    { "GET_VEHICLE_ENGINE_HEALTH", 0x4a865d0ULL, 0xbc4ddf7e6f240053ULL },
};

static bool ReadMem(uint64_t addr, void* out, size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, size, &got) != 0 && got == size;
}

static bool IsReadableProtect(DWORD p) {
    if (p & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD b = p & 0xFF;
    return b == PAGE_READONLY || b == PAGE_READWRITE || b == PAGE_WRITECOPY ||
           b == PAGE_EXECUTE_READ || b == PAGE_EXECUTE_READWRITE || b == PAGE_EXECUTE_WRITECOPY;
}

static bool IsExecReadableProtect(DWORD p) {
    if (p & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD b = p & 0xFF;
    return b == PAGE_EXECUTE_READ || b == PAGE_EXECUTE_READWRITE || b == PAGE_EXECUTE_WRITECOPY;
}

static std::string HexBytes(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve(len * 3);
    char tmp[4];
    for (size_t i = 0; i < len; ++i) {
        sprintf_s(tmp, i + 1 < len ? "%02X " : "%02X", data[i]);
        out += tmp;
    }
    return out;
}

static size_t FindBytes(const uint8_t* hay, size_t hay_len, const uint8_t* needle, size_t needle_len) {
    if (needle_len == 0 || hay_len < needle_len) return SIZE_MAX;
    for (size_t i = 0; i <= hay_len - needle_len; ++i) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool ProbeTitleBase(uint64_t base, const char* label) {
    LogFmt("=== DIAG Probe base=0x%016llX (%s) ===", static_cast<unsigned long long>(base), label);

    uint8_t hdr[0x400]{};
    uint32_t img_size = 0;
    if (ReadMem(base, hdr, sizeof(hdr))) {
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hdr);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= sizeof(hdr)) {
            auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(hdr + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                img_size = nt->OptionalHeader.SizeOfImage;
                LogFmt("  PE OK: SizeOfImage=0x%08X (%.1f MB) TimeDateStamp=0x%08X",
                    img_size, img_size / (1024.0 * 1024.0), nt->FileHeader.TimeDateStamp);
            } else {
                LogFmt("  Header: MZ found, no PE signature");
            }
        } else {
            LogFmt("  Header: readable, non-PE (%s)", HexBytes(hdr, 8).c_str());
        }
    } else {
        LogFmt("  Header: NOT readable at base");
    }

    // 1. Проверка якоря OUTPUT_PROLOGUE (1.0.2.1)
    uint8_t out_bytes[17]{};
    bool anchor_match = false;
    if (ReadMem(base + OUTPUT_STEP_RVA, out_bytes, sizeof(out_bytes))) {
        anchor_match = (memcmp(out_bytes, OUTPUT_PROLOGUE, sizeof(OUTPUT_PROLOGUE)) == 0);
        LogFmt("  [haptics] OUTPUT_STEP (+0x%llX): %s | bytes: %s",
            static_cast<unsigned long long>(OUTPUT_STEP_RVA),
            anchor_match ? "EXACT 1.0.2.1 MATCH" : "MISMATCH",
            HexBytes(out_bytes, 16).c_str());
    } else {
        LogFmt("  [haptics] OUTPUT_STEP (+0x%llX): UNREADABLE", static_cast<unsigned long long>(OUTPUT_STEP_RVA));
    }

    // 2. Проверка script update
    uint8_t su_bytes[16]{};
    if (ReadMem(base + SCRIPT_UPDATE_RVA, su_bytes, sizeof(su_bytes))) {
        MEMORY_BASIC_INFORMATION mbi{};
        DWORD prot = 0;
        if (VirtualQuery(reinterpret_cast<LPCVOID>(base + SCRIPT_UPDATE_RVA), &mbi, sizeof(mbi)) == sizeof(mbi)) {
            prot = mbi.Protect;
        }
        LogFmt("  [impulse] SCRIPT_UPDATE (+0x%llX): readable prot=0x%X | bytes: %s",
            static_cast<unsigned long long>(SCRIPT_UPDATE_RVA), prot, HexBytes(su_bytes, 16).c_str());
    } else {
        LogFmt("  [impulse] SCRIPT_UPDATE (+0x%llX): UNREADABLE", static_cast<unsigned long long>(SCRIPT_UPDATE_RVA));
    }

    // 3. Проверка 6 нативов и их хешей из impulse.rs
    int native_matches = 0;
    uint8_t fn_buf[512]{};
    for (const auto& n : NATIVES) {
        if (ReadMem(base + n.rva, fn_buf, sizeof(fn_buf))) {
            uint8_t hash_le[8]{};
            memcpy(hash_le, &n.hash, 8);
            size_t pos = FindBytes(fn_buf, sizeof(fn_buf), hash_le, 8);
            if (pos != SIZE_MAX) {
                native_matches++;
                LogFmt("  [native] %-26s (+0x%llX): HASH MATCH at +0x%zX | %s",
                    n.name, static_cast<unsigned long long>(n.rva), pos, HexBytes(fn_buf, 12).c_str());
            } else {
                LogFmt("  [native] %-26s (+0x%llX): hash not in first 512B | %s",
                    n.name, static_cast<unsigned long long>(n.rva), HexBytes(fn_buf, 12).c_str());
            }
        } else {
            LogFmt("  [native] %-26s (+0x%llX): UNREADABLE", n.name, static_cast<unsigned long long>(n.rva));
        }
    }

    // 4. Проверка таблицы компонентов колёс и vtable из wheels.rs
    uint32_t comp_width = 0;
    uint64_t comp_map = 0, comp_pools = 0;
    bool ok_w = ReadMem(base + COMP_WIDTH_RVA, &comp_width, sizeof(comp_width));
    bool ok_m = ReadMem(base + COMP_MAP_RVA, &comp_map, sizeof(comp_map));
    bool ok_p = ReadMem(base + COMP_POOLS_RVA, &comp_pools, sizeof(comp_pools));

    LogFmt("  [wheels] COMP_WIDTH (+0x%llX): %s (val=%u / 0x%X)",
        static_cast<unsigned long long>(COMP_WIDTH_RVA), ok_w ? "OK" : "UNREADABLE", comp_width, comp_width);
    LogFmt("  [wheels] COMP_MAP   (+0x%llX): %s (val=0x%016llX)",
        static_cast<unsigned long long>(COMP_MAP_RVA), ok_m ? "OK" : "UNREADABLE", static_cast<unsigned long long>(comp_map));
    LogFmt("  [wheels] COMP_POOLS (+0x%llX): %s (val=0x%016llX)",
        static_cast<unsigned long long>(COMP_POOLS_RVA), ok_p ? "OK" : "UNREADABLE", static_cast<unsigned long long>(comp_pools));

    if (ok_m && comp_map > 0x10000) {
        uint8_t map_sample[16]{};
        bool mr = ReadMem(comp_map, map_sample, sizeof(map_sample));
        LogFmt("           *COMP_MAP readable=%s | %s", mr ? "YES" : "NO", mr ? HexBytes(map_sample, 16).c_str() : "-");
    }
    if (ok_p && comp_pools > 0x10000) {
        uint8_t pool_sample[16]{};
        bool pr = ReadMem(comp_pools, pool_sample, sizeof(pool_sample));
        LogFmt("           *COMP_POOLS readable=%s | %s", pr ? "YES" : "NO", pr ? HexBytes(pool_sample, 16).c_str() : "-");
    }

    uint64_t vt[3]{};
    if (ReadMem(base + WHEELS_VTABLE_RVA, vt, sizeof(vt))) {
        uint64_t end_est = base + (img_size ? static_cast<uint64_t>(img_size) : 0x10000000ULL);
        bool in_img = (vt[0] >= base && vt[0] < end_est) && (vt[1] >= base && vt[1] < end_est);
        LogFmt("  [wheels] WHEELS_VTABLE (+0x%llX): %s | [0]=0x%016llX [1]=0x%016llX [2]=0x%016llX",
            static_cast<unsigned long long>(WHEELS_VTABLE_RVA),
            in_img ? "LOOKS VALID (ptrs inside image)" : "ptrs outside image",
            static_cast<unsigned long long>(vt[0]),
            static_cast<unsigned long long>(vt[1]),
            static_cast<unsigned long long>(vt[2]));
    } else {
        LogFmt("  [wheels] WHEELS_VTABLE (+0x%llX): UNREADABLE", static_cast<unsigned long long>(WHEELS_VTABLE_RVA));
    }

    // 5. Доп. проверка .data-секции через haptics.rs
    uint64_t h_mgr = 0;
    uint16_t h_id = 0xFFFF;
    bool ok_hm = ReadMem(base + HAPTICS_MANAGER_RVA, &h_mgr, sizeof(h_mgr));
    bool ok_hi = ReadMem(base + PAD_HAPTICS_ID_RVA, &h_id, sizeof(h_id));
    LogFmt("  [data]   AUDIO_MGR (+0x%llX): %s (0x%016llX) | PAD_HAPTICS_ID (+0x%llX): %s (%u)",
        static_cast<unsigned long long>(HAPTICS_MANAGER_RVA), ok_hm ? "OK" : "UNREADABLE", static_cast<unsigned long long>(h_mgr),
        static_cast<unsigned long long>(PAD_HAPTICS_ID_RVA), ok_hi ? "OK" : "UNREADABLE", static_cast<unsigned>(h_id));

    LogFmt("  Summary: anchor=%s, native_hash_matches=%d/6", anchor_match ? "YES" : "NO", native_matches);
    return anchor_match || native_matches >= 3;
}

static void RunMemoryDiagnostic(const char* pass_name) {
    LogFmt("==================================================");
    LogFmt("MEMORY DIAGNOSTIC START (%s)", pass_name);

    std::vector<std::pair<uint64_t, std::string>> candidates;
    auto add_candidate = [&](uint64_t b, const std::string& label) {
        for (const auto& c : candidates) {
            if (c.first == b) return;
        }
        candidates.emplace_back(b, label);
    };

    // 1. Главный EXE и стандартный адрес 0x140000000
    uint64_t main_base = reinterpret_cast<uint64_t>(GetModuleHandle(nullptr));
    add_candidate(main_base, "main_exe");
    add_candidate(0x140000000ULL, "fixed_0x140000000");

    // 2. Поиск всех крупных PE-образов (>= 80 МБ) и крупных исполняемых регионов
    struct ExecRegion {
        uint64_t base;
        uint64_t size;
        uint64_t alloc_base;
    };
    std::vector<ExecRegion> exec_regions;

    uint64_t addr = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        uint64_t rbase = reinterpret_cast<uint64_t>(mbi.BaseAddress);
        uint64_t rsize = static_cast<uint64_t>(mbi.RegionSize);
        if (rsize == 0) break;

        if (mbi.State == MEM_COMMIT && mbi.AllocationBase != reinterpret_cast<PVOID>(g_hModule)) {
            if (mbi.BaseAddress == mbi.AllocationBase && IsReadableProtect(mbi.Protect)) {
                uint8_t hdr[0x400]{};
                if (ReadMem(rbase, hdr, sizeof(hdr))) {
                    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hdr);
                    if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
                        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= sizeof(hdr)) {
                        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(hdr + dos->e_lfanew);
                        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage >= 0x05000000U) {
                            char modName[MAX_PATH]{};
                            std::string tag = "mapped_large_PE";
                            if (GetModuleFileNameA(reinterpret_cast<HMODULE>(rbase), modName, MAX_PATH) > 0) {
                                tag = modName;
                            }
                            LogFmt("Found large PE image: base=0x%016llX SizeOfImage=0x%08X (%s)",
                                static_cast<unsigned long long>(rbase), nt->OptionalHeader.SizeOfImage, tag.c_str());
                            add_candidate(rbase, tag);
                        }
                    }
                }
            }
            if (IsExecReadableProtect(mbi.Protect) && rsize >= 0x00800000ULL && rsize <= 0x20000000ULL) {
                exec_regions.push_back({ rbase, rsize, reinterpret_cast<uint64_t>(mbi.AllocationBase) });
            }
        }

        if (rbase > UINT64_MAX - rsize) break;
        addr = rbase + rsize;
        if (addr >= 0x00007FFFFFFFFFFFULL) break;
    }

    LogFmt("Large executable regions (>=8MB) found: %zu", exec_regions.size());
    for (const auto& er : exec_regions) {
        LogFmt("  ExecRegion: base=0x%016llX size=0x%08llX (%.1f MB) alloc_base=0x%016llX",
            static_cast<unsigned long long>(er.base),
            static_cast<unsigned long long>(er.size),
            er.size / (1024.0 * 1024.0),
            static_cast<unsigned long long>(er.alloc_base));
        add_candidate(er.alloc_base, "exec_alloc_base");
    }

    bool matched_any = false;
    for (const auto& c : candidates) {
        if (ProbeTitleBase(c.first, c.second.c_str())) {
            matched_any = true;
        }
    }

    // 3. Если прямые кандидаты не совпали — ищем сигнатуры OUTPUT_PROLOGUE и PLAYER_PED_ID по крупным exec-регионам
    if (!matched_any && !exec_regions.empty()) {
        LogFmt("No direct base match; scanning %zu large exec regions for 1.0.2.1 signatures...", exec_regions.size());
        constexpr size_t CHUNK = 1024 * 1024;
        std::vector<uint8_t> buf(CHUNK + 64);

        uint8_t pped_hash[8]{};
        uint64_t h_val = NATIVES[0].hash;
        memcpy(pped_hash, &h_val, 8);

        bool found_prologue = false;
        bool found_pped = false;

        for (const auto& er : exec_regions) {
            for (uint64_t off = 0; off < er.size; off += CHUNK) {
                size_t to_read = static_cast<size_t>(std::min<uint64_t>(CHUNK + 64, er.size - off));
                if (!ReadMem(er.base + off, buf.data(), to_read)) continue;

                if (!found_prologue) {
                    size_t pos = FindBytes(buf.data(), to_read, OUTPUT_PROLOGUE, sizeof(OUTPUT_PROLOGUE));
                    if (pos != SIZE_MAX) {
                        uint64_t hit = er.base + off + pos;
                        uint64_t implied = hit - OUTPUT_STEP_RVA;
                        LogFmt("SCAN HIT: OUTPUT_PROLOGUE at 0x%016llX -> implied base=0x%016llX",
                            static_cast<unsigned long long>(hit), static_cast<unsigned long long>(implied));
                        found_prologue = true;
                        ProbeTitleBase(implied, "implied_from_prologue");
                    }
                }
                if (!found_pped) {
                    size_t pos = FindBytes(buf.data(), to_read, pped_hash, 8);
                    if (pos != SIZE_MAX) {
                        uint64_t hit = er.base + off + pos;
                        LogFmt("SCAN HIT: PLAYER_PED_ID hash at 0x%016llX (alloc_base=0x%016llX, rva_from_alloc=0x%llX)",
                            static_cast<unsigned long long>(hit),
                            static_cast<unsigned long long>(er.alloc_base),
                            static_cast<unsigned long long>(hit - er.alloc_base));
                        found_pped = true;
                    }
                }
                if (found_prologue && found_pped) break;
            }
            if (found_prologue && found_pped) break;
        }
        if (!found_prologue && !found_pped) {
            LogFmt("SCAN RESULT: neither OUTPUT_PROLOGUE nor PLAYER_PED_ID hash found in large exec regions.");
        }
    }

    LogFmt("MEMORY DIAGNOSTIC END (%s)", pass_name);
    LogFmt("==================================================");
}

// ---------------------------------------------------------------------------
// MinHook-трамплины для XInputSetState
// ---------------------------------------------------------------------------
using XInputSetState_t = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);

static constexpr int     MAX_HOOKS = 4;
static void*             g_hooked_targets[MAX_HOOKS]{};
static XInputSetState_t  g_orig_funcs[MAX_HOOKS]{};
static int               g_hook_count = 0;

static DWORD HandleXInputSetState(int idx, DWORD dwUserIndex, XINPUT_VIBRATION* pVibration) {
    if (dwUserIndex == 0 && pVibration) {
        float low  = std::clamp(static_cast<float>(pVibration->wLeftMotorSpeed) / 65535.0f, 0.0f, 1.0f);
        float high = std::clamp(static_cast<float>(pVibration->wRightMotorSpeed) / 65535.0f, 0.0f, 1.0f);

        g_game_low.store(low, std::memory_order_relaxed);
        g_game_high.store(high, std::memory_order_relaxed);

        if (!g_hook_fired.exchange(true, std::memory_order_acq_rel)) {
            LogFmt("SUCCESS: XInputSetState[%d] called! low=%.3f high=%.3f", idx, low, high);
        }
        if ((low > 0.01f || high > 0.01f) && !g_nonzero_logged.exchange(true, std::memory_order_relaxed)) {
            g_first_nonzero_ms.store(now_ms(), std::memory_order_relaxed);
            LogFmt("SUCCESS: Non-zero rumble captured! low=%.3f high=%.3f", low, high);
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
        MH_STATUS st = MH_CreateHook(fn, g_detours[slot], reinterpret_cast<void**>(&g_orig_funcs[slot]));
        if (st == MH_OK) {
            st = MH_EnableHook(fn);
            if (st == MH_OK) {
                g_hooked_targets[slot] = fn;
                g_hook_count++;
                LogFmt("Hooked XInputSetState in %s (slot %d)", name, slot);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Основной цикл (~83 Гц, шаг 12 мс)
// ---------------------------------------------------------------------------
static void ImpulseLoop() {
    ResetLogFile();

    bool com_ok = false;
    try {
        init_apartment(apartment_type::multi_threaded);
        com_ok = true;
    } catch (...) {}

    MH_STATUS mh = MH_Initialize();
    LogFmt("MH_Initialize status=%d", static_cast<int>(mh));
    HookAllXInputDlls();

    Config cfg{};
    Gamepad pad{ nullptr };

    float prev_low      = 0.0f;
    float prev_high     = 0.0f;
    float abs_phase     = 0.0f;
    float shot_phase    = 0.0f;
    float virtual_speed = 0.0f;

    bool     prev_rt_held   = false;
    uint64_t rt_press_ms    = 0;
    uint64_t rumble_hold_ms = 0;

    bool diag_pass1_done = false;
    bool diag_pass2_done = false;

    Pulse shot_pulse{};
    Pulse impact_pulse{};

    uint64_t prev_ms = now_ms();
    uint64_t last_pad_check = 0;
    uint64_t last_hook_scan = 0;
    bool logged_pad_state = false;

    while (g_running.load(std::memory_order_acquire)) {
        uint64_t now = now_ms();
        float dt = static_cast<float>(now - prev_ms) / 1000.0f;
        if (dt <= 0.0001f || dt > 0.15f) dt = 0.012f;
        prev_ms = now;

        if (!g_hook_fired.load(std::memory_order_relaxed) && (now - last_hook_scan >= 1000)) {
            last_hook_scan = now;
            HookAllXInputDlls();
        }

        // Проход 1: сразу после старта игры (как сработал XInput или прошло 15 с)
        if (!diag_pass1_done && (g_hook_fired.load(std::memory_order_relaxed) || now >= 15000)) {
            diag_pass1_done = true;
            RunMemoryDiagnostic("PASS 1 - startup");
        }

        // Проход 2: через 5 с после первой реальной вибрации (игрок уже в мире / машине)
        uint64_t first_nz = g_first_nonzero_ms.load(std::memory_order_relaxed);
        if (!diag_pass2_done && first_nz > 0 && now >= first_nz + 5000) {
            diag_pass2_done = true;
            RunMemoryDiagnostic("PASS 2 - in-game");
        }

        if (now - last_pad_check >= 2000 || !logged_pad_state) {
            last_pad_check = now;
            try {
                auto pads = Gamepad::Gamepads();
                uint32_t count = pads.Size();
                if (count == 1) {
                    pad = pads.GetAt(0);
                    if (!g_wgi_driving.exchange(true, std::memory_order_acq_rel) || !logged_pad_state) {
                        LogFmt("WGI gamepad active (count=1)");
                    }
                } else {
                    pad = nullptr;
                    if (g_wgi_driving.exchange(false, std::memory_order_acq_rel) || !logged_pad_state) {
                        LogFmt("WGI waiting for 1 gamepad (current count=%u)", count);
                    }
                }
                logged_pad_state = true;
            } catch (...) {
                pad = nullptr;
                g_wgi_driving.store(false, std::memory_order_release);
            }
        }

        if (pad && g_hook_fired.load(std::memory_order_acquire)) {
            try {
                auto reading = pad.GetCurrentReading();

                float game_low     = g_game_low.load(std::memory_order_relaxed);
                float game_high    = g_game_high.load(std::memory_order_relaxed);
                float total_rumble = std::max(game_low, game_high);

                float lt_in = static_cast<float>(reading.LeftTrigger);
                float rt_in = static_cast<float>(reading.RightTrigger);

                bool lt_held = lt_in > 0.18f;
                bool rt_held = rt_in > 0.20f;

                if (rt_held && !prev_rt_held) {
                    rt_press_ms = now;
                    rumble_hold_ms = 0;
                }
                prev_rt_held = rt_held;
                uint64_t rt_held_ms = rt_held ? (now - rt_press_ms) : 0;

                float delta_high = std::max(0.0f, game_high - prev_high);
                float delta_low  = std::max(0.0f, game_low - prev_low);

                uint32_t btns = static_cast<uint32_t>(reading.Buttons);
                uint32_t reset_mask = static_cast<uint32_t>(GamepadButtons::Menu) |
                                      static_cast<uint32_t>(GamepadButtons::Y);
                if ((btns & reset_mask) != 0) {
                    virtual_speed = 0.0f;
                }

                if (rt_in > 0.30f && lt_in < 0.15f) {
                    if (total_rumble < 0.35f) {
                        virtual_speed = std::min(1.0f, virtual_speed + dt * (0.45f * rt_in));
                    } else {
                        virtual_speed = std::max(0.0f, virtual_speed - dt * 0.50f);
                    }
                } else if (lt_in > 0.18f && rt_in < 0.15f) {
                    virtual_speed = std::max(0.0f, virtual_speed - dt * (0.35f + 0.55f * lt_in));
                } else if (lt_in > 0.18f && rt_in > 0.18f) {
                    virtual_speed = std::max(0.0f, virtual_speed - dt * 1.50f);
                } else {
                    virtual_speed = std::max(0.0f, virtual_speed - dt * 0.22f);
                }

                float out_lt = 0.0f;
                float out_rt = 0.0f;

                // 1. Правый курок
                if (lt_held && rt_held) {
                    if (total_rumble > 0.04f) {
                        if (delta_high > 0.05f || delta_low > 0.08f) {
                            float power = std::clamp(total_rumble * cfg.shot_gain, 0.25f, 1.0f);
                            shot_pulse = Pulse::start_pulse(now, 75, power);
                        }
                        shot_phase += TAU * cfg.shot_freq_hz * dt;
                        if (shot_phase > TAU) shot_phase -= TAU;
                        float mod = 0.65f + 0.35f * std::sin(shot_phase);
                        float sustained = std::clamp((game_high * 0.65f + game_low * 0.25f) * mod, 0.0f, 0.78f);
                        out_rt = std::max(out_rt, sustained);
                    }
                } else if (rt_held) {
                    if (total_rumble > 0.08f) {
                        rumble_hold_ms += static_cast<uint64_t>(dt * 1000.0f);
                    } else {
                        rumble_hold_ms = 0;
                    }

                    bool fresh_press        = (rt_held_ms < 380);
                    bool strong_event       = (total_rumble >= cfg.shift_filter_threshold) || (delta_high >= 0.22f);
                    bool sustained_traction = (rumble_hold_ms >= cfg.shift_filter_ms) && (total_rumble >= 0.14f);

                    if (fresh_press && total_rumble > 0.06f) {
                        if (delta_high > 0.07f || delta_low > 0.10f) {
                            float power = std::clamp(total_rumble * cfg.shot_gain, 0.25f, 1.0f);
                            shot_pulse = Pulse::start_pulse(now, 75, power);
                        }
                        out_rt = std::max(out_rt, std::clamp(total_rumble * 0.55f, 0.0f, 0.70f));
                    } else if (strong_event) {
                        if (delta_high > 0.15f || delta_low > 0.18f) {
                            float power = std::clamp(total_rumble * cfg.shot_gain, 0.28f, 1.0f);
                            shot_pulse = Pulse::start_pulse(now, 75, power);
                        }
                        shot_phase += TAU * cfg.shot_freq_hz * dt;
                        if (shot_phase > TAU) shot_phase -= TAU;
                        float mod = 0.65f + 0.35f * std::sin(shot_phase);
                        out_rt = std::max(out_rt, std::clamp((game_high * 0.60f + game_low * 0.25f) * mod, 0.0f, 0.75f));
                    } else if (sustained_traction) {
                        out_rt = std::max(out_rt, std::clamp(total_rumble * 0.42f, 0.0f, 0.45f));
                    }
                } else {
                    rumble_hold_ms = 0;
                }

                // 2. Аварии / взрывы
                if (!(lt_held && rt_held) && (delta_low > 0.32f || delta_high > 0.38f)) {
                    float power = std::clamp(total_rumble * cfg.impact_gain, 0.28f, 0.90f);
                    impact_pulse = Pulse::start_pulse(now, 180, power);
                    virtual_speed *= 0.35f;
                }

                // 3. Левый курок
                float abs_strength = 0.0f;

                if (lt_held && !rt_held) {
                    if (lt_in > cfg.abs_min_brake && total_rumble > 0.08f) {
                        float scale = std::clamp(total_rumble * 2.2f, 0.45f, 1.0f);
                        abs_strength = std::max(abs_strength, cfg.abs_gain * lt_in * scale);
                    } else if (total_rumble > 0.05f) {
                        float scale = std::clamp(total_rumble * 2.0f, 0.50f, 1.0f);
                        out_lt = std::max(out_lt, cfg.brake_gain * lt_in * scale);
                    }

                    if (virtual_speed > 0.12f) {
                        if (lt_in > cfg.abs_min_brake && virtual_speed > 0.30f) {
                            abs_strength = std::max(abs_strength, 0.24f * lt_in * virtual_speed);
                        } else {
                            float speed_scale = std::clamp(virtual_speed * 1.4f, 0.0f, 1.0f);
                            out_lt = std::max(out_lt, cfg.brake_gain * lt_in * speed_scale);
                        }
                    }
                } else if (lt_held && rt_held && total_rumble > 0.06f) {
                    float scale = std::clamp(total_rumble * 1.5f, 0.30f, 1.0f);
                    out_lt = std::max(out_lt, cfg.brake_gain * 0.8f * lt_in * scale);
                }

                if (abs_strength > 0.0f) {
                    abs_phase += TAU * cfg.abs_freq_hz * dt;
                    if (abs_phase > TAU) abs_phase -= TAU;
                    out_lt = std::max(out_lt, abs_strength * (0.5f + 0.5f * std::sin(abs_phase)));
                }

                out_lt = std::max({ out_lt, impact_pulse.at(now) });
                out_rt = std::max({ out_rt, shot_pulse.at(now), impact_pulse.at(now) });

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

    if (pad && g_hook_fired.load(std::memory_order_relaxed)) {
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
        InitLogPath(hModule);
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
