#include "vfs.h"

#include <dirent.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <mutex>
#include <vector>

#include "mem.h"

namespace vfs {
namespace {

std::mutex g_lock;
std::string g_game_host, g_user_host;
std::string g_cwd = "C:\\Deadpool\\Binaries";
const std::string kGameWin = "C:\\Deadpool";
const std::string kUserWin = "C:\\Users\\Player";

std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : p) {
        if (ch == '\\' || ch == '/') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool starts_with_ci(const std::vector<std::string>& parts, const std::vector<std::string>& prefix) {
    if (parts.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); i++)
        if (strcasecmp(parts[i].c_str(), prefix[i].c_str()) != 0) return false;
    return true;
}

bool is_dir(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool exists(const std::string& p) {
    struct stat st;
    return lstat(p.c_str(), &st) == 0;
}

// Find `name` in host directory `dir` ignoring case.
bool match_ci(const std::string& dir, const std::string& name, std::string* out) {
    std::string direct = dir + "/" + name;
    if (exists(direct)) {
        *out = direct;
        return true;
    }
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    bool found = false;
    while (dirent* e = readdir(d)) {
        if (strcasecmp(e->d_name, name.c_str()) == 0) {
            *out = dir + "/" + e->d_name;
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

}  // namespace

void init(const std::string& game, const std::string& user) {
    g_game_host = game;
    g_user_host = user;
    mkdir(user.c_str(), 0755);
}

std::string game_root_win() { return kGameWin; }
std::string user_profile_win() { return kUserWin; }

std::string cwd() {
    std::lock_guard<std::mutex> l(g_lock);
    return g_cwd;
}

std::string full_path(const std::string& p) {
    std::string path = p;
    // \\?\ prefix
    if (path.rfind("\\\\?\\", 0) == 0) path = path.substr(4);
    std::string base;
    if (path.size() >= 2 && path[1] == ':') {
        base = path;
    } else if (!path.empty() && (path[0] == '\\' || path[0] == '/')) {
        base = "C:" + path;
    } else {
        base = cwd() + "\\" + path;
    }
    std::vector<std::string> parts = split(base.substr(2));
    std::vector<std::string> norm;
    for (auto& s : parts) {
        if (s == ".") continue;
        if (s == "..") {
            if (!norm.empty()) norm.pop_back();
            continue;
        }
        norm.push_back(s);
    }
    std::string out = "C:";
    for (auto& s : norm) out += "\\" + s;
    if (norm.empty()) out += "\\";
    return out;
}

std::string to_host(const std::string& win, bool create) {
    std::string full = full_path(win);
    std::vector<std::string> parts = split(full.substr(2));
    std::string host;
    size_t skip;
    static const std::vector<std::string> game = {"Deadpool"};
    static const std::vector<std::string> user = {"Users", "Player"};
    if (starts_with_ci(parts, game)) {
        host = g_game_host;
        skip = game.size();
    } else if (starts_with_ci(parts, user)) {
        host = g_user_host;
        skip = user.size();
    } else {
        host = g_user_host + "/C";
        mkdir(host.c_str(), 0755);
        skip = 0;
    }
    for (size_t i = skip; i < parts.size(); i++) {
        std::string next;
        if (match_ci(host, parts[i], &next)) {
            host = next;
            continue;
        }
        if (!create) return "";
        // Remaining components don't exist yet: create parents, keep the leaf name.
        host += "/" + parts[i];
        if (i + 1 < parts.size()) mkdir(host.c_str(), 0755);
    }
    return host;
}

bool set_cwd(const std::string& win) {
    std::string full = full_path(win);
    std::string h = to_host(full);
    if (h.empty() || !is_dir(h)) return false;
    std::lock_guard<std::mutex> l(g_lock);
    g_cwd = full;
    return true;
}

std::string read_wstr(uint32_t a, int max) {
    std::string out;
    if (!a) return out;
    for (int i = 0; max < 0 || i < max; i++) {
        uint16_t ch = *(uint16_t*)(g_mem + a + 2 * i);
        if (!ch) break;
        if (ch >= 0xD800 && ch < 0xDC00) {
            uint16_t lo = *(uint16_t*)(g_mem + a + 2 * (i + 1));
            uint32_t cp = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00);
            i++;
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (ch < 0x80) {
            out += (char)ch;
        } else if (ch < 0x800) {
            out += (char)(0xC0 | (ch >> 6));
            out += (char)(0x80 | (ch & 0x3F));
        } else {
            out += (char)(0xE0 | (ch >> 12));
            out += (char)(0x80 | ((ch >> 6) & 0x3F));
            out += (char)(0x80 | (ch & 0x3F));
        }
    }
    return out;
}

std::string read_str(uint32_t a, int max) {
    std::string out;
    if (!a) return out;
    for (int i = 0; max < 0 || i < max; i++) {
        char ch = (char)g_mem[a + i];
        if (!ch) break;
        out += ch;
    }
    return out;
}

static std::vector<uint16_t> utf8_to_utf16(const std::string& s) {
    std::vector<uint16_t> out;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp;
        unsigned char c0 = (unsigned char)s[i];
        if (c0 < 0x80) { cp = c0; i += 1; }
        else if ((c0 >> 5) == 6 && i + 1 < s.size()) { cp = ((c0 & 0x1F) << 6) | (s[i + 1] & 0x3F); i += 2; }
        else if ((c0 >> 4) == 14 && i + 2 < s.size()) {
            cp = ((c0 & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F); i += 3;
        } else if (i + 3 < s.size()) {
            cp = ((c0 & 0x07) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
            i += 4;
        } else { cp = '?'; i += 1; }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back((uint16_t)(0xD800 + (cp >> 10)));
            out.push_back((uint16_t)(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back((uint16_t)cp);
        }
    }
    return out;
}

uint32_t write_wstr(uint32_t a, uint32_t cap, const std::string& s) {
    auto w = utf8_to_utf16(s);
    if (w.size() + 1 > cap) return (uint32_t)w.size() + 1;
    for (size_t i = 0; i < w.size(); i++) *(uint16_t*)(g_mem + a + 2 * i) = w[i];
    *(uint16_t*)(g_mem + a + 2 * w.size()) = 0;
    return (uint32_t)w.size();
}

uint32_t write_str(uint32_t a, uint32_t cap, const std::string& s) {
    if (s.size() + 1 > cap) return (uint32_t)s.size() + 1;
    memcpy(g_mem + a, s.data(), s.size());
    g_mem[a + s.size()] = 0;
    return (uint32_t)s.size();
}

}  // namespace vfs
