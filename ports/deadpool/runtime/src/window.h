// Native windows behind guest HWNDs (SDL3), shared by user32, d3d9 and dinput.
#pragma once

#include <SDL3/SDL.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace win {

struct Window {
    uint32_t hwnd = 0, wndproc = 0, style = 0, ex_style = 0, parent = 0, userdata = 0;
    uint32_t owner_tid = 0;  // creating thread: its message queue receives this window's messages
    std::string title;
    std::vector<uint8_t> extra;
    int32_t x = 0, y = 0;
    int32_t client_w = 0, client_h = 0;  // size the guest believes its client area has
    int view_w = 0, view_h = 0;          // actual SDL window size (points)
    bool visible = false;
    SDL_Window* sdl = nullptr;
    SDL_MetalView metal_view = nullptr;
    void* metal_layer = nullptr;  // CAMetalLayer*
};

Window* window(uint32_t hwnd);
Window* main_window();

void create_native(Window* w);
void destroy_native(Window* w);
void show_native(Window* w, bool show);
void resize_native(Window* w);
void restyle_native(Window* w);
void set_fullscreen(Window* w, bool fullscreen);

void on_sdl_event(const SDL_Event& e);
void pump_events();
uint8_t key_state(uint32_t vk);

extern bool g_native_res;
void desktop_size(int* w, int* h);   // in points (what macOS calls "looks like")
float display_density();             // pixels per point (2 on Retina)
void cursor_pos(int32_t* x, int32_t* y);
void set_cursor_pos(int32_t x, int32_t y);
void show_cursor(bool show);
void clip_cursor(bool clip);
void set_relative_mouse(bool on);
// Windows keeps moving a hidden cursor inside its clip rect while DirectInput reports raw motion.
// macOS stops the cursor at the screen edge, so whenever the game has the mouse acquired and the
// cursor hidden (or asks for exclusive access) we switch to relative mode and track a virtual
// cursor for window messages and GetCursorPos.
void mouse_acquired(bool acquired, bool exclusive);
void pointer_pos(const SDL_Event& e, float* x, float* y);  // window coords for a mouse event
void refresh_mouse_mode();  // apply a pending relative-mode change (main thread, once a window exists)
void mouse_delta(float* dx, float* dy);  // accumulated since last call

// Buffered mouse input in DirectInput terms (DIDEVICEOBJECTDATA): ofs is DIMOFS_X/Y/Z (0/4/8)
// or DIMOFS_BUTTONn (12 + n, with 0 = left, 1 = right, 2 = middle).
struct MouseEvent {
    uint32_t ofs, data, time, seq;
};
void mouse_buffering(bool on);  // only queue while a buffered DirectInput mouse is acquired
// Copies up to `max` queued events (removing them unless `peek`); returns false on overflow.
bool mouse_events(std::vector<MouseEvent>& out, size_t max, bool peek);
size_t mouse_events_flush();
uint8_t mouse_button_state(int dinput_button);  // 0x80 when held

// Scripted input for automated runs: "frame:key:NAME,frame:focus,..." (SDL key names).
void set_script(const std::string& script);
void script_tick(uint64_t frame);

}  // namespace win
