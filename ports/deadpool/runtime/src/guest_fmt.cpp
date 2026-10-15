#include "guest_fmt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mem.h"
#include "strconv.h"
#include "vfs.h"

namespace gfmt {
namespace {

struct Fmt {
    uint32_t p;
    bool wide;
    uint32_t ch(uint32_t i = 0) const {
        return wide ? *(uint16_t*)(g_mem + p + 2 * i) : g_mem[p + i];
    }
    void next() { p += wide ? 2 : 1; }
};

struct Args {
    uint32_t va;
    uint32_t u32() {
        uint32_t v = *(uint32_t*)(g_mem + va);
        va += 4;
        return v;
    }
    uint64_t u64() {
        uint64_t v;
        memcpy(&v, g_mem + va, 8);
        va += 8;
        return v;
    }
    double f64() {
        double v;
        memcpy(&v, g_mem + va, 8);
        va += 8;
        return v;
    }
};

std::string guest_wide(uint32_t a, int max) {
    std::vector<uint16_t> w;
    for (int i = 0; max < 0 || i < max; i++) {
        uint16_t ch = *(uint16_t*)(g_mem + a + 2 * i);
        if (!ch) break;
        w.push_back(ch);
    }
    return strconv::w_to_utf8(w);
}

std::string guest_narrow(uint32_t a, int max) {
    std::string s;
    for (int i = 0; max < 0 || i < max; i++) {
        char ch = (char)g_mem[a + i];
        if (!ch) break;
        s += ch;
    }
    // Narrow strings are code page 1252; convert to UTF-8 so wide output round-trips.
    return strconv::w_to_utf8(strconv::mb_to_w(s, 1252));
}

}  // namespace

std::string format(uint32_t fmt_addr, uint32_t va, bool wide) {
    Fmt f{fmt_addr, wide};
    Args a{va};
    std::string out;
    if (!fmt_addr) return out;
    while (uint32_t ch = f.ch()) {
        if (ch != '%') {
            if (wide) out += strconv::w_to_utf8({(uint16_t)ch});
            else out += guest_narrow(f.p, 1);
            f.next();
            continue;
        }
        f.next();
        if (f.ch() == '%') {
            out += '%';
            f.next();
            continue;
        }
        std::string spec = "%";
        while (strchr("-+ #0", (int)f.ch()) && f.ch()) {
            spec += (char)f.ch();
            f.next();
        }
        if (f.ch() == '*') {
            spec += std::to_string((int32_t)a.u32());
            f.next();
        } else {
            while (isdigit((int)f.ch())) {
                spec += (char)f.ch();
                f.next();
            }
        }
        int precision = -1;
        if (f.ch() == '.') {
            spec += '.';
            f.next();
            if (f.ch() == '*') {
                precision = (int32_t)a.u32();
                spec += std::to_string(precision);
                f.next();
            } else {
                std::string pr;
                while (isdigit((int)f.ch())) {
                    pr += (char)f.ch();
                    f.next();
                }
                spec += pr;
                precision = pr.empty() ? 0 : atoi(pr.c_str());
            }
        }
        // Length modifiers.
        enum { None, H, L, LL } len = None;
        bool w_mod = false;
        for (;;) {
            uint32_t m = f.ch();
            if (m == 'h') { len = H; f.next(); }
            else if (m == 'l') {
                f.next();
                if (f.ch() == 'l') { len = LL; f.next(); } else len = L;
            } else if (m == 'w') { w_mod = true; f.next(); }
            else if (m == 'L') { len = LL; f.next(); }
            else if (m == 'I') {
                if (f.ch(1) == '6' && f.ch(2) == '4') { len = LL; f.next(); f.next(); f.next(); }
                else if (f.ch(1) == '3' && f.ch(2) == '2') { f.next(); f.next(); f.next(); }
                else f.next();
            } else break;
        }
        uint32_t conv = f.ch();
        if (!conv) break;
        f.next();
        char buf[512];
        switch (conv) {
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
                if (len == LL) {
                    uint64_t v = a.u64();
                    std::string s = spec + "ll" + (char)conv;
                    snprintf(buf, sizeof buf, s.c_str(), (long long)v);
                } else {
                    uint32_t v = a.u32();
                    if (len == H) v = (conv == 'd' || conv == 'i') ? (uint32_t)(int32_t)(int16_t)v : (v & 0xFFFF);
                    std::string s = spec + (char)conv;
                    if (conv == 'd' || conv == 'i') snprintf(buf, sizeof buf, s.c_str(), (int)(int32_t)v);
                    else snprintf(buf, sizeof buf, s.c_str(), (unsigned)v);
                }
                out += buf;
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                double v = a.f64();
                std::string s = spec + (char)conv;
                snprintf(buf, sizeof buf, s.c_str(), v);
                out += buf;
                break;
            }
            case 'p': {
                snprintf(buf, sizeof buf, "%08X", a.u32());
                out += buf;
                break;
            }
            case 'c': case 'C': {
                uint32_t v = a.u32();
                bool wide_arg = (conv == 'C') != (wide && len != H) || w_mod || len == L;
                std::string s = wide_arg ? strconv::w_to_utf8({(uint16_t)v}) : guest_narrow(0, 0) + (char)v;
                out += s;
                break;
            }
            case 's': case 'S': {
                uint32_t p = a.u32();
                bool wide_arg;
                if (conv == 'S') wide_arg = !wide;
                else wide_arg = wide;
                if (len == H) wide_arg = false;
                if (len == L || w_mod) wide_arg = true;
                std::string s = !p ? "(null)" : wide_arg ? guest_wide(p, precision) : guest_narrow(p, precision);
                // Re-apply width/alignment with the precision already handled.
                std::string sp = spec;
                size_t dot = sp.find('.');
                if (dot != std::string::npos) sp = sp.substr(0, dot);
                sp += "s";
                snprintf(buf, sizeof buf, sp.c_str(), s.c_str());
                out += strlen(buf) >= s.size() ? std::string(buf) : s;
                break;
            }
            case 'n': {
                uint32_t p = a.u32();
                *(uint32_t*)(g_mem + p) = (uint32_t)out.size();
                break;
            }
            default:
                out += '%';
                out += (char)conv;
        }
    }
    return out;
}

int scan(const std::string& in, uint32_t fmt_addr, uint32_t va, bool wide, bool secure) {
    Fmt f{fmt_addr, wide};
    Args a{va};
    size_t i = 0;
    int assigned = 0;
    bool any = false;
    while (uint32_t ch = f.ch()) {
        if (isspace((int)ch)) {
            while (i < in.size() && isspace((unsigned char)in[i])) i++;
            f.next();
            continue;
        }
        if (ch != '%') {
            if (i >= in.size() || (unsigned char)in[i] != ch) break;
            i++;
            f.next();
            continue;
        }
        f.next();
        if (f.ch() == '%') {
            if (i >= in.size() || in[i] != '%') break;
            i++;
            f.next();
            continue;
        }
        bool suppress = false;
        if (f.ch() == '*') {
            suppress = true;
            f.next();
        }
        int width = 0;
        while (isdigit((int)f.ch())) {
            width = width * 10 + (int)(f.ch() - '0');
            f.next();
        }
        enum { None, H, L, LL } len = None;
        for (;;) {
            uint32_t m = f.ch();
            if (m == 'h') { len = H; f.next(); }
            else if (m == 'l') { f.next(); if (f.ch() == 'l') { len = LL; f.next(); } else len = L; }
            else if (m == 'L') { len = LL; f.next(); }
            else if (m == 'I' && f.ch(1) == '6' && f.ch(2) == '4') { len = LL; f.next(); f.next(); f.next(); }
            else break;
        }
        uint32_t conv = f.ch();
        f.next();
        if (conv != 'c' && conv != '[' && conv != 'n')
            while (i < in.size() && isspace((unsigned char)in[i])) i++;
        if (i >= in.size() && conv != 'n') return any ? assigned : -1;
        size_t maxw = width ? (size_t)width : std::string::npos;
        switch (conv) {
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
                std::string tok = in.substr(i, maxw);
                char* end;
                int base = conv == 'x' || conv == 'X' ? 16 : conv == 'o' ? 8 : conv == 'i' ? 0 : 10;
                long long v = (conv == 'd' || conv == 'i') ? strtoll(tok.c_str(), &end, base)
                                                           : (long long)strtoull(tok.c_str(), &end, base);
                size_t used = (size_t)(end - tok.c_str());
                if (!used) return any ? assigned : 0;
                i += used;
                any = true;
                if (!suppress) {
                    uint32_t p = a.u32();
                    if (len == LL) memcpy(g_mem + p, &v, 8);
                    else if (len == H) *(uint16_t*)(g_mem + p) = (uint16_t)v;
                    else *(uint32_t*)(g_mem + p) = (uint32_t)v;
                    assigned++;
                }
                break;
            }
            case 'f': case 'e': case 'g': case 'E': case 'G': {
                std::string tok = in.substr(i, maxw);
                char* end;
                double v = strtod(tok.c_str(), &end);
                size_t used = (size_t)(end - tok.c_str());
                if (!used) return any ? assigned : 0;
                i += used;
                any = true;
                if (!suppress) {
                    uint32_t p = a.u32();
                    if (len == L || len == LL) memcpy(g_mem + p, &v, 8);
                    else {
                        float fv = (float)v;
                        memcpy(g_mem + p, &fv, 4);
                    }
                    assigned++;
                }
                break;
            }
            case 's': case 'c': case '[': {
                std::string set;
                bool negate = false;
                if (conv == '[') {
                    if (f.ch() == '^') { negate = true; f.next(); }
                    if (f.ch() == ']') { set += ']'; f.next(); }
                    while (f.ch() && f.ch() != ']') { set += (char)f.ch(); f.next(); }
                    f.next();
                }
                size_t start = i;
                size_t limit = conv == 'c' ? (width ? (size_t)width : 1) : maxw;
                while (i < in.size() && i - start < limit) {
                    char cc = in[i];
                    if (conv == 's' && isspace((unsigned char)cc)) break;
                    if (conv == '[' && ((set.find(cc) != std::string::npos) == negate)) break;
                    i++;
                }
                if (i == start) return any ? assigned : 0;
                any = true;
                if (!suppress) {
                    uint32_t p = a.u32();
                    uint32_t cap = secure ? a.u32() : 0xFFFFFFFFu;
                    std::string tok = in.substr(start, i - start);
                    bool wide_out = wide ? len != H : len == L;
                    if (wide_out) {
                        auto w = strconv::mb_to_w(tok, 65001);
                        for (size_t k = 0; k < w.size() && k < cap; k++) *(uint16_t*)(g_mem + p + 2 * k) = w[k];
                        if (conv != 'c' && w.size() < cap) *(uint16_t*)(g_mem + p + 2 * w.size()) = 0;
                    } else {
                        size_t n = std::min<size_t>(tok.size(), cap);
                        memcpy(g_mem + p, tok.data(), n);
                        if (conv != 'c' && tok.size() < cap) g_mem[p + tok.size()] = 0;
                    }
                    assigned++;
                }
                break;
            }
            case 'n':
                if (!suppress) *(uint32_t*)(g_mem + a.u32()) = (uint32_t)i;
                break;
            default:
                return assigned;
        }
    }
    return assigned;
}

}  // namespace gfmt
