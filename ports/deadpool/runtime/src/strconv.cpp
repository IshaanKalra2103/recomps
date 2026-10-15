#include "strconv.h"

namespace strconv {
namespace {

// 0x80..0x9F of Windows-1252.
const uint16_t k1252[32] = {0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                            0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                            0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                            0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};

}  // namespace

std::vector<uint16_t> mb_to_w(const std::string& s, uint32_t cp) {
    std::vector<uint16_t> out;
    if (cp == 65001) {
        for (size_t i = 0; i < s.size();) {
            unsigned char c0 = (unsigned char)s[i];
            uint32_t ch;
            if (c0 < 0x80) { ch = c0; i++; }
            else if ((c0 >> 5) == 6 && i + 1 < s.size()) { ch = ((c0 & 0x1F) << 6) | (s[i + 1] & 0x3F); i += 2; }
            else if ((c0 >> 4) == 14 && i + 2 < s.size()) {
                ch = ((c0 & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F); i += 3;
            } else if ((c0 >> 3) == 30 && i + 3 < s.size()) {
                ch = ((c0 & 7) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
                i += 4;
            } else { ch = 0xFFFD; i++; }
            if (ch >= 0x10000) {
                ch -= 0x10000;
                out.push_back((uint16_t)(0xD800 + (ch >> 10)));
                out.push_back((uint16_t)(0xDC00 + (ch & 0x3FF)));
            } else {
                out.push_back((uint16_t)ch);
            }
        }
        return out;
    }
    for (unsigned char ch : s) out.push_back(ch >= 0x80 && ch < 0xA0 ? k1252[ch - 0x80] : ch);
    return out;
}

std::string w_to_utf8(const std::vector<uint16_t>& w) {
    std::string out;
    for (size_t i = 0; i < w.size(); i++) {
        uint32_t ch = w[i];
        if (ch >= 0xD800 && ch < 0xDC00 && i + 1 < w.size()) {
            ch = 0x10000 + ((ch - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            i++;
        }
        if (ch < 0x80) out += (char)ch;
        else if (ch < 0x800) { out += (char)(0xC0 | (ch >> 6)); out += (char)(0x80 | (ch & 0x3F)); }
        else if (ch < 0x10000) {
            out += (char)(0xE0 | (ch >> 12)); out += (char)(0x80 | ((ch >> 6) & 0x3F)); out += (char)(0x80 | (ch & 0x3F));
        } else {
            out += (char)(0xF0 | (ch >> 18)); out += (char)(0x80 | ((ch >> 12) & 0x3F));
            out += (char)(0x80 | ((ch >> 6) & 0x3F)); out += (char)(0x80 | (ch & 0x3F));
        }
    }
    return out;
}

std::string w_to_mb(const std::vector<uint16_t>& w, uint32_t cp, bool* used_default) {
    if (cp == 65001) return w_to_utf8(w);
    std::string out;
    for (uint16_t ch : w) {
        if (ch < 0x80 || (ch >= 0xA0 && ch < 0x100)) {
            out += (char)ch;
            continue;
        }
        int found = -1;
        for (int k = 0; k < 32; k++)
            if (k1252[k] == ch) found = k;
        if (found >= 0) {
            out += (char)(0x80 + found);
        } else {
            out += '?';
            if (used_default) *used_default = true;
        }
    }
    return out;
}

}  // namespace strconv
