// dinput8.dll: IDirectInput8W with system mouse and keyboard devices backed by SDL.
#include <SDL3/SDL.h>
#include <string.h>

#include <vector>

#include "com.h"
#include "hle.h"
#include "window.h"

namespace {

constexpr uint32_t DI_OK = 0, DIERR_NOTACQUIRED = 0x8007000Cu, DIERR_INVALIDPARAM = 0x80070057u,
                   E_NOINTERFACE = 0x80004002u, DIERR_DEVICENOTREG = 0x80040154u;

struct Device {
    bool mouse = false;
    bool acquired = false;
    bool exclusive = false;
    uint32_t buffer_size = 0;
};

com::Registry<Device> g_devices;
uint32_t g_dinput_vt = 0, g_device_vt = 0;
uint32_t g_dinput_obj = 0;

// SDL scancode -> DirectInput DIK code.
uint8_t dik(SDL_Scancode s) {
    static uint8_t table[SDL_SCANCODE_COUNT];
    static bool init = false;
    if (!init) {
        init = true;
        auto set = [](SDL_Scancode sc, uint8_t d) { table[sc] = d; };
        const SDL_Scancode letters[26] = {
            SDL_SCANCODE_A, SDL_SCANCODE_B, SDL_SCANCODE_C, SDL_SCANCODE_D, SDL_SCANCODE_E, SDL_SCANCODE_F,
            SDL_SCANCODE_G, SDL_SCANCODE_H, SDL_SCANCODE_I, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L,
            SDL_SCANCODE_M, SDL_SCANCODE_N, SDL_SCANCODE_O, SDL_SCANCODE_P, SDL_SCANCODE_Q, SDL_SCANCODE_R,
            SDL_SCANCODE_S, SDL_SCANCODE_T, SDL_SCANCODE_U, SDL_SCANCODE_V, SDL_SCANCODE_W, SDL_SCANCODE_X,
            SDL_SCANCODE_Y, SDL_SCANCODE_Z};
        const uint8_t letter_dik[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
        for (int i = 0; i < 26; i++) set(letters[i], letter_dik[i]);
        for (int i = 0; i < 9; i++) set((SDL_Scancode)(SDL_SCANCODE_1 + i), (uint8_t)(0x02 + i));
        set(SDL_SCANCODE_0, 0x0B);
        for (int i = 0; i < 10; i++) set((SDL_Scancode)(SDL_SCANCODE_F1 + i), (uint8_t)(0x3B + i));
        set(SDL_SCANCODE_F11, 0x57);
        set(SDL_SCANCODE_F12, 0x58);
        set(SDL_SCANCODE_ESCAPE, 0x01);
        set(SDL_SCANCODE_MINUS, 0x0C);
        set(SDL_SCANCODE_EQUALS, 0x0D);
        set(SDL_SCANCODE_BACKSPACE, 0x0E);
        set(SDL_SCANCODE_TAB, 0x0F);
        set(SDL_SCANCODE_LEFTBRACKET, 0x1A);
        set(SDL_SCANCODE_RIGHTBRACKET, 0x1B);
        set(SDL_SCANCODE_RETURN, 0x1C);
        set(SDL_SCANCODE_LCTRL, 0x1D);
        set(SDL_SCANCODE_SEMICOLON, 0x27);
        set(SDL_SCANCODE_APOSTROPHE, 0x28);
        set(SDL_SCANCODE_GRAVE, 0x29);
        set(SDL_SCANCODE_LSHIFT, 0x2A);
        set(SDL_SCANCODE_BACKSLASH, 0x2B);
        set(SDL_SCANCODE_COMMA, 0x33);
        set(SDL_SCANCODE_PERIOD, 0x34);
        set(SDL_SCANCODE_SLASH, 0x35);
        set(SDL_SCANCODE_RSHIFT, 0x36);
        set(SDL_SCANCODE_KP_MULTIPLY, 0x37);
        set(SDL_SCANCODE_LALT, 0x38);
        set(SDL_SCANCODE_SPACE, 0x39);
        set(SDL_SCANCODE_CAPSLOCK, 0x3A);
        set(SDL_SCANCODE_RCTRL, 0x9D);
        set(SDL_SCANCODE_RALT, 0xB8);
        set(SDL_SCANCODE_HOME, 0xC7);
        set(SDL_SCANCODE_UP, 0xC8);
        set(SDL_SCANCODE_PAGEUP, 0xC9);
        set(SDL_SCANCODE_LEFT, 0xCB);
        set(SDL_SCANCODE_RIGHT, 0xCD);
        set(SDL_SCANCODE_END, 0xCF);
        set(SDL_SCANCODE_DOWN, 0xD0);
        set(SDL_SCANCODE_PAGEDOWN, 0xD1);
        set(SDL_SCANCODE_INSERT, 0xD2);
        set(SDL_SCANCODE_DELETE, 0xD3);
    }
    return s < SDL_SCANCODE_COUNT ? table[s] : 0;
}

Device* dev(Ctx* c) { return g_devices.get(ARG(0)); }

void dev_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    g_devices.add_ref(ARG(0));
    RET_STD(3, DI_OK);
}
void dev_AddRef(Ctx* c) { RET_STD(1, g_devices.add_ref(ARG(0))); }
void dev_Release(Ctx* c) { RET_STD(1, g_devices.release(ARG(0))); }
void dev_GetCapabilities(Ctx* c) {
    uint32_t caps = ARG(1);
    Device* d = dev(c);
    G32(caps + 4) = 0x5;  // DIDC_ATTACHED | DIDC_EMULATED
    G32(caps + 8) = d && d->mouse ? 0x112 : 0x413;
    G32(caps + 12) = d && d->mouse ? 3 : 0;   // axes
    G32(caps + 16) = d && d->mouse ? 8 : 128; // buttons
    G32(caps + 20) = 0;
    RET_STD(2, DI_OK);
}
void dev_EnumObjects(Ctx* c) { RET_STD(4, DI_OK); }
void dev_GetProperty(Ctx* c) { RET_STD(3, DIERR_INVALIDPARAM); }
void dev_SetProperty(Ctx* c) {
    // DIPROP_BUFFERSIZE = 1
    if (ARG(1) == 1) {
        if (Device* d = dev(c)) d->buffer_size = G32(ARG(2) + 16);
    }
    RET_STD(3, DI_OK);
}
void dev_Acquire(Ctx* c) {
    Device* d = dev(c);
    if (d) {
        d->acquired = true;
        if (d->mouse) {
            static int logged = 0;
            if (logged++ < 20) LOG("DirectInput mouse acquired (buffer %u)", d->buffer_size);
            win::mouse_acquired(true, d->exclusive);
        }
        if (d->mouse) win::mouse_buffering(d->buffer_size != 0);
        float dx, dy;
        if (d->mouse) win::mouse_delta(&dx, &dy);  // discard stale motion
    }
    RET_STD(1, DI_OK);
}
void dev_Unacquire(Ctx* c) {
    Device* d = dev(c);
    if (d) {
        d->acquired = false;
        if (d->mouse) {
            static int logged = 0;
            if (logged++ < 20) LOG("DirectInput mouse unacquired");
            win::mouse_acquired(false, d->exclusive);
        }
        if (d->mouse) win::mouse_buffering(false);
    }
    RET_STD(1, DI_OK);
}
void dev_GetDeviceState(Ctx* c) {
    Device* d = dev(c);
    uint32_t size = ARG(1), out = ARG(2);
    if (!d || !d->acquired) RET_STD(3, DIERR_NOTACQUIRED);
    memset(g_mem + out, 0, size);
    if (d->mouse) {
        float dx, dy;
        win::mouse_delta(&dx, &dy);
        G32(out + 0) = (uint32_t)(int32_t)dx;
        G32(out + 4) = (uint32_t)(int32_t)dy;
        G32(out + 8) = 0;
        uint32_t nb = size >= 20 ? 8 : 4;
        for (uint32_t i = 0; i < nb && 12 + i < size; i++) g_mem[out + 12 + i] = win::mouse_button_state((int)i);
    } else {
        int n = 0;
        const bool* ks = SDL_GetKeyboardState(&n);
        for (int s = 0; s < n; s++) {
            if (!ks[s]) continue;
            uint8_t k = dik((SDL_Scancode)s);
            if (k && k < size) g_mem[out + k] = 0x80;
        }
    }
    RET_STD(3, DI_OK);
}
void dev_GetDeviceData(Ctx* c) {
    // (this, cbObjectData, rgdod, pdwInOut, dwFlags). Buffered data exists for the mouse only;
    // the game reads the keyboard through window messages and GetKeyState.
    Device* d = dev(c);
    uint32_t cb = ARG(1), out = ARG(2), inout = ARG(3), flags = ARG(4);
    if (!d || !d->acquired) RET_STD(5, DIERR_NOTACQUIRED);
    if (!inout) RET_STD(5, DIERR_INVALIDPARAM);
    if (!d->mouse) {
        G32(inout) = 0;
        RET_STD(5, DI_OK);
    }
    bool peek = flags & 1;  // DIGDD_PEEK
    uint32_t want = G32(inout);
    if (!out) {  // count (peek) or flush (INFINITE)
        if (!peek) G32(inout) = (uint32_t)win::mouse_events_flush();
        else {
            std::vector<win::MouseEvent> ev;
            win::mouse_events(ev, want, true);
            G32(inout) = (uint32_t)ev.size();
        }
        RET_STD(5, DI_OK);
    }
    std::vector<win::MouseEvent> ev;
    bool ok = win::mouse_events(ev, want, peek);
    for (size_t i = 0; i < ev.size(); i++) {
        uint32_t o = out + (uint32_t)i * cb;
        memset(g_mem + o, 0, cb);
        G32(o + 0) = ev[i].ofs;
        G32(o + 4) = ev[i].data;
        G32(o + 8) = ev[i].time;
        G32(o + 12) = ev[i].seq;
    }
    G32(inout) = (uint32_t)ev.size();
    RET_STD(5, ok ? DI_OK : 1u /* DI_BUFFEROVERFLOW */);
}
void dev_SetDataFormat(Ctx* c) { RET_STD(2, DI_OK); }
void dev_SetEventNotification(Ctx* c) { RET_STD(2, DI_OK); }
void dev_SetCooperativeLevel(Ctx* c) {
    if (Device* d = dev(c)) {
        d->exclusive = (ARG(2) & 1) != 0;
        if (d->mouse) LOG("DirectInput mouse cooperative level %x (%s)", ARG(2), d->exclusive ? "exclusive" : "non-exclusive");
    }
    RET_STD(3, DI_OK);
}
void dev_GetObjectInfo(Ctx* c) { RET_STD(4, DIERR_INVALIDPARAM); }
void dev_GetDeviceInfo(Ctx* c) { RET_STD(2, DIERR_INVALIDPARAM); }
void dev_RunControlPanel(Ctx* c) { RET_STD(3, DI_OK); }
void dev_Initialize(Ctx* c) { RET_STD(4, DI_OK); }
void dev_CreateEffect(Ctx* c) { RET_STD(5, DIERR_INVALIDPARAM); }
void dev_EnumEffects(Ctx* c) { RET_STD(4, DI_OK); }
void dev_GetEffectInfo(Ctx* c) { RET_STD(3, DIERR_INVALIDPARAM); }
void dev_GetForceFeedbackState(Ctx* c) { RET_STD(2, DIERR_INVALIDPARAM); }
void dev_SendForceFeedbackCommand(Ctx* c) { RET_STD(2, DIERR_INVALIDPARAM); }
void dev_EnumCreatedEffectObjects(Ctx* c) { RET_STD(4, DI_OK); }
void dev_Escape(Ctx* c) { RET_STD(2, DIERR_INVALIDPARAM); }
void dev_Poll(Ctx* c) {
    // Like DirectInput: an unacquired device fails, which is what makes the game (re)acquire its
    // mouse; acquired devices that need no polling return DI_NOEFFECT.
    Device* d = dev(c);
    RET_STD(1, d && d->acquired ? 1u /* DI_NOEFFECT */ : DIERR_NOTACQUIRED);
}
void dev_SendDeviceData(Ctx* c) { RET_STD(5, DI_OK); }
void dev_EnumEffectsInFile(Ctx* c) { RET_STD(5, DI_OK); }
void dev_WriteEffectToFile(Ctx* c) { RET_STD(5, DI_OK); }
void dev_BuildActionMap(Ctx* c) { RET_STD(4, DIERR_INVALIDPARAM); }
void dev_SetActionMap(Ctx* c) { RET_STD(4, DIERR_INVALIDPARAM); }
void dev_GetImageInfo(Ctx* c) { RET_STD(2, DIERR_INVALIDPARAM); }

void di_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    RET_STD(3, 0);
}
void di_AddRef(Ctx* c) { RET_STD(1, 2); }
void di_Release(Ctx* c) { RET_STD(1, 1); }
void di_CreateDevice(Ctx* c) {
    // (this, rguid, lplpDirectInputDevice, pUnkOuter)
    uint32_t g = ARG(1);
    auto* d = new Device();
    if (com::guid_eq(g, 0x6F1D2B60)) d->mouse = true;
    else if (!com::guid_eq(g, 0x6F1D2B61)) {
        delete d;
        G32(ARG(2)) = 0;
        RET_STD(4, DIERR_DEVICENOTREG);
    }
    G32(ARG(2)) = g_devices.create(g_device_vt, d);
    LOG("DirectInput CreateDevice(%s)", d->mouse ? "mouse" : "keyboard");
    RET_STD(4, DI_OK);
}
void di_EnumDevices(Ctx* c) { RET_STD(5, DI_OK); }  // no joysticks via DirectInput (pads use XInput)
void di_GetDeviceStatus(Ctx* c) { RET_STD(2, DI_OK); }
void di_RunControlPanel(Ctx* c) { RET_STD(3, DI_OK); }
void di_Initialize(Ctx* c) { RET_STD(3, DI_OK); }
void di_FindDevice(Ctx* c) { RET_STD(4, DIERR_DEVICENOTREG); }
void di_EnumDevicesBySemantics(Ctx* c) { RET_STD(6, DI_OK); }
void di_ConfigureDevices(Ctx* c) { RET_STD(5, DI_OK); }

void init_vtables() {
    if (g_dinput_vt) return;
    g_dinput_vt = com::make_vtable("IDirectInput8W", {
        {"QueryInterface", di_QueryInterface}, {"AddRef", di_AddRef}, {"Release", di_Release},
        {"CreateDevice", di_CreateDevice}, {"EnumDevices", di_EnumDevices}, {"GetDeviceStatus", di_GetDeviceStatus},
        {"RunControlPanel", di_RunControlPanel}, {"Initialize", di_Initialize}, {"FindDevice", di_FindDevice},
        {"EnumDevicesBySemantics", di_EnumDevicesBySemantics}, {"ConfigureDevices", di_ConfigureDevices}});
    g_device_vt = com::make_vtable("IDirectInputDevice8W", {
        {"QueryInterface", dev_QueryInterface}, {"AddRef", dev_AddRef}, {"Release", dev_Release},
        {"GetCapabilities", dev_GetCapabilities}, {"EnumObjects", dev_EnumObjects}, {"GetProperty", dev_GetProperty},
        {"SetProperty", dev_SetProperty}, {"Acquire", dev_Acquire}, {"Unacquire", dev_Unacquire},
        {"GetDeviceState", dev_GetDeviceState}, {"GetDeviceData", dev_GetDeviceData},
        {"SetDataFormat", dev_SetDataFormat}, {"SetEventNotification", dev_SetEventNotification},
        {"SetCooperativeLevel", dev_SetCooperativeLevel}, {"GetObjectInfo", dev_GetObjectInfo},
        {"GetDeviceInfo", dev_GetDeviceInfo}, {"RunControlPanel", dev_RunControlPanel},
        {"Initialize", dev_Initialize}, {"CreateEffect", dev_CreateEffect}, {"EnumEffects", dev_EnumEffects},
        {"GetEffectInfo", dev_GetEffectInfo}, {"GetForceFeedbackState", dev_GetForceFeedbackState},
        {"SendForceFeedbackCommand", dev_SendForceFeedbackCommand},
        {"EnumCreatedEffectObjects", dev_EnumCreatedEffectObjects}, {"Escape", dev_Escape}, {"Poll", dev_Poll},
        {"SendDeviceData", dev_SendDeviceData}, {"EnumEffectsInFile", dev_EnumEffectsInFile},
        {"WriteEffectToFile", dev_WriteEffectToFile}, {"BuildActionMap", dev_BuildActionMap},
        {"SetActionMap", dev_SetActionMap}, {"GetImageInfo", dev_GetImageInfo}});
}

}  // namespace

HLE(dinput8, DirectInput8Create) {
    // (hinst, dwVersion, riidltf, ppvOut, punkOuter)
    init_vtables();
    if (!g_dinput_obj) {
        g_dinput_obj = mem::galloc(16);
        G32(g_dinput_obj) = g_dinput_vt;
        G32(g_dinput_obj + 4) = 1;
    }
    G32(ARG(3)) = g_dinput_obj;
    LOG("DirectInput8Create -> %08x", g_dinput_obj);
    RET_STD(5, 0);
}
