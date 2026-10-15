// Windows path view of the host filesystem.
//   C:\Deadpool\...                 -> <game root>/...        (the user's game files)
//   C:\Users\Player\...             -> <user root>/...        (saves, configs, logs)
//   anything else under C:\         -> <user root>/C/...
#pragma once

#include <stdint.h>

#include <string>

namespace vfs {

void init(const std::string& game_root_host, const std::string& user_root_host);
std::string game_root_win();  // "C:\\Deadpool"
std::string user_profile_win();  // "C:\\Users\\Player"

// Resolve a guest (Windows) path to a host path, matching components case-insensitively.
// When `create` is set, a missing final component (and missing parents) are allowed.
std::string to_host(const std::string& win_path, bool create = false);
std::string full_path(const std::string& win_path);  // absolute, normalised Windows path

std::string cwd();
bool set_cwd(const std::string& win_path);

// UTF-16 helpers for the W APIs (guest memory, little-endian wchar_t = 16 bits).
std::string read_wstr(uint32_t guest_addr, int max = -1);
std::string read_str(uint32_t guest_addr, int max = -1);
// Writes a NUL-terminated string; returns characters written (excluding NUL), or the
// required size including NUL when the buffer is too small.
uint32_t write_wstr(uint32_t guest_addr, uint32_t cap_chars, const std::string& utf8);
uint32_t write_str(uint32_t guest_addr, uint32_t cap_chars, const std::string& s);

}  // namespace vfs
