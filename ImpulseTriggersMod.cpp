#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <algorithm>

using namespace winrt;
using namespace Windows::Gaming::Input;

std::atomic<bool> g_running{ true };
std::thread g_worker;

// Простой фильтр, чтобы курки не гудели на максимуме постоянно (как в фиксе Suspect 3.0.1)
double ApplyTriggerCurve(double value, double deadzone = 0.08, double maxPower = 0.45) {
    if (value < deadzone) return 0.0;
    double normalized = (value - deadzone) / (1.0 - deadzone);
    return std::clamp(normalized * maxPower, 0.0, maxPower);
}

void ImpulseLoop() {
    init_apartment();

    double prevRight = 0.0;
    double prevLeft = 0.0;

    while (g_running) {
        auto gamepads = Gamepad::Gamepads();
        if (gamepads.Size() > 0) {
            auto pad = gamepads.GetAt(0); // Первый подключённый геймпад Xbox
            auto reading = pad.GetCurrentReading();

            // Реакция на резкое нажатие (импульс) + мягкая отдача при удержании
            double rDelta = std::max(0.0, reading.RightTrigger - prevRight);
            double lDelta = std::max(0.0, reading.LeftTrigger - prevLeft);

            GamepadVibration vib{};
            // Основные моторы не трогаем, чтобы не мешать вибрации самой игры
            vib.LeftMotor = 0.0;
            vib.RightMotor = 0.0;

            // Правый курок (газ / стрельба)
            vib.RightTrigger = std::clamp(
                ApplyTriggerCurve(reading.RightTrigger, 0.1, 0.25) + (rDelta * 2.5),
                0.0, 0.85
            );

            // Левый курок (тормоз / прицеливание)
            vib.LeftTrigger = std::clamp(
                ApplyTriggerCurve(reading.LeftTrigger, 0.1, 0.20) + (lDelta * 2.0),
                0.0, 0.75
            );

            pad.Vibration(vib);

            prevRight = reading.RightTrigger;
            prevLeft = reading.LeftTrigger;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60 Гц
    }

    // При выходе выключаем моторы курков
    auto gamepads = Gamepad::Gamepads();
    if (gamepads.Size() > 0) {
        GamepadVibration zero{};
        gamepads.GetAt(0).Vibration(zero);
    }

    uninit_apartment();
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        g_running = true;
        g_worker = std::thread(ImpulseLoop);
        break;
    case DLL_PROCESS_DETACH:
        g_running = false;
        if (g_worker.joinable()) {
            g_worker.join();
        }
        break;
    }
    return TRUE;
}
