// kernel32: code pages, string comparison/mapping, locale info.
#include <ctype.h>
#include <string.h>
#include <wctype.h>

#include <string>
#include <vector>

#include "hle.h"
#include "strconv.h"

namespace {

std::vector<uint16_t> read_w(uint32_t a, int32_t n) {
    std::vector<uint16_t> out;
    if (n < 0) {
        for (uint32_t i = 0;; i++) {
            uint16_t ch = G16(a + 2 * i);
            if (!ch) break;
            out.push_back(ch);
        }
    } else {
        for (int32_t i = 0; i < n; i++) out.push_back(G16(a + 2 * i));
    }
    return out;
}

int compare(std::vector<uint16_t> a, std::vector<uint16_t> b, bool icase) {
    if (icase) {
        for (auto& ch : a) ch = (uint16_t)towlower(ch);
        for (auto& ch : b) ch = (uint16_t)towlower(ch);
    }
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? 1 : 3;
    if (a.size() == b.size()) return 2;
    return a.size() < b.size() ? 1 : 3;
}

std::string locale_info(uint32_t type) {
    switch (type & 0xFFFF) {
        case 0x0001: return "0409";           // LOCALE_ILANGUAGE
        case 0x0002: return "English (United States)";
        case 0x0003: return "ENU";            // LOCALE_SABBREVLANGNAME
        case 0x0007: return "USA";
        case 0x000B: return "437";            // LOCALE_IDEFAULTCODEPAGE
        case 0x000E: return ".";              // LOCALE_SDECIMAL
        case 0x000F: return ",";              // LOCALE_STHOUSAND
        case 0x0014: return "$";
        case 0x0059: return "en";             // LOCALE_SISO639LANGNAME
        case 0x005A: return "US";             // LOCALE_SISO3166CTRYNAME
        case 0x1001: return "English";        // LOCALE_SENGLANGUAGE
        case 0x1002: return "United States";  // LOCALE_SENGCOUNTRY
        case 0x1004: return "1252";           // LOCALE_IDEFAULTANSICODEPAGE
        default: return "";
    }
}

uint16_t ctype1(uint16_t ch) {
    uint16_t t = 0;
    if (iswupper(ch)) t |= 1;
    if (iswlower(ch)) t |= 2;
    if (iswdigit(ch)) t |= 4;
    if (iswspace(ch)) t |= 8;
    if (iswpunct(ch)) t |= 0x10;
    if (iswcntrl(ch)) t |= 0x20;
    if (ch == ' ' || ch == '\t') t |= 0x40;
    if (iswxdigit(ch)) t |= 0x80;
    if (iswalpha(ch)) t |= 0x100;
    return t;
}

}  // namespace

HLE(kernel32, GetACP) { RET_STD(0, 1252); }
HLE(kernel32, GetOEMCP) { RET_STD(0, 437); }
HLE(kernel32, IsValidCodePage) { RET_STD(1, 1); }
HLE(kernel32, GetCPInfo) {
    uint32_t o = ARG(1);
    memset(g_mem + o, 0, 20);
    G32(o) = ARG(0) == 65001 ? 4 : 1;
    g_mem[o + 4] = '?';
    RET_STD(2, 1);
}

HLE(kernel32, MultiByteToWideChar) {
    // (CodePage, dwFlags, lpMultiByteStr, cbMultiByte, lpWideCharStr, cchWideChar)
    uint32_t cp = ARG(0), src = ARG(2), dst = ARG(4), cap = ARG(5);
    int32_t n = (int32_t)ARG(3);
    std::string in = n < 0 ? std::string((const char*)g_mem + src) + std::string(1, '\0')
                           : std::string((const char*)g_mem + src, (size_t)n);
    std::vector<uint16_t> w = strconv::mb_to_w(in, cp);
    if (cap == 0) RET_STD(6, (uint32_t)w.size());
    if (w.size() > cap) {
        set_last_error(122);
        RET_STD(6, 0);
    }
    for (size_t i = 0; i < w.size(); i++) G16(dst + 2 * (uint32_t)i) = w[i];
    RET_STD(6, (uint32_t)w.size());
}

HLE(kernel32, WideCharToMultiByte) {
    // (CodePage, dwFlags, lpWideCharStr, cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar, lpUsedDefaultChar)
    uint32_t cp = ARG(0), src = ARG(2), dst = ARG(4), cap = ARG(5);
    int32_t n = (int32_t)ARG(3);
    std::vector<uint16_t> w = read_w(src, n);
    if (n < 0) w.push_back(0);
    bool used_default = false;
    std::string out = strconv::w_to_mb(w, cp, &used_default);
    if (ARG(7)) G32(ARG(7)) = used_default ? 1 : 0;
    if (cap == 0) RET_STD(8, (uint32_t)out.size());
    if (out.size() > cap) {
        set_last_error(122);
        RET_STD(8, 0);
    }
    memcpy(g_mem + dst, out.data(), out.size());
    RET_STD(8, (uint32_t)out.size());
}

HLE(kernel32, CompareStringW) {
    // (Locale, dwCmpFlags, lpString1, cchCount1, lpString2, cchCount2)
    auto a = read_w(ARG(2), (int32_t)ARG(3));
    auto b = read_w(ARG(4), (int32_t)ARG(5));
    RET_STD(6, compare(a, b, ARG(1) & 1));
}
HLE(kernel32, CompareStringA) {
    auto rd = [](uint32_t p, int32_t n) {
        std::vector<uint16_t> v;
        for (int32_t i = 0; n < 0 ? g_mem[p + i] != 0 : i < n; i++) v.push_back(g_mem[p + i]);
        return v;
    };
    RET_STD(6, compare(rd(ARG(2), (int32_t)ARG(3)), rd(ARG(4), (int32_t)ARG(5)), ARG(1) & 1));
}

HLE(kernel32, LCMapStringW) {
    // (Locale, dwMapFlags, lpSrcStr, cchSrc, lpDestStr, cchDest)
    uint32_t flags = ARG(1);
    auto s = read_w(ARG(2), (int32_t)ARG(3));
    if ((int32_t)ARG(3) < 0) s.push_back(0);
    for (auto& ch : s) {
        if (flags & 0x100) ch = (uint16_t)towlower(ch);
        if (flags & 0x200) ch = (uint16_t)towupper(ch);
    }
    if (ARG(5) == 0) RET_STD(6, (uint32_t)s.size());
    if (s.size() > ARG(5)) RET_STD(6, 0);
    for (size_t i = 0; i < s.size(); i++) G16(ARG(4) + 2 * (uint32_t)i) = s[i];
    RET_STD(6, (uint32_t)s.size());
}
HLE(kernel32, LCMapStringA) {
    uint32_t flags = ARG(1);
    int32_t n = (int32_t)ARG(3);
    std::string s = n < 0 ? std::string((const char*)g_mem + ARG(2)) + std::string(1, '\0')
                          : std::string((const char*)g_mem + ARG(2), (size_t)n);
    for (auto& ch : s) {
        if (flags & 0x100) ch = (char)tolower((unsigned char)ch);
        if (flags & 0x200) ch = (char)toupper((unsigned char)ch);
    }
    if (ARG(5) == 0) RET_STD(6, (uint32_t)s.size());
    if (s.size() > ARG(5)) RET_STD(6, 0);
    memcpy(g_mem + ARG(4), s.data(), s.size());
    RET_STD(6, (uint32_t)s.size());
}

HLE(kernel32, GetStringTypeW) {
    // (dwInfoType, lpSrcStr, cchSrc, lpCharType)
    auto s = read_w(ARG(1), (int32_t)ARG(2));
    for (size_t i = 0; i < s.size(); i++) G16(ARG(3) + 2 * (uint32_t)i) = ARG(0) == 1 ? ctype1(s[i]) : 0;
    RET_STD(4, 1);
}
HLE(kernel32, GetStringTypeA) {
    // (Locale, dwInfoType, lpSrcStr, cchSrc, lpCharType)
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen((const char*)g_mem + ARG(2)) + 1;
    for (int32_t i = 0; i < n; i++) G16(ARG(4) + 2 * (uint32_t)i) = ARG(1) == 1 ? ctype1(g_mem[ARG(2) + i]) : 0;
    RET_STD(5, 1);
}

HLE(kernel32, GetLocaleInfoW) {
    std::string v = locale_info(ARG(1));
    if (v.empty()) RET_STD(4, 0);
    if (ARG(3) == 0) RET_STD(4, (uint32_t)v.size() + 1);
    uint32_t n = vfs::write_wstr(ARG(2), ARG(3), v);
    RET_STD(4, n <= v.size() ? n + 1 : 0);
}
HLE(kernel32, GetLocaleInfoA) {
    std::string v = locale_info(ARG(1));
    if (v.empty()) RET_STD(4, 0);
    if (ARG(3) == 0) RET_STD(4, (uint32_t)v.size() + 1);
    uint32_t n = vfs::write_str(ARG(2), ARG(3), v);
    RET_STD(4, n <= v.size() ? n + 1 : 0);
}
HLE(kernel32, GetUserDefaultLCID) { RET_STD(0, 0x409); }
HLE(kernel32, IsValidLocale) { RET_STD(2, 1); }
HLE(kernel32, EnumSystemLocalesA) { RET_STD(2, 1); }
HLE(kernel32, GetDateFormatA) {
    std::string s = "01/01/2013";
    if (ARG(5) == 0) RET_STD(6, (uint32_t)s.size() + 1);
    RET_STD(6, vfs::write_str(ARG(4), ARG(5), s) + 1);
}
HLE(kernel32, GetTimeFormatA) {
    std::string s = "12:00:00";
    if (ARG(5) == 0) RET_STD(6, (uint32_t)s.size() + 1);
    RET_STD(6, vfs::write_str(ARG(4), ARG(5), s) + 1);
}
HLE(kernel32, lstrlenA) { RET_STD(1, ARG(0) ? (uint32_t)strlen((const char*)g_mem + ARG(0)) : 0); }
HLE(kernel32, lstrlenW) { RET_STD(1, ARG(0) ? (uint32_t)read_w(ARG(0), -1).size() : 0); }
HLE(kernel32, lstrcmpiW) {
    int r = compare(read_w(ARG(0), -1), read_w(ARG(1), -1), true);
    RET_STD(2, (uint32_t)(r - 2));
}
