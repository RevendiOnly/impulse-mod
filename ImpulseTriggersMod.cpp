#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#include <tlhelp32.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdint>

using namespace winrt;
using namespace Windows::Gaming::Input;

// ---------------------------------------------------------------------------
// Конфигурация
// ---------------------------------------------------------------------------
struct Config {
    float gain = 1.0f;
    float abs_freq_hz = 15.0f;
    float abs_min_brake = 0.55f;
    float abs_gain = 0.30f;
    float brake_gain = 0.14f;
    float shot_gain = 0.90f;
    float impact_gain = 0.65f;
    float motor_floor = 0.08f;
    float max_trigger = 1.0f;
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

// ---------------------------------------------------------------------------
// Глобальное состояние
// ---------------------------------------------------------------------------
static std::atomic<bool>     g_running{ true };
static std::atomic<bool>     g_hook_received_data{ false };
static std::atomic<uint32_t> g_game_low{ 0 };
static std::atomic<uint32_t> g_game_high{ 0 };
static std::atomic<uint64_t> g_last_rumble_ms{ 0 };
static std::thread           g_worker;

static uint64_t now_ms() {
    static auto start = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    ).count();
}

static float load_f32(const std::atomic<uint32_t>& a) {
    uint32_t bits = a.load(std::memory_order_relaxed);
    float val;
    memcpy(&val, &bits, sizeof(val));
    return val;
}

static void store_f32(std::atomic<uint32_t>& a, float v) {
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    a.store(bits, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Перехват XInputSetState во всех загруженных модулях процесса
// ---------------------------------------------------------------------------
using XInputSetState_t = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
static XInputSetState_t g_orig_XInputSetState = nullptr;

DWORD WINAPI Hooked_XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVibration) {
    if (dwUserIndex == 0 && pVibration) {
        g_hook_received_data.store(true, std::memory_order_relaxed);
        float low  = static_cast<float>(pVibration->wLeftMotorSpeed) / 65535.0f;
        float high = static_cast<float>(pVibration->wRightMotorSpeed) / 65535.0f;
        store_f32(g_game_low, std::clamp(low, 0.0f, 1.0f));
        store_f32(g_game_high, std::clamp(high, 0.0f, 1.0f));
        if (low > 0.01f || high > 0.01f) {
            g_last_rumble_ms.store(now_ms(), std::memory_order_relaxed);
        }
        // Не глушим оригинальную вибрацию, пока наш цикл не возьмёт управление
        return ERROR_SUCCESS;
    }
    return g_orig_XInputSetState ? g_orig_XInputSetState(dwUserIndex, pVibration) : ERROR_SUCCESS;
}

void InstallIATHook(HMODULE module, const char* dllName, const char* funcName, void* hookFunc, void** origFunc) {
    if (!module || module == GetModuleHandle(nullptr)) {
        // Для главного модуля не выходим
    }
    auto base = reinterpret_cast<uint8_t*>(module);
    auto dos  = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;

    auto imp = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        const char* name = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(name, dllName) != 0) continue;

        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;
        auto origThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->OriginalFirstThunk);
        auto thunk     = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++thunk) {
            if (origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            auto importByName = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + origThunk->u1.AddressOfData);
            if (strcmp(importByName->Name, funcName) != 0) continue;

            if (thunk->u1.Function == reinterpret_cast<ULONG_PTR>(hookFunc)) return;

            DWORD oldProt;
            if (VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                if (origFunc && !*origFunc) {
                    *origFunc = reinterpret_cast<void*>(thunk->u1.Function);
                }
                thunk->u1.Function = reinterpret_cast<ULONG_PTR>(hookFunc);
                VirtualProtect(&thunk->u1.Function, sizeof(void*), oldProt, &oldProt);
            }
            return;
        }
    }
}

void HookAllModules() {
    const char* dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "XInputUap.dll" };
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            for (const char* d : dlls) {
                InstallIATHook(me.hModule, d, "XInputSetState",
                    reinterpret_cast<void*>(Hooked_XInputSetState),
                    reinterpret_cast<void**>(&g_orig_XInputSetState));
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
}

// ---------------------------------------------------------------------------
// Основной цикл
// ---------------------------------------------------------------------------
void ImpulseLoop() {
    init_apartment();
    Config cfg{};

    float prev_low = 0.0f;
    float prev_high = 0.0f;
    float abs_phase = 0.0f;

    Pulse shot_pulse{};
    Pulse impact_pulse{};

    uint64_t prev_ms = now_ms();
    int hook_retry = 0;

    while (g_running.load(std::memory_order_acquire)) {
        // Периодически проверяем все модули (если XInput подгрузился позже)
        if (!g_hook_received_data.load(std::memory_order_relaxed) && (hook_retry++ % 120 == 0)) {
            HookAllModules();
        }

        uint64_t now = now_ms();
        float dt = static_cast<float>(now - prev_ms) / 1000.0f;
        if (dt <= 0.0001f || dt > 0.15f) dt = 0.012f;
        prev_ms = now;

        auto gamepads = Gamepad::Gamepads();
        if (gamepads.Size() == 1 && g_hook_received_data.load(std::memory_order_relaxed)) {
            auto pad = gamepads.GetAt(0);
            auto reading = pad.GetCurrentReading();

            float game_low  = load_f32(g_game_low);
            float game_high = load_f32(g_game_high);
            float lt_in = static_cast<float>(reading.LeftTrigger);
            float rt_in = static_cast<float>(reading.RightTrigger);

            bool aiming   = lt_in > 0.25f;
            bool shooting = rt_in > 0.25f;

            float delta_high = std::max(0.0f, game_high - prev_high);
            float delta_low  = std::max(0.0f, game_low - prev_low);

            float out_lt = 0.0f;
            float out_rt = 0.0f;

            // 1. Выстрел (RT нажат + реальная вибрация от игры)
            if (shooting && (delta_high > 0.08f || delta_low > 0.12f)) {
                float power = std::clamp(std::max(game_high, game_low) * cfg.shot_gain, 0.25f, 1.0f);
                shot_pulse = Pulse::start_pulse(now, 75, power);
            }

            // 2. Удар / авария (резкий скачок вибрации от игры)
            if (!shooting && (delta_low > 0.30f || delta_high > 0.30f)) {
                float power = std::clamp(std::max(game_low, game_high) * cfg.impact_gain, 0.25f, 0.90f);
                impact_pulse = Pulse::start_pulse(now, 200, power);
            }

            // 3. Тормоз / ABS (только при зажатом LT и реальной вибрации игры)
            if (lt_in > cfg.abs_min_brake && game_low > 0.15f) {
                abs_phase += TAU * cfg.abs_freq_hz * dt;
                if (abs_phase > TAU) abs_phase -= TAU;
                out_lt = std::max(out_lt, cfg.abs_gain * lt_in * (0.5f + 0.5f * std::sin(abs_phase)));
            } else if (aiming && game_low > 0.05f) {
                out_lt = std::max(out_lt, cfg.brake_gain * lt_in);
            }

            out_lt = std::max({ out_lt, impact_pulse.at(now) });
            out_rt = std::max({ out_rt, shot_pulse.at(now), impact_pulse.at(now) });

            // Передаём ВСЕ 4 мотора, только когда хук реально получает данные от игры
            GamepadVibration vib{};
            vib.LeftMotor    = game_low;
            vib.RightMotor   = game_high;
            vib.LeftTrigger  = shape(out_lt, cfg);
            vib.RightTrigger = shape(out_rt, cfg);
            pad.Vibration(vib);

            prev_low  = game_low;
            prev_high = game_high;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }

    auto gamepads = Gamepad::Gamepads();
    if (gamepads.Size() == 1 && g_hook_received_data.load(std::memory_order_relaxed)) {
        GamepadVibration zero{};
        gamepads.GetAt(0).Vibration(zero);
    }

    uninit_apartment();
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        g_running.store(true, std::memory_order_release);
        g_worker = std::thread(ImpulseLoop);
        break;
    case DLL_PROCESS_DETACH:
        g_running.store(false, std::memory_order_release);
        if (g_worker.joinable()) g_worker.join();
        break;
    }
    return TRUE;
}
