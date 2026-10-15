#include "window.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"

extern bool g_headless;

namespace win {
namespace {

std::mutex g_delta_lock;
float g_dx = 0, g_dy = 0;
bool g_relative = false;
bool g_mouse_acquired = false, g_mouse_exclusive = false, g_cursor_hidden = false;
float g_vx = 0, g_vy = 0;  // virtual cursor (window points) while in relative mode

}  // namespace

void create_native(Window* w) {
    // High pixel density: on Retina screens the Metal drawable gets the panel's real pixels, so the
    // frame is upscaled by MetalFX in present() rather than stretched by the window compositor.
    SDL_WindowFlags flags = SDL_WINDOW_METAL | SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    w->sdl = SDL_CreateWindow(w->title.empty() ? "Deadpool" : w->title.c_str(), w->client_w, w->client_h, flags);
    if (!w->sdl) {
        LOG("SDL_CreateWindow failed: %s", SDL_GetError());
        return;
    }
    w->metal_view = SDL_Metal_CreateView(w->sdl);
    w->metal_layer = SDL_Metal_GetLayer(w->metal_view);
    SDL_GetWindowSize(w->sdl, &w->view_w, &w->view_h);
    SDL_StartTextInput(w->sdl);
}

void destroy_native(Window* w) {
    if (w->metal_view) SDL_Metal_DestroyView(w->metal_view);
    if (w->sdl) SDL_DestroyWindow(w->sdl);
    w->sdl = nullptr;
    w->metal_view = nullptr;
    w->metal_layer = nullptr;
}

void show_native(Window* w, bool show) {
    if (!w->sdl || g_headless) return;
    if (show) {
        SDL_ShowWindow(w->sdl);
        SDL_RaiseWindow(w->sdl);
    } else {
        SDL_HideWindow(w->sdl);
    }
}

void resize_native(Window* w) {
    if (!w->sdl) return;
    if (!(SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_FULLSCREEN)) SDL_SetWindowSize(w->sdl, w->client_w, w->client_h);
    SDL_GetWindowSize(w->sdl, &w->view_w, &w->view_h);
}

void restyle_native(Window* w) { (void)w; }

void set_fullscreen(Window* w, bool fs) {
    if (!w || !w->sdl || g_headless) return;
    SDL_SetWindowFullscreen(w->sdl, fs);
    SDL_SyncWindow(w->sdl);
    SDL_GetWindowSize(w->sdl, &w->view_w, &w->view_h);
}

namespace {
std::mutex g_mev_lock;
std::deque<MouseEvent> g_mev;
bool g_mev_on = false, g_mev_overflow = false;
uint32_t g_mev_seq = 0, g_buttons = 0;
float g_mev_fx = 0, g_mev_fy = 0;  // sub-pixel motion not yet reported
constexpr size_t kMouseQueueMax = 4096;

void queue_mouse(uint32_t ofs, uint32_t data) {
    if (!g_mev_on) return;
    if (g_mev.size() >= kMouseQueueMax) {
        g_mev_overflow = true;
        g_mev.pop_front();
    }
    g_mev.push_back({ofs, data, (uint32_t)SDL_GetTicks(), g_mev_seq++});
}

int dinput_button(uint8_t sdl_button) {
    switch (sdl_button) {
        case SDL_BUTTON_LEFT: return 0;
        case SDL_BUTTON_RIGHT: return 1;
        case SDL_BUTTON_MIDDLE: return 2;
        case SDL_BUTTON_X1: return 3;
        case SDL_BUTTON_X2: return 4;
        default: return -1;
    }
}
}  // namespace

void mouse_buffering(bool on) {
    std::lock_guard<std::mutex> l(g_mev_lock);
    g_mev_on = on;
    g_mev.clear();
    g_mev_overflow = false;
    g_mev_fx = g_mev_fy = 0;
}

bool mouse_events(std::vector<MouseEvent>& out, size_t max, bool peek) {
    std::lock_guard<std::mutex> l(g_mev_lock);
    size_t n = std::min(max, g_mev.size());
    out.assign(g_mev.begin(), g_mev.begin() + (ptrdiff_t)n);
    if (!peek) g_mev.erase(g_mev.begin(), g_mev.begin() + (ptrdiff_t)n);
    bool ok = !g_mev_overflow;
    if (!peek) g_mev_overflow = false;
    return ok;
}

size_t mouse_events_flush() {
    std::lock_guard<std::mutex> l(g_mev_lock);
    size_t n = g_mev.size();
    g_mev.clear();
    g_mev_overflow = false;
    return n;
}

uint8_t mouse_button_state(int b) {
    std::lock_guard<std::mutex> l(g_mev_lock);
    return (g_buttons >> b) & 1 ? 0x80 : 0;
}

void on_sdl_event(const SDL_Event& e) {
    if (e.type == SDL_EVENT_MOUSE_MOTION) {
        if (g_relative) {
            Window* w = main_window();
            float mw = w && w->view_w ? (float)w->view_w - 1 : 1e9f, mh = w && w->view_h ? (float)w->view_h - 1 : 1e9f;
            g_vx = std::clamp(g_vx + e.motion.xrel, 0.0f, mw);
            g_vy = std::clamp(g_vy + e.motion.yrel, 0.0f, mh);
        }
        {
            std::lock_guard<std::mutex> l(g_delta_lock);
            g_dx += e.motion.xrel;
            g_dy += e.motion.yrel;
        }
        std::lock_guard<std::mutex> l(g_mev_lock);
        g_mev_fx += e.motion.xrel;
        g_mev_fy += e.motion.yrel;
        int32_t ix = (int32_t)g_mev_fx, iy = (int32_t)g_mev_fy;
        g_mev_fx -= (float)ix;
        g_mev_fy -= (float)iy;
        if (ix) queue_mouse(0, (uint32_t)ix);
        if (iy) queue_mouse(4, (uint32_t)iy);
    } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        int b = dinput_button(e.button.button);
        if (b >= 0) {
            bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            std::lock_guard<std::mutex> l(g_mev_lock);
            if (down) g_buttons |= 1u << b;
            else g_buttons &= ~(1u << b);
            queue_mouse(12 + (uint32_t)b, down ? 0x80 : 0);
        }
    } else if (e.type == SDL_EVENT_MOUSE_WHEEL) {
        int32_t steps = (int32_t)(e.wheel.y * 120.0f);
        std::lock_guard<std::mutex> l(g_mev_lock);
        if (steps) queue_mouse(8, (uint32_t)steps);
    } else if (e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
        if (Window* w = main_window()) {
            if (w->sdl && SDL_GetWindowID(w->sdl) == e.window.windowID) SDL_GetWindowSize(w->sdl, &w->view_w, &w->view_h);
        }
    }
}

bool g_native_res = false;  // report the desktop in pixels, so the game renders at full Retina resolution

void desktop_size(int* w, int* h) {
    const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    float f = g_native_res && m && m->pixel_density > 0 ? m->pixel_density : 1.0f;
    *w = m ? (int)std::lround(m->w * f) : 1920;
    *h = m ? (int)std::lround(m->h * f) : 1080;
}

float display_density() {
    if (g_native_res) return 1.0f;  // desktop_size is already in pixels
    const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    return m && m->pixel_density > 0 ? m->pixel_density : 1.0f;
}

void cursor_pos(int32_t* x, int32_t* y) {
    float fx = 0, fy = 0;
    Window* w = main_window();
    if (w && w->sdl) {
        if (g_relative) {
            fx = g_vx;
            fy = g_vy;
        } else {
            SDL_GetMouseState(&fx, &fy);
        }
        float sx = (float)w->client_w / (float)(w->view_w ? w->view_w : 1);
        float sy = (float)w->client_h / (float)(w->view_h ? w->view_h : 1);
        *x = w->x + (int32_t)(fx * sx);
        *y = w->y + (int32_t)(fy * sy);
        return;
    }
    SDL_GetGlobalMouseState(&fx, &fy);
    *x = (int32_t)fx;
    *y = (int32_t)fy;
}

void set_cursor_pos(int32_t x, int32_t y) {
    Window* w = main_window();
    if (!w || !w->sdl) return;
    float sx = (float)w->view_w / (float)(w->client_w ? w->client_w : 1);
    float sy = (float)w->view_h / (float)(w->client_h ? w->client_h : 1);
    float px = (float)(x - w->x) * sx, py = (float)(y - w->y) * sy;
    if (g_relative) {  // the real cursor is parked; move the virtual one
        g_vx = px;
        g_vy = py;
        return;
    }
    SDL_WarpMouseInWindow(w->sdl, px, py);
}

namespace {
void update_relative() {
    bool want = g_mouse_acquired && (g_mouse_exclusive || g_cursor_hidden);
    if (want == g_relative) return;
    Window* w = main_window();
    if (!w || !w->sdl) return;
    if (want) {
        SDL_GetMouseState(&g_vx, &g_vy);
    }
    g_relative = want;
    bool ok = SDL_SetWindowRelativeMouseMode(w->sdl, want);
    if (!want) SDL_WarpMouseInWindow(w->sdl, g_vx, g_vy);  // put the real cursor where the game thinks it is
    LOG("mouse: relative mode %s (acquired %d, exclusive %d, cursor hidden %d)%s", want ? "on" : "off",
        g_mouse_acquired, g_mouse_exclusive, g_cursor_hidden, ok ? "" : " - SDL refused");
}
}  // namespace

void refresh_mouse_mode() { update_relative(); }

void mouse_acquired(bool acquired, bool exclusive) {
    g_mouse_acquired = acquired;
    g_mouse_exclusive = exclusive;
    update_relative();
}

void pointer_pos(const SDL_Event& e, float* x, float* y) {
    if (g_relative) {
        *x = g_vx;
        *y = g_vy;
    } else if (e.type == SDL_EVENT_MOUSE_MOTION) {
        *x = e.motion.x;
        *y = e.motion.y;
    } else {
        *x = e.button.x;
        *y = e.button.y;
    }
}

void show_cursor(bool show) {
    if (show) SDL_ShowCursor();
    else SDL_HideCursor();
    if (g_cursor_hidden == show) LOG("mouse: cursor %s", show ? "shown" : "hidden");
    g_cursor_hidden = !show;
    update_relative();
}

void clip_cursor(bool clip) {
    Window* w = main_window();
    if (w && w->sdl) SDL_SetWindowMouseGrab(w->sdl, clip);
}

void set_relative_mouse(bool on) {  // explicit request (kept for callers outside DirectInput)
    Window* w = main_window();
    if (!w || !w->sdl || on == g_relative) return;
    g_relative = on;
    SDL_SetWindowRelativeMouseMode(w->sdl, on);
}

namespace {
struct ScriptEvent {
    uint64_t frame;
    std::string action, arg;
};
std::vector<ScriptEvent> g_script;
size_t g_script_pos = 0;
std::vector<std::pair<uint64_t, SDL_Scancode>> g_releases;

void push_key(SDL_Scancode sc, bool down) {
    Window* w = main_window();
    SDL_Event e = {};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.windowID = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
    e.key.scancode = sc;
    e.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
    e.key.down = down;
    SDL_PushEvent(&e);
}
std::vector<std::pair<uint64_t, uint8_t>> g_button_releases;

void push_button(uint8_t button, bool down) {
    Window* w = main_window();
    SDL_Event e = {};
    e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    e.button.windowID = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
    e.button.button = button;
    e.button.down = down;
    e.button.clicks = 1;
    e.button.x = w ? (float)w->client_w / 2 : 0;
    e.button.y = w ? (float)w->client_h / 2 : 0;
    SDL_PushEvent(&e);
}
}  // namespace

void set_script(const std::string& script) {
    size_t start = 0;
    while (start < script.size()) {
        size_t end = script.find(',', start);
        if (end == std::string::npos) end = script.size();
        std::string item = script.substr(start, end - start);
        size_t c1 = item.find(':');
        if (c1 != std::string::npos) {
            ScriptEvent ev;
            ev.frame = strtoull(item.substr(0, c1).c_str(), nullptr, 10);
            size_t c2 = item.find(':', c1 + 1);
            ev.action = item.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
            if (c2 != std::string::npos) ev.arg = item.substr(c2 + 1);
            g_script.push_back(ev);
        }
        start = end + 1;
    }
    LOG("input script: %zu events", g_script.size());
}

void script_tick(uint64_t frame) {
    for (auto it = g_button_releases.begin(); it != g_button_releases.end();) {
        if (it->first <= frame) {
            push_button(it->second, false);
            it = g_button_releases.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_releases.begin(); it != g_releases.end();) {
        if (it->first <= frame) {
            push_key(it->second, false);
            it = g_releases.erase(it);
        } else {
            ++it;
        }
    }
    while (g_script_pos < g_script.size() && g_script[g_script_pos].frame <= frame) {
        const ScriptEvent& ev = g_script[g_script_pos++];
        if (ev.action == "key") {
            SDL_Scancode sc = SDL_GetScancodeFromName(ev.arg.c_str());
            if (sc == SDL_SCANCODE_UNKNOWN) {
                LOG("input script: unknown key %s", ev.arg.c_str());
                continue;
            }
            LOG("input script: frame %llu key %s", (unsigned long long)frame, ev.arg.c_str());
            push_key(sc, true);
            g_releases.push_back({frame + 6, sc});
        } else if (ev.action == "hold") {  // hold:KEY:frames
            size_t c = ev.arg.find(':');
            std::string name = ev.arg.substr(0, c);
            uint64_t n = c == std::string::npos ? 30 : strtoull(ev.arg.c_str() + c + 1, nullptr, 10);
            SDL_Scancode sc = SDL_GetScancodeFromName(name.c_str());
            if (sc == SDL_SCANCODE_UNKNOWN) {
                LOG("input script: unknown key %s", name.c_str());
                continue;
            }
            LOG("input script: frame %llu hold %s for %llu frames", (unsigned long long)frame, name.c_str(),
                (unsigned long long)n);
            push_key(sc, true);
            g_releases.push_back({frame + n, sc});
        } else if (ev.action == "click") {  // click:left|right|middle[:frames]
            size_t c = ev.arg.find(':');
            std::string which = ev.arg.substr(0, c);
            uint64_t n = c == std::string::npos ? 6 : strtoull(ev.arg.c_str() + c + 1, nullptr, 10);
            uint8_t b = which == "right" ? SDL_BUTTON_RIGHT : which == "middle" ? SDL_BUTTON_MIDDLE : SDL_BUTTON_LEFT;
            LOG("input script: frame %llu click %s", (unsigned long long)frame, which.c_str());
            push_button(b, true);
            g_button_releases.push_back({frame + n, b});
        } else if (ev.action == "mouse") {  // mouse:dx:dy (relative motion)
            float dx = 0, dy = 0;
            sscanf(ev.arg.c_str(), "%f:%f", &dx, &dy);
            LOG("input script: frame %llu mouse %+.0f %+.0f", (unsigned long long)frame, dx, dy);
            Window* w = main_window();
            SDL_Event e = {};
            e.type = SDL_EVENT_MOUSE_MOTION;
            e.motion.windowID = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
            e.motion.xrel = dx;
            e.motion.yrel = dy;
            SDL_PushEvent(&e);
        } else if (ev.action == "quit") {  // like Cmd-Q
            LOG("input script: frame %llu quit", (unsigned long long)frame);
            SDL_Event e = {};
            e.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&e);
        } else if (ev.action == "focus") {
            Window* w = main_window();
            SDL_Event e = {};
            e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
            e.window.windowID = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
            SDL_PushEvent(&e);
        }
    }
}

void mouse_delta(float* dx, float* dy) {
    std::lock_guard<std::mutex> l(g_delta_lock);
    *dx = g_dx;
    *dy = g_dy;
    g_dx = g_dy = 0;
}

}  // namespace win
