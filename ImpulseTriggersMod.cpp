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

    // Фильтр переключений передач при удержании газа
    float shift_filter_threshold = 0.32f; // Ниже этого на ровном газе — не выстрел
    uint64_t shift_filter_ms     = 200;   // Короче 200 мс — переключение, игнорируем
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
        fprintf(f, "--- ImpulseTriggersMod log ---\n");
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
static HMODULE            g_hModule = nullptr;
static HANDLE             g_thread  = nullptr;
static std::atomic<bool>  g_running{ false };
static std::atomic<bool>  g_wgi_driving{ false };
static std::atomic<bool>  g_hook_fired{ false };
static std::atomic<bool>  g_nonzero_logged{ false };
static std::atomic<float> g_game_low{ 0.0f };
static std::atomic<float> g_game_high{ 0.0f };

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

                // Сброс виртуальной скорости при выходе из авто (Y) или открытии меню (Menu)
                uint32_t btns = static_cast<uint32_t>(reading.Buttons);
                uint32_t reset_mask = static_cast<uint32_t>(GamepadButtons::Menu) |
                                      static_cast<uint32_t>(GamepadButtons::Y);
                if ((btns & reset_mask) != 0) {
                    virtual_speed = 0.0f;
                }

                // Оценка набранного хода машины для плавного тормоза без вибрации игры
                if (rt_in > 0.30f && lt_in < 0.15f) {
                    if (total_rumble < 0.35f) {
                        virtual_speed = std::min(1.0f, virtual_speed + dt * (0.45f * rt_in));
                    } else {
                        // Сильная вибрация (стрельба от бедра или авария) — не копим скорость
                        virtual_speed = std::max(0.0f, virtual_speed - dt * 0.50f);
                    }
                } else if (lt_in > 0.18f && rt_in < 0.15f) {
                    // Торможение — скорость быстро падает до полной остановки
                    virtual_speed = std::max(0.0f, virtual_speed - dt * (0.35f + 0.55f * lt_in));
                } else if (lt_in > 0.18f && rt_in > 0.18f) {
                    // Прицел + выстрел или бернаут
                    virtual_speed = std::max(0.0f, virtual_speed - dt * 1.50f);
                } else {
                    // Движение накатом
                    virtual_speed = std::max(0.0f, virtual_speed - dt * 0.22f);
                }

                float out_lt = 0.0f;
                float out_rt = 0.0f;

                // -----------------------------------------------------------
                // 1. Правый курок (стрельба + тяжёлая пробуксовка без толчков КПП)
                // -----------------------------------------------------------
                if (lt_held && rt_held) {
                    // Стрельба из прицела (или бернаут): максимально отзывчиво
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
                    // Нажат только RT: стрельба от бедра или газ в машине
                    if (total_rumble > 0.08f) {
                        rumble_hold_ms += static_cast<uint64_t>(dt * 1000.0f);
                    } else {
                        rumble_hold_ms = 0;
                    }

                    bool fresh_press        = (rt_held_ms < 380);
                    bool strong_event       = (total_rumble >= cfg.shift_filter_threshold) || (delta_high >= 0.22f);
                    bool sustained_traction = (rumble_hold_ms >= cfg.shift_filter_ms) && (total_rumble >= 0.14f);

                    if (fresh_press && total_rumble > 0.06f) {
                        // Выстрел от бедра или резкий старт с пробуксовкой
                        if (delta_high > 0.07f || delta_low > 0.10f) {
                            float power = std::clamp(total_rumble * cfg.shot_gain, 0.25f, 1.0f);
                            shot_pulse = Pulse::start_pulse(now, 75, power);
                        }
                        out_rt = std::max(out_rt, std::clamp(total_rumble * 0.55f, 0.0f, 0.70f));
                    } else if (strong_event) {
                        // Очередь от бедра или мощный срыв колёс
                        if (delta_high > 0.15f || delta_low > 0.18f) {
                            float power = std::clamp(total_rumble * cfg.shot_gain, 0.28f, 1.0f);
                            shot_pulse = Pulse::start_pulse(now, 75, power);
                        }
                        shot_phase += TAU * cfg.shot_freq_hz * dt;
                        if (shot_phase > TAU) shot_phase -= TAU;
                        float mod = 0.65f + 0.35f * std::sin(shot_phase);
                        out_rt = std::max(out_rt, std::clamp((game_high * 0.60f + game_low * 0.25f) * mod, 0.0f, 0.75f));
                    } else if (sustained_traction) {
                        // Длительная пробуксовка / грунтовка (короткие переключения передач сюда не попадают)
                        out_rt = std::max(out_rt, std::clamp(total_rumble * 0.42f, 0.0f, 0.45f));
                    }
                } else {
                    rumble_hold_ms = 0;
                }

                // -----------------------------------------------------------
                // 2. Аварии / взрывы — на оба курка (не перебивают стрельбу из прицела)
                // -----------------------------------------------------------
                if (!(lt_held && rt_held) && (delta_low > 0.32f || delta_high > 0.38f)) {
                    float power = std::clamp(total_rumble * cfg.impact_gain, 0.28f, 0.90f);
                    impact_pulse = Pulse::start_pulse(now, 180, power);
                    virtual_speed *= 0.35f;
                }

                // -----------------------------------------------------------
                // 3. Левый курок (тормоз / 15 Гц ABS / поддержка при стрельбе)
                // -----------------------------------------------------------
                float abs_strength = 0.0f;

                if (lt_held && !rt_held) {
                    // Вариант A: реальная вибрация от игры (учитываем и low, и high)
                    if (lt_in > cfg.abs_min_brake && total_rumble > 0.08f) {
                        float scale = std::clamp(total_rumble * 2.2f, 0.45f, 1.0f);
                        abs_strength = std::max(abs_strength, cfg.abs_gain * lt_in * scale);
                    } else if (total_rumble > 0.05f) {
                        float scale = std::clamp(total_rumble * 2.0f, 0.50f, 1.0f);
                        out_lt = std::max(out_lt, cfg.brake_gain * lt_in * scale);
                    }

                    // Вариант B: плавное или резкое торможение после разгона (даже если игра шлёт 0)
                    if (virtual_speed > 0.12f) {
                        if (lt_in > cfg.abs_min_brake && virtual_speed > 0.30f) {
                            abs_strength = std::max(abs_strength, 0.24f * lt_in * virtual_speed);
                        } else {
                            float speed_scale = std::clamp(virtual_speed * 1.4f, 0.0f, 1.0f);
                            out_lt = std::max(out_lt, cfg.brake_gain * lt_in * speed_scale);
                        }
                    }
                } else if (lt_held && rt_held && total_rumble > 0.06f) {
                    // Лёгкая отдача в левый курок при стрельбе из прицела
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
