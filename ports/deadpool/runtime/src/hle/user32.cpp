// user32: windows and the message queue on top of SDL3.
#include <unistd.h>
#include <SDL3/SDL.h>
#include <string.h>

#include <deque>
#include <map>
#include <mutex>
#include <string>

#include "hle.h"
#include "kobj.h"
#include "window.h"

void d3d_shutdown_flush();  // d3d9/shader_cache.mm

namespace {

struct WndClass {
    std::string name;
    uint32_t wndproc = 0, style = 0, extra = 0, hinst = 0, cursor = 0;
};

struct Msg {
    uint32_t hwnd, msg, wparam, lparam, time, x, y;
    uint32_t tid;  // receiving thread (Windows message queues are per thread)
};

std::recursive_mutex g_lock;
std::map<std::string, WndClass> g_classes;  // lower-case name
uint32_t g_next_atom = 0xC000;
std::map<uint32_t, win::Window*> g_windows;
uint32_t g_next_hwnd = 0x00010010;
std::deque<Msg> g_queue;
uint32_t g_focus = 0, g_active = 0, g_capture = 0;
std::unordered_map<uint32_t, uint32_t> g_quit;  // thread -> PostQuitMessage exit code
uint8_t g_keys[256];  // bit 7 = down, bit 0 = toggled
int g_cursor_count = 0;
bool g_sdl_ready = false;

std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

uint32_t now_ms() { return (uint32_t)SDL_GetTicks(); }

void ensure_sdl() {
    if (g_sdl_ready) return;
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) {
        LOG("SDL_Init failed: %s", SDL_GetError());
    }
    g_sdl_ready = true;
}

uint32_t current_tid() {
    Thread* t = threads::current();
    return t ? t->tid : 0;
}

// Queue a message for a thread. Window messages go to the window's creating thread; hwnd 0 means
// the calling thread (PostMessage(NULL, ...)) unless a thread is given (PostThreadMessage).
void post_to(uint32_t tid, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    float mx = 0, my = 0;
    SDL_GetGlobalMouseState(&mx, &my);
    g_queue.push_back({hwnd, msg, w, l, now_ms(), (uint32_t)(int32_t)mx, (uint32_t)(int32_t)my, tid});
}

void post(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    uint32_t tid = 0;
    if (hwnd) {
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) tid = it->second->owner_tid;
        if (!tid && threads::main_thread()) tid = threads::main_thread()->tid;
    } else {
        tid = current_tid();
    }
    post_to(tid, hwnd, msg, w, l);
}

// SDL scancode -> Windows virtual key.
uint32_t vk_from_scancode(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 'A' + (sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (sc - SDL_SCANCODE_1);
    if (sc == SDL_SCANCODE_0) return '0';
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 0x70 + (sc - SDL_SCANCODE_F1);
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return 0x61 + (sc - SDL_SCANCODE_KP_1);
    switch (sc) {
        case SDL_SCANCODE_RETURN: return 0x0D;
        case SDL_SCANCODE_ESCAPE: return 0x1B;
        case SDL_SCANCODE_BACKSPACE: return 0x08;
        case SDL_SCANCODE_TAB: return 0x09;
        case SDL_SCANCODE_SPACE: return 0x20;
        case SDL_SCANCODE_MINUS: return 0xBD;
        case SDL_SCANCODE_EQUALS: return 0xBB;
        case SDL_SCANCODE_LEFTBRACKET: return 0xDB;
        case SDL_SCANCODE_RIGHTBRACKET: return 0xDD;
        case SDL_SCANCODE_BACKSLASH: return 0xDC;
        case SDL_SCANCODE_SEMICOLON: return 0xBA;
        case SDL_SCANCODE_APOSTROPHE: return 0xDE;
        case SDL_SCANCODE_GRAVE: return 0xC0;
        case SDL_SCANCODE_COMMA: return 0xBC;
        case SDL_SCANCODE_PERIOD: return 0xBE;
        case SDL_SCANCODE_SLASH: return 0xBF;
        case SDL_SCANCODE_CAPSLOCK: return 0x14;
        case SDL_SCANCODE_PRINTSCREEN: return 0x2C;
        case SDL_SCANCODE_SCROLLLOCK: return 0x91;
        case SDL_SCANCODE_PAUSE: return 0x13;
        case SDL_SCANCODE_INSERT: return 0x2D;
        case SDL_SCANCODE_HOME: return 0x24;
        case SDL_SCANCODE_PAGEUP: return 0x21;
        case SDL_SCANCODE_DELETE: return 0x2E;
        case SDL_SCANCODE_END: return 0x23;
        case SDL_SCANCODE_PAGEDOWN: return 0x22;
        case SDL_SCANCODE_RIGHT: return 0x27;
        case SDL_SCANCODE_LEFT: return 0x25;
        case SDL_SCANCODE_DOWN: return 0x28;
        case SDL_SCANCODE_UP: return 0x26;
        case SDL_SCANCODE_NUMLOCKCLEAR: return 0x90;
        case SDL_SCANCODE_KP_DIVIDE: return 0x6F;
        case SDL_SCANCODE_KP_MULTIPLY: return 0x6A;
        case SDL_SCANCODE_KP_MINUS: return 0x6D;
        case SDL_SCANCODE_KP_PLUS: return 0x6B;
        case SDL_SCANCODE_KP_ENTER: return 0x0D;
        case SDL_SCANCODE_KP_0: return 0x60;
        case SDL_SCANCODE_KP_PERIOD: return 0x6E;
        case SDL_SCANCODE_LCTRL: return 0xA2;
        case SDL_SCANCODE_LSHIFT: return 0xA0;
        case SDL_SCANCODE_LALT: return 0xA4;
        case SDL_SCANCODE_RCTRL: return 0xA3;
        case SDL_SCANCODE_RSHIFT: return 0xA1;
        case SDL_SCANCODE_RALT: return 0xA5;
        case SDL_SCANCODE_LGUI: return 0x5B;
        case SDL_SCANCODE_RGUI: return 0x5C;
        default: return 0;
    }
}

uint32_t generic_vk(uint32_t vk) {
    if (vk == 0xA0 || vk == 0xA1) return 0x10;  // VK_SHIFT
    if (vk == 0xA2 || vk == 0xA3) return 0x11;  // VK_CONTROL
    if (vk == 0xA4 || vk == 0xA5) return 0x12;  // VK_MENU
    return vk;
}

win::Window* by_sdl(SDL_WindowID id) {
    for (auto& kv : g_windows)
        if (kv.second->sdl && SDL_GetWindowID(kv.second->sdl) == id) return kv.second;
    return nullptr;
}

uint32_t mouse_lparam(win::Window* w, float x, float y) {
    float sx = w ? (float)w->client_w / std::max(1, w->view_w) : 1.0f;
    float sy = w ? (float)w->client_h / std::max(1, w->view_h) : 1.0f;
    int32_t ix = (int32_t)(x * sx), iy = (int32_t)(y * sy);
    return ((uint32_t)(uint16_t)iy << 16) | (uint16_t)ix;
}

uint32_t mk_buttons() {
    SDL_MouseButtonFlags b = SDL_GetMouseState(nullptr, nullptr);
    uint32_t r = 0;
    if (b & SDL_BUTTON_LMASK) r |= 1;
    if (b & SDL_BUTTON_RMASK) r |= 2;
    if (b & SDL_BUTTON_MMASK) r |= 0x10;
    if (g_keys[0x10] & 0x80) r |= 4;
    if (g_keys[0x11] & 0x80) r |= 8;
    return r;
}

// Translate pending SDL events into Win32 messages. Main thread only.
void pump() {
    if (g_hitch_ms) {  // the game loop pumps messages every iteration: report long gaps
        static uint64_t last = 0;
        uint64_t now = hitch_now_ns();
        double ms = last ? (double)(now - last) / 1e6 : 0;
        if (ms >= g_hitch_ms) LOG("hitch: game thread went %.0f ms between message pumps", ms);
        last = now;
    }
    ensure_sdl();
    win::refresh_mouse_mode();  // the game may hide the cursor / acquire the mouse before its window exists
    SDL_Event e;
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    while (SDL_PollEvent(&e)) {
        win::on_sdl_event(e);
        switch (e.type) {
            case SDL_EVENT_QUIT: {  // Cmd-Q
                // Closing the fullscreen viewport with WM_CLOSE makes the game tick once more with a
                // torn-down viewport and crash. Quit right away instead (like killing the process on
                // Windows; the game saves at checkpoints by itself).
                LOG("Cmd-Q: quitting");
                d3d_shutdown_flush();
                fflush(nullptr);
                _exit(0);
            }
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (auto* w = by_sdl(e.window.windowID)) post(w->hwnd, 0x0010, 0, 0);
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                if (auto* w = by_sdl(e.window.windowID)) {
                    g_focus = g_active = w->hwnd;
                    post(w->hwnd, 0x0006, 1, 0);  // WM_ACTIVATE WA_ACTIVE
                    post(w->hwnd, 0x001C, 1, 0);  // WM_ACTIVATEAPP
                    post(w->hwnd, 0x0007, 0, 0);  // WM_SETFOCUS
                }
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                if (auto* w = by_sdl(e.window.windowID)) {
                    post(w->hwnd, 0x0006, 0, 0);
                    post(w->hwnd, 0x001C, 0, 0);
                    post(w->hwnd, 0x0008, 0, 0);  // WM_KILLFOCUS
                    memset(g_keys, 0, sizeof g_keys);
                }
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: {
                uint32_t vk = vk_from_scancode(e.key.scancode);
                if (!vk) break;
                bool down = e.type == SDL_EVENT_KEY_DOWN;
                uint32_t g = generic_vk(vk);
                uint32_t sc = (uint32_t)e.key.scancode & 0xFF;
                uint32_t lp = 1 | (sc << 16);
                if (!down) lp |= 0xC0000000u;
                else if (e.key.repeat) lp |= 0x40000000u;
                if (down) {
                    if (!(g_keys[vk] & 0x80)) g_keys[vk] ^= 1;
                    g_keys[vk] |= 0x80;
                    g_keys[g] |= 0x80;
                } else {
                    g_keys[vk] &= ~0x80;
                    g_keys[g] &= ~0x80;
                }
                bool alt = (g_keys[0x12] & 0x80) != 0;
                uint32_t msg = down ? (alt || g == 0x12 ? 0x0104 : 0x0100) : (alt || g == 0x12 ? 0x0105 : 0x0101);
                if (auto* w = by_sdl(e.key.windowID)) post(w->hwnd, msg, g, lp);
                break;
            }
            case SDL_EVENT_TEXT_INPUT: {
                if (auto* w = by_sdl(e.text.windowID)) {
                    std::string s = e.text.text;
                    for (size_t i = 0; i < s.size();) {
                        unsigned char c0 = (unsigned char)s[i];
                        uint32_t cp = c0;
                        int n = 1;
                        if (c0 >= 0xF0) { cp = c0 & 7; n = 4; }
                        else if (c0 >= 0xE0) { cp = c0 & 0xF; n = 3; }
                        else if (c0 >= 0xC0) { cp = c0 & 0x1F; n = 2; }
                        for (int k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | (s[i + k] & 0x3F);
                        i += n;
                        if (cp < 0x10000) post(w->hwnd, 0x0102, cp, 1);  // WM_CHAR
                    }
                }
                break;
            }
            case SDL_EVENT_MOUSE_MOTION:
                if (auto* w = by_sdl(e.motion.windowID)) {
                    float px, py;
                    win::pointer_pos(e, &px, &py);
                    post(w->hwnd, 0x0200, mk_buttons(), mouse_lparam(w, px, py));
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                auto* w = by_sdl(e.button.windowID);
                if (!w) break;
                bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                uint32_t msg = 0;
                if (e.button.button == SDL_BUTTON_LEFT) { msg = down ? 0x0201 : 0x0202; g_keys[1] = down ? 0x80 : 0; }
                else if (e.button.button == SDL_BUTTON_RIGHT) { msg = down ? 0x0204 : 0x0205; g_keys[2] = down ? 0x80 : 0; }
                else if (e.button.button == SDL_BUTTON_MIDDLE) { msg = down ? 0x0207 : 0x0208; g_keys[4] = down ? 0x80 : 0; }
                float px, py;
                win::pointer_pos(e, &px, &py);
                if (msg) post(w->hwnd, msg, mk_buttons(), mouse_lparam(w, px, py));
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL:
                if (auto* w = by_sdl(e.wheel.windowID)) {
                    int32_t delta = (int32_t)(e.wheel.y * 120);
                    post(w->hwnd, 0x020A, ((uint32_t)(uint16_t)delta << 16) | mk_buttons(), 0);
                }
                break;
            default:
                break;
        }
    }
}

uint32_t call_wndproc(Ctx* c, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    uint32_t proc;
    {
        std::lock_guard<std::recursive_mutex> lk(g_lock);
        auto it = g_windows.find(hwnd);
        if (it == g_windows.end()) return 0;
        proc = it->second->wndproc;
    }
    if (!proc) return 0;
    if (dispatch::thunk_name(proc)) {
        // A host default procedure (DefWindowProc registered as the class proc).
        return call_guest(c, proc, {hwnd, msg, w, l}, CallConv::Stdcall);
    }
    return call_guest(c, proc, {hwnd, msg, w, l}, CallConv::Stdcall);
}

uint32_t def_window_proc(Ctx* c, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    switch (msg) {
        case 0x0081: return 1;  // WM_NCCREATE
        case 0x0010:            // WM_CLOSE
            post(hwnd, 0x0002, 0, 0);  // WM_DESTROY
            return 0;
        case 0x0024:  // WM_GETMINMAXINFO
            return 0;
        case 0x0084: return 1;  // WM_NCHITTEST -> HTCLIENT
        case 0x0020: return 0;  // WM_SETCURSOR
        default: return 0;
    }
}

uint32_t create_window(Ctx* c, uint32_t ex_style, const std::string& cls_name, const std::string& title,
                       uint32_t style, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t parent,
                       uint32_t param) {
    ensure_sdl();
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    WndClass cls;
    std::string key = lower(cls_name);
    auto it = g_classes.find(key);
    if (it != g_classes.end()) cls = it->second;
    else LOG("CreateWindow: unknown class %s", cls_name.c_str());
    auto* wnd = new win::Window();
    wnd->owner_tid = current_tid();
    wnd->hwnd = g_next_hwnd;
    g_next_hwnd += 0x10;
    wnd->wndproc = cls.wndproc;
    wnd->style = style;
    wnd->ex_style = ex_style;
    wnd->parent = parent;
    wnd->title = title;
    wnd->extra.resize(cls.extra);
    if (w <= 0 || (uint32_t)w == 0x80000000u) w = 1280;
    if (h <= 0 || (uint32_t)h == 0x80000000u) h = 720;
    if ((uint32_t)x == 0x80000000u) x = 0;
    if ((uint32_t)y == 0x80000000u) y = 0;
    wnd->x = x;
    wnd->y = y;
    wnd->client_w = w;
    wnd->client_h = h;
    g_windows[wnd->hwnd] = wnd;
    LOG("CreateWindowEx(class=%s, title=%s, style=%08x, %dx%d at %d,%d) -> %08x", cls_name.c_str(), title.c_str(),
        style, w, h, x, y, wnd->hwnd);
    if (!parent) win::create_native(wnd);

    // CREATESTRUCTW for WM_NCCREATE / WM_CREATE
    uint32_t cs = mem::galloc(48);
    G32(cs + 0) = param;
    G32(cs + 4) = cls.hinst;
    G32(cs + 8) = 0;
    G32(cs + 12) = parent;
    G32(cs + 16) = (uint32_t)h;
    G32(cs + 20) = (uint32_t)w;
    G32(cs + 24) = (uint32_t)y;
    G32(cs + 28) = (uint32_t)x;
    G32(cs + 32) = style;
    G32(cs + 36) = 0;
    G32(cs + 40) = 0;
    G32(cs + 44) = ex_style;
    if (!call_wndproc(c, wnd->hwnd, 0x0081, 0, cs)) LOG("WM_NCCREATE returned FALSE (ignored)");
    call_wndproc(c, wnd->hwnd, 0x0001, 0, cs);  // WM_CREATE
    call_wndproc(c, wnd->hwnd, 0x0005, 0, ((uint32_t)h << 16) | (uint32_t)w);  // WM_SIZE
    mem::gfree(cs);
    return wnd->hwnd;
}

uint32_t register_class(uint32_t wc, bool wide, bool ex) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    WndClass cls;
    uint32_t o = ex ? 4 : 0;  // WNDCLASSEX has cbSize first
    cls.style = G32(wc + o + 0);
    cls.wndproc = G32(wc + o + 4);
    cls.extra = G32(wc + o + 12);
    cls.hinst = G32(wc + o + 16);
    cls.cursor = G32(wc + o + 24);
    uint32_t name = G32(wc + o + 36);
    if (name < 0x10000) cls.name = "#" + std::to_string(name);
    else cls.name = wide ? GWSTR(name) : GSTR(name);
    g_classes[lower(cls.name)] = cls;
    LOG("RegisterClass(%s) wndproc=%08x", cls.name.c_str(), cls.wndproc);
    return g_next_atom++;
}

std::string class_name_arg(uint32_t a, bool wide) {
    if (a < 0x10000) {
        for (auto& kv : g_classes) (void)kv;
        return "#" + std::to_string(a);
    }
    return wide ? GWSTR(a) : GSTR(a);
}

void write_msg(uint32_t out, const Msg& m) {
    G32(out + 0) = m.hwnd;
    G32(out + 4) = m.msg;
    G32(out + 8) = m.wparam;
    G32(out + 12) = m.lparam;
    G32(out + 16) = m.time;
    G32(out + 20) = m.x;
    G32(out + 24) = m.y;
}

bool take_msg(uint32_t out, uint32_t hwnd, uint32_t lo, uint32_t hi, bool remove) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    uint32_t tid = current_tid();
    for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
        if (it->tid != tid) continue;
        if (hwnd && it->hwnd != hwnd) continue;
        if ((lo || hi) && (it->msg < lo || it->msg > hi)) continue;
        write_msg(out, *it);
        if (remove) g_queue.erase(it);
        return true;
    }
    auto q = g_quit.find(tid);
    if (q != g_quit.end()) {
        write_msg(out, {0, 0x0012, q->second, 0, now_ms(), 0, 0, tid});
        if (remove) g_quit.erase(q);
        return true;
    }
    return false;
}

win::Window* get(uint32_t hwnd) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    auto it = g_windows.find(hwnd);
    return it == g_windows.end() ? nullptr : it->second;
}

void put_rect(uint32_t r, int32_t l, int32_t t, int32_t rr, int32_t b) {
    G32(r + 0) = (uint32_t)l;
    G32(r + 4) = (uint32_t)t;
    G32(r + 8) = (uint32_t)rr;
    G32(r + 12) = (uint32_t)b;
}

}  // namespace

namespace win {
Window* window(uint32_t hwnd) { return get(hwnd); }
Window* main_window() {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    for (auto& kv : g_windows)
        if (kv.second->sdl) return kv.second;
    return nullptr;
}
void pump_events() { pump(); }
uint8_t key_state(uint32_t vk) { return g_keys[vk & 0xFF]; }
}  // namespace win

// ---- classes and windows --------------------------------------------------------------------
HLE(user32, RegisterClassExW) { RET_STD(1, register_class(ARG(0), true, true)); }
HLE(user32, RegisterClassExA) { RET_STD(1, register_class(ARG(0), false, true)); }
HLE(user32, RegisterClassA) { RET_STD(1, register_class(ARG(0), false, false)); }
HLE(user32, UnregisterClassA) { RET_STD(2, 1); }
HLE(user32, CreateWindowExW) {
    RET_STD(12, create_window(c, ARG(0), class_name_arg(ARG(1), true), GWSTR(ARG(2)), ARG(3), (int32_t)ARG(4),
                              (int32_t)ARG(5), (int32_t)ARG(6), (int32_t)ARG(7), ARG(8), ARG(11)));
}
HLE(user32, CreateWindowExA) {
    RET_STD(12, create_window(c, ARG(0), class_name_arg(ARG(1), false), GSTR(ARG(2)), ARG(3), (int32_t)ARG(4),
                              (int32_t)ARG(5), (int32_t)ARG(6), (int32_t)ARG(7), ARG(8), ARG(11)));
}
HLE(user32, DestroyWindow) {
    uint32_t hwnd = ARG(0);
    call_wndproc(c, hwnd, 0x0002, 0, 0);  // WM_DESTROY
    {
        std::lock_guard<std::recursive_mutex> lk(g_lock);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) {
            win::destroy_native(it->second);
            delete it->second;
            g_windows.erase(it);
        }
    }
    RET_STD(1, 1);
}
HLE(user32, DefWindowProcW) { RET_STD(4, def_window_proc(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
HLE(user32, DefWindowProcA) { RET_STD(4, def_window_proc(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
HLE(user32, ShowWindow) {
    if (auto* w = get(ARG(0))) {
        bool show = ARG(1) != 0;
        w->visible = show;
        win::show_native(w, show);
    }
    RET_STD(2, 1);
}
HLE(user32, UpdateWindow) { RET_STD(1, 1); }
HLE(user32, InvalidateRect) { RET_STD(3, 1); }
HLE(user32, IsIconic) { RET_STD(1, 0); }
HLE(user32, IsWindowVisible) {
    auto* w = get(ARG(0));
    RET_STD(1, w && w->visible ? 1 : 0);
}
HLE(user32, SetWindowTextW) {
    if (auto* w = get(ARG(0))) {
        w->title = GWSTR(ARG(1));
        if (w->sdl) SDL_SetWindowTitle(w->sdl, w->title.c_str());
    }
    RET_STD(2, 1);
}
HLE(user32, SetWindowTextA) {
    if (auto* w = get(ARG(0))) {
        w->title = GSTR(ARG(1));
        if (w->sdl) SDL_SetWindowTitle(w->sdl, w->title.c_str());
    }
    RET_STD(2, 1);
}
HLE(user32, SetWindowPos) {
    // (hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags)
    if (auto* w = get(ARG(0))) {
        uint32_t flags = ARG(6);
        if (!(flags & 0x2)) {  // !SWP_NOMOVE
            w->x = (int32_t)ARG(2);
            w->y = (int32_t)ARG(3);
        }
        if (!(flags & 0x1) && (int32_t)ARG(4) > 0 && (int32_t)ARG(5) > 0) {  // !SWP_NOSIZE
            w->client_w = (int32_t)ARG(4);
            w->client_h = (int32_t)ARG(5);
            win::resize_native(w);
            post(w->hwnd, 0x0005, 0, ((uint32_t)w->client_h << 16) | (uint32_t)w->client_w);
        }
        if (flags & 0x40) {
            w->visible = true;
            win::show_native(w, true);
        }
    }
    RET_STD(7, 1);
}
static void client_rect(uint32_t hwnd, uint32_t r) {
    auto* w = get(hwnd);
    put_rect(r, 0, 0, w ? w->client_w : 1280, w ? w->client_h : 720);
}
HLE(user32, GetClientRect) {
    client_rect(ARG(0), ARG(1));
    RET_STD(2, 1);
}
HLE(user32, GetWindowRect) {
    auto* w = get(ARG(0));
    if (ARG(0) == 0x10000 || !w) {  // desktop
        int dw, dh;
        win::desktop_size(&dw, &dh);
        put_rect(ARG(1), 0, 0, dw, dh);
    } else {
        put_rect(ARG(1), w->x, w->y, w->x + w->client_w, w->y + w->client_h);
    }
    RET_STD(2, 1);
}
HLE(user32, AdjustWindowRect) { RET_STD(3, 1); }  // windows have no decorations in client terms
HLE(user32, ClientToScreen) {
    if (auto* w = get(ARG(0))) {
        G32(ARG(1)) += (uint32_t)w->x;
        G32(ARG(1) + 4) += (uint32_t)w->y;
    }
    RET_STD(2, 1);
}
HLE(user32, ScreenToClient) {
    if (auto* w = get(ARG(0))) {
        G32(ARG(1)) -= (uint32_t)w->x;
        G32(ARG(1) + 4) -= (uint32_t)w->y;
    }
    RET_STD(2, 1);
}
HLE(user32, MapWindowPoints) {
    // (hWndFrom, hWndTo, lpPoints, cPoints)
    int32_t dx = 0, dy = 0;
    if (auto* f = get(ARG(0))) { dx += f->x; dy += f->y; }
    if (auto* t = get(ARG(1))) { dx -= t->x; dy -= t->y; }
    for (uint32_t i = 0; i < ARG(3); i++) {
        G32(ARG(2) + 8 * i) += (uint32_t)dx;
        G32(ARG(2) + 8 * i + 4) += (uint32_t)dy;
    }
    RET_STD(4, ((uint32_t)(uint16_t)dy << 16) | (uint16_t)dx);
}
HLE(user32, GetWindowPlacement) {
    uint32_t p = ARG(1);
    auto* w = get(ARG(0));
    G32(p + 4) = 0;
    G32(p + 8) = 1;  // SW_SHOWNORMAL
    if (w) put_rect(p + 28, w->x, w->y, w->x + w->client_w, w->y + w->client_h);
    RET_STD(2, 1);
}
HLE(user32, SetWindowPlacement) { RET_STD(2, 1); }
static uint32_t window_long(uint32_t hwnd, int32_t idx) {
    auto* w = get(hwnd);
    if (!w) return 0;
    switch (idx) {
        case -4: return w->wndproc;
        case -16: return w->style;
        case -20: return w->ex_style;
        case -21: return w->userdata;
        case -8: return 0x00400000;  // GWL_HINSTANCE
        default:
            if (idx >= 0 && (size_t)idx + 4 <= w->extra.size()) {
                uint32_t v;
                memcpy(&v, &w->extra[(size_t)idx], 4);
                return v;
            }
            return 0;
    }
}
static uint32_t set_window_long(uint32_t hwnd, int32_t idx, uint32_t v) {
    auto* w = get(hwnd);
    if (!w) return 0;
    uint32_t old = window_long(hwnd, idx);
    switch (idx) {
        case -4: w->wndproc = v; break;
        case -16: w->style = v; win::restyle_native(w); break;
        case -20: w->ex_style = v; break;
        case -21: w->userdata = v; break;
        default:
            if (idx >= 0 && (size_t)idx + 4 <= w->extra.size()) memcpy(&w->extra[(size_t)idx], &v, 4);
    }
    return old;
}
HLE(user32, GetWindowLongW) { RET_STD(2, window_long(ARG(0), (int32_t)ARG(1))); }
HLE(user32, GetWindowLongA) { RET_STD(2, window_long(ARG(0), (int32_t)ARG(1))); }
HLE(user32, SetWindowLongW) { RET_STD(3, set_window_long(ARG(0), (int32_t)ARG(1), ARG(2))); }
HLE(user32, SetWindowLongA) { RET_STD(3, set_window_long(ARG(0), (int32_t)ARG(1), ARG(2))); }
HLE(user32, GetClassLongA) { RET_STD(2, 0); }
HLE(user32, GetWindowThreadProcessId) {
    if (ARG(1)) G32(ARG(1)) = 0x1234;
    RET_STD(2, threads::main_thread()->tid);
}
HLE(user32, GetForegroundWindow) { RET_STD(0, g_active); }
HLE(user32, GetActiveWindow) { RET_STD(0, g_active); }
HLE(user32, SetActiveWindow) {
    uint32_t old = g_active;
    g_active = ARG(0);
    RET_STD(1, old);
}
HLE(user32, GetFocus) { RET_STD(0, g_focus); }
HLE(user32, SetFocus) {
    uint32_t old = g_focus;
    g_focus = ARG(0);
    RET_STD(1, old);
}
HLE(user32, GetTopWindow) { RET_STD(1, 0); }
HLE(user32, GetWindow) { RET_STD(2, 0); }
HLE(user32, GetDesktopWindow) { RET_STD(0, 0x10000); }
HLE(user32, SetCapture) {
    uint32_t old = g_capture;
    g_capture = ARG(0);
    RET_STD(1, old);
}
HLE(user32, ReleaseCapture) {
    g_capture = 0;
    RET_STD(0, 1);
}
HLE(user32, GetCapture) { RET_STD(0, g_capture); }

// ---- messages --------------------------------------------------------------------------------
HLE(user32, PeekMessageW) {
    // (lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg)
    if (threads::current() == threads::main_thread()) pump();
    RET_STD(5, take_msg(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4) & 1) ? 1 : 0);
}
HLE(user32, PeekMessageA) {
    if (threads::current() == threads::main_thread()) pump();
    RET_STD(5, take_msg(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4) & 1) ? 1 : 0);
}
HLE(user32, GetMessageW) {
    for (;;) {
        if (threads::current() == threads::main_thread()) pump();
        if (take_msg(ARG(0), ARG(1), ARG(2), ARG(3), true)) break;
        SDL_Delay(2);
    }
    RET_STD(4, G32(ARG(0) + 4) == 0x0012 ? 0 : 1);
}
HLE(user32, TranslateMessage) { RET_STD(1, 0); }  // WM_CHAR comes from SDL text input
HLE(user32, DispatchMessageW) {
    uint32_t m = ARG(0);
    uint32_t r = call_wndproc(c, G32(m), G32(m + 4), G32(m + 8), G32(m + 12));
    RET_STD(1, r);
}
HLE(user32, PostMessageW) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    post(ARG(0), ARG(1), ARG(2), ARG(3));
    RET_STD(4, 1);
}
HLE(user32, PostThreadMessageW) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    post_to(ARG(0), 0, ARG(1), ARG(2), ARG(3));
    RET_STD(4, 1);
}
HLE(user32, PostQuitMessage) {
    std::lock_guard<std::recursive_mutex> lk(g_lock);
    g_quit[current_tid()] = ARG(0);
    RET_STD(1, 0);
}

// ---- input state -------------------------------------------------------------------------
HLE(user32, GetAsyncKeyState) {
    uint8_t s = g_keys[ARG(0) & 0xFF];
    RET_STD(1, (s & 0x80) ? 0x8000 : 0);
}
HLE(user32, GetKeyState) {
    uint8_t s = g_keys[ARG(0) & 0xFF];
    RET_STD(1, (uint32_t)(int32_t)(int16_t)(((s & 0x80) ? 0x8000 : 0) | (s & 1)));
}
HLE(user32, GetCursorPos) {
    int32_t x, y;
    win::cursor_pos(&x, &y);
    G32(ARG(0)) = (uint32_t)x;
    G32(ARG(0) + 4) = (uint32_t)y;
    RET_STD(1, 1);
}
HLE(user32, SetCursorPos) {
    win::set_cursor_pos((int32_t)ARG(0), (int32_t)ARG(1));
    RET_STD(2, 1);
}
HLE(user32, GetCursorInfo) {
    uint32_t o = ARG(0);
    G32(o + 4) = g_cursor_count >= 0 ? 1 : 0;
    G32(o + 8) = 0x10003;
    int32_t x, y;
    win::cursor_pos(&x, &y);
    G32(o + 12) = (uint32_t)x;
    G32(o + 16) = (uint32_t)y;
    RET_STD(1, 1);
}
HLE(user32, ShowCursor) {
    g_cursor_count += ARG(0) ? 1 : -1;
    win::show_cursor(g_cursor_count >= 0);
    RET_STD(1, (uint32_t)g_cursor_count);
}
HLE(user32, SetCursor) { RET_STD(1, 0); }
HLE(user32, LoadCursorW) { RET_STD(2, 0x10003); }
HLE(user32, LoadIconW) { RET_STD(2, 0x10005); }
HLE(user32, LoadIconA) { RET_STD(2, 0x10005); }
HLE(user32, ClipCursor) {
    win::clip_cursor(ARG(0) != 0);
    RET_STD(1, 1);
}
HLE(user32, GetClipCursor) {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    put_rect(ARG(0), 0, 0, dw, dh);
    RET_STD(1, 1);
}

// ---- system metrics / monitors ------------------------------------------------------------
HLE(user32, GetSystemMetrics) {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    switch (ARG(0)) {
        case 0: case 16: case 78: RET_STD(1, (uint32_t)dw);  // SM_CXSCREEN, SM_CXFULLSCREEN, SM_CXVIRTUALSCREEN
        case 1: case 17: case 79: RET_STD(1, (uint32_t)dh);
        case 80: RET_STD(1, 1);                               // SM_CMONITORS
        case 5: case 6: case 32: case 33: RET_STD(1, 0);      // borders
        case 4: RET_STD(1, 0);                                // SM_CYCAPTION
        default: RET_STD(1, 0);
    }
}
HLE(user32, MonitorFromWindow) { RET_STD(2, 0x10001); }
HLE(user32, GetMonitorInfoW) {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    uint32_t o = ARG(1);
    put_rect(o + 4, 0, 0, dw, dh);
    put_rect(o + 20, 0, 0, dw, dh);
    G32(o + 36) = 1;  // MONITORINFOF_PRIMARY
    if (G32(o) >= 104) vfs::write_wstr(o + 40, 32, "\\\\.\\DISPLAY1");
    RET_STD(2, 1);
}
HLE(user32, EnumDisplayDevicesA) { RET_STD(4, 0); }
HLE(user32, ChangeDisplaySettingsA) { RET_STD(2, 0); }
HLE(user32, SystemParametersInfoW) {
    // (uiAction, uiParam, pvParam, fWinIni)
    uint32_t act = ARG(0), pv = ARG(2);
    if (act == 0x30 && pv) {  // SPI_GETWORKAREA
        int dw, dh;
        win::desktop_size(&dw, &dh);
        put_rect(pv, 0, 0, dw, dh);
    } else if (pv && (act == 0x10 || act == 0x3A || act == 0x34 || act == 0x0035)) {
        G32(pv) = 0;
    }
    RET_STD(4, 1);
}

// ---- misc ----------------------------------------------------------------------------------
HLE(user32, MessageBoxW) {
    std::string text = GWSTR(ARG(1)), title = GWSTR(ARG(2));
    LOG("MessageBox: [%s] %s", title.c_str(), text.c_str());
    RET_STD(4, (ARG(3) & 0xF) == 4 ? 6 : 1);  // IDYES for MB_YESNO, else IDOK
}
HLE(user32, MessageBoxA) {
    LOG("MessageBox: [%s] %s", GSTR(ARG(2)).c_str(), GSTR(ARG(1)).c_str());
    RET_STD(4, (ARG(3) & 0xF) == 4 ? 6 : 1);
}
HLE(user32, DialogBoxParamW) {
    LOG("DialogBoxParam(template %x) -> IDOK", ARG(1));
    RET_STD(5, 1);
}
HLE(user32, EndDialog) { RET_STD(2, 1); }
HLE(user32, SetDlgItemTextW) { RET_STD(3, 1); }
HLE(user32, GetDlgItem) { RET_STD(2, 0); }
HLE(user32, RegisterHotKey) { RET_STD(4, 1); }
HLE(user32, UnregisterHotKey) { RET_STD(2, 1); }
HLE(user32, SetWindowsHookExW) { RET_STD(4, 0x1000); }
HLE(user32, UnhookWindowsHookEx) { RET_STD(1, 1); }
HLE(user32, CallNextHookEx) { RET_STD(4, 0); }
HLE(user32, OpenInputDesktop) { RET_STD(3, 0x1000); }
HLE(user32, OpenClipboard) { RET_STD(1, 1); }
HLE(user32, CloseClipboard) { RET_STD(0, 1); }
HLE(user32, EmptyClipboard) { RET_STD(0, 1); }
HLE(user32, SetClipboardData) { RET_STD(2, ARG(1)); }
HLE(user32, BeginPaint) {
    memset(g_mem + ARG(1), 0, 64);
    RET_STD(2, 0x2000);
}
HLE(user32, EndPaint) { RET_STD(2, 1); }
HLE(user32, GetDC) { RET_STD(1, 0x2000); }
HLE(user32, ReleaseDC) { RET_STD(2, 1); }
HLE(user32, CharLowerBuffA) {
    for (uint32_t i = 0; i < ARG(1); i++) g_mem[ARG(0) + i] = (uint8_t)tolower(g_mem[ARG(0) + i]);
    RET_STD(2, ARG(1));
}
