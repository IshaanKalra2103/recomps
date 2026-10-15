// xinput1_3.dll on SDL3 gamepads. Ordinal 2 = XInputGetState, 3 = XInputSetState.
#include <SDL3/SDL.h>

#include <algorithm>
#include <mutex>

#include "hle.h"

namespace {

std::mutex g_lock;
SDL_Gamepad* g_pads[4];
uint32_t g_packet[4];

SDL_Gamepad* pad(uint32_t i) {
    std::lock_guard<std::mutex> l(g_lock);
    if (i >= 4) return nullptr;
    if (g_pads[i] && SDL_GamepadConnected(g_pads[i])) return g_pads[i];
    g_pads[i] = nullptr;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    // Assign the i-th connected gamepad to user index i.
    if (ids && (int)i < n) g_pads[i] = SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
    return g_pads[i];
}

int16_t axis(SDL_Gamepad* p, SDL_GamepadAxis a, bool invert = false) {
    int v = SDL_GetGamepadAxis(p, a);
    if (invert) v = -v - 1;
    return (int16_t)std::clamp(v, -32768, 32767);
}

}  // namespace

static void get_state(Ctx* c) {
    uint32_t idx = ARG(0), out = ARG(1);
    SDL_Gamepad* p = pad(idx);
    if (!p) RET_STD(2, 1167);  // ERROR_DEVICE_NOT_CONNECTED
    uint16_t b = 0;
    auto btn = [&](SDL_GamepadButton sb, uint16_t mask) {
        if (SDL_GetGamepadButton(p, sb)) b |= mask;
    };
    btn(SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0001);
    btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0002);
    btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0004);
    btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0008);
    btn(SDL_GAMEPAD_BUTTON_START, 0x0010);
    btn(SDL_GAMEPAD_BUTTON_BACK, 0x0020);
    btn(SDL_GAMEPAD_BUTTON_LEFT_STICK, 0x0040);
    btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK, 0x0080);
    btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0100);
    btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0200);
    btn(SDL_GAMEPAD_BUTTON_SOUTH, 0x1000);
    btn(SDL_GAMEPAD_BUTTON_EAST, 0x2000);
    btn(SDL_GAMEPAD_BUTTON_WEST, 0x4000);
    btn(SDL_GAMEPAD_BUTTON_NORTH, 0x8000);
    G32(out) = ++g_packet[idx];
    G16(out + 4) = b;
    g_mem[out + 6] = (uint8_t)(SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
    g_mem[out + 7] = (uint8_t)(SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
    G16(out + 8) = (uint16_t)axis(p, SDL_GAMEPAD_AXIS_LEFTX);
    G16(out + 10) = (uint16_t)axis(p, SDL_GAMEPAD_AXIS_LEFTY, true);
    G16(out + 12) = (uint16_t)axis(p, SDL_GAMEPAD_AXIS_RIGHTX);
    G16(out + 14) = (uint16_t)axis(p, SDL_GAMEPAD_AXIS_RIGHTY, true);
    RET_STD(2, 0);
}

static void set_state(Ctx* c) {
    uint32_t idx = ARG(0), vib = ARG(1);
    if (SDL_Gamepad* p = pad(idx)) SDL_RumbleGamepad(p, G16(vib), G16(vib + 2), 200);
    RET_STD(2, pad(idx) ? 0 : 1167);
}

HLE_NAMED(xinput1_3, ord2, "#2") { get_state(c); }
HLE_NAMED(xinput1_3, ord3, "#3") { set_state(c); }
HLE(xinput1_3, XInputGetState) { get_state(c); }
HLE(xinput1_3, XInputSetState) { set_state(c); }
HLE(xinput1_3, XInputGetCapabilities) {
    if (!pad(ARG(0))) RET_STD(3, 1167);
    memset(g_mem + ARG(2), 0, 20);
    g_mem[ARG(2)] = 1;      // XINPUT_DEVTYPE_GAMEPAD
    g_mem[ARG(2) + 1] = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
    RET_STD(3, 0);
}
