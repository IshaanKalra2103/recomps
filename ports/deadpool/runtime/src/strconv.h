// Code page conversions between guest strings and UTF-16.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace strconv {

// Windows-1252 (CP_ACP here), UTF-8 (65001), everything else treated as 1252.
std::vector<uint16_t> mb_to_w(const std::string& s, uint32_t cp);
std::string w_to_mb(const std::vector<uint16_t>& w, uint32_t cp, bool* used_default = nullptr);
std::string w_to_utf8(const std::vector<uint16_t>& w);

}  // namespace strconv
