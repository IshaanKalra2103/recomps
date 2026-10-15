// kernel32: files, directories, find, file mappings.
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "kobj.h"

namespace {

constexpr uint32_t INVALID_HANDLE = 0xFFFFFFFFu;

struct File : kobj::Object {
    File() : kobj::Object(kobj::Type::File) {}
    ~File() override {
        if (fd >= 0 && !is_std) ::close(fd);
    }
    int fd = -1;
    bool is_std = false;
    std::string host_path;
};

struct FindState : kobj::Object {
    FindState() : kobj::Object(kobj::Type::Find) {}
    std::vector<std::string> names;  // matching entry names
    std::string dir;                 // host directory
    size_t pos = 0;
};

struct Mapping : kobj::Object {
    Mapping() : kobj::Object(kobj::Type::FileMapping) {}
    uint32_t guest = 0, size = 0;
};

uint64_t to_filetime(time_t t, long nsec = 0) {
    return (uint64_t)t * 10000000ull + 116444736000000000ull + (uint64_t)nsec / 100;
}

uint32_t attrs_of(const struct stat& st) {
    uint32_t a = 0;
    if (S_ISDIR(st.st_mode)) a |= 0x10;
    if (!(st.st_mode & S_IWUSR)) a |= 0x1;
    return a ? a : 0x80;  // FILE_ATTRIBUTE_NORMAL
}

uint32_t errno_to_win(int e) {
    switch (e) {
        case ENOENT: return 2;
        case ENOTDIR: return 3;
        case EACCES: case EPERM: return 5;
        case EEXIST: return 80;
        case ENOSPC: return 112;
        default: return 31;
    }
}

uint32_t open_file(const std::string& win, uint32_t access, uint32_t disposition) {
    // CREATE_NEW=1 CREATE_ALWAYS=2 OPEN_EXISTING=3 OPEN_ALWAYS=4 TRUNCATE_EXISTING=5
    bool write = (access & 0x40000000u) || (access & 0x10000000u);
    bool create = disposition == 1 || disposition == 2 || disposition == 4;
    std::string host = vfs::to_host(win, create);
    if (host.empty()) {
        set_last_error(disposition == 3 || disposition == 5 ? 2 : 3);
        TRACE("CreateFile(%s) -> not found", win.c_str());
        return INVALID_HANDLE;
    }
    struct stat st;
    bool exists = stat(host.c_str(), &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) {
        set_last_error(5);
        return INVALID_HANDLE;
    }
    int flags = write ? O_RDWR : O_RDONLY;
    switch (disposition) {
        case 1: flags |= O_CREAT | O_EXCL; break;
        case 2: flags |= O_CREAT | O_TRUNC; break;
        case 4: flags |= O_CREAT; break;
        case 5: flags |= O_TRUNC; break;
    }
    int fd = ::open(host.c_str(), flags, 0644);
    if (fd < 0 && write && !create && errno == EACCES) fd = ::open(host.c_str(), O_RDONLY);
    if (fd < 0) {
        set_last_error(errno_to_win(errno));
        TRACE("CreateFile(%s) -> errno %d", win.c_str(), errno);
        return INVALID_HANDLE;
    }
    auto f = std::make_shared<File>();
    f->fd = fd;
    f->host_path = host;
    set_last_error(exists && (disposition == 2 || disposition == 4) ? 183 : 0);
    TRACE("CreateFile(%s) -> fd %d", win.c_str(), fd);
    return kobj::add(f);
}

std::shared_ptr<File> std_handle(uint32_t which) {
    static std::shared_ptr<File> files[3];
    int idx = which == 0xFFFFFFF6u ? 0 : which == 0xFFFFFFF5u ? 1 : 2;
    if (!files[idx]) {
        files[idx] = std::make_shared<File>();
        files[idx]->fd = idx == 0 ? 0 : 2;  // route stdout to stderr so it lands in our log
        files[idx]->is_std = true;
    }
    return files[idx];
}

std::shared_ptr<File> get_file(uint32_t h) {
    if (h >= 0xFFFFFFF4u) return std_handle(h);
    return kobj::get_as<File>(h);
}

void fill_find_data(uint32_t out, const std::string& dir, const std::string& name, bool wide) {
    struct stat st;
    std::string p = dir + "/" + name;
    memset(g_mem + out, 0, wide ? 592 : 320);
    if (stat(p.c_str(), &st) == 0) {
        G32(out) = attrs_of(st);
        uint64_t ft = to_filetime(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec);
        for (int k = 0; k < 3; k++) {
            G32(out + 4 + 8 * k) = (uint32_t)ft;
            G32(out + 8 + 8 * k) = (uint32_t)(ft >> 32);
        }
        G32(out + 28) = (uint32_t)((uint64_t)st.st_size >> 32);
        G32(out + 32) = (uint32_t)st.st_size;
    }
    if (wide) vfs::write_wstr(out + 44, 260, name);
    else vfs::write_str(out + 44, 260, name);
}

uint32_t find_first(const std::string& pattern_win, uint32_t out, bool wide) {
    std::string full = vfs::full_path(pattern_win);
    size_t slash = full.find_last_of('\\');
    std::string dir_win = full.substr(0, slash);
    std::string pat = full.substr(slash + 1);
    std::string dir = vfs::to_host(dir_win);
    DIR* d = dir.empty() ? nullptr : opendir(dir.c_str());
    if (!d) {
        set_last_error(3);
        return INVALID_HANDLE;
    }
    auto fs = std::make_shared<FindState>();
    fs->dir = dir;
    // Windows treats "*.*" as "*"; matching is case-insensitive.
    if (pat == "*.*") pat = "*";
    while (dirent* e = readdir(d)) {
        if (fnmatch(pat.c_str(), e->d_name, FNM_CASEFOLD) == 0) fs->names.push_back(e->d_name);
    }
    closedir(d);
    if (fs->names.empty()) {
        set_last_error(2);
        return INVALID_HANDLE;
    }
    fill_find_data(out, dir, fs->names[0], wide);
    fs->pos = 1;
    return kobj::add(fs);
}

uint32_t find_next(uint32_t h, uint32_t out, bool wide) {
    auto fs = kobj::get_as<FindState>(h);
    if (!fs) {
        set_last_error(6);
        return 0;
    }
    if (fs->pos >= fs->names.size()) {
        set_last_error(18);  // ERROR_NO_MORE_FILES
        return 0;
    }
    fill_find_data(out, fs->dir, fs->names[fs->pos++], wide);
    return 1;
}

uint32_t get_attrs(const std::string& win) {
    std::string host = vfs::to_host(win);
    struct stat st;
    if (host.empty() || stat(host.c_str(), &st) != 0) {
        set_last_error(2);
        return INVALID_HANDLE;
    }
    return attrs_of(st);
}

}  // namespace

HLE(kernel32, CreateFileW) { RET_STD(7, open_file(GWSTR(ARG(0)), ARG(1), ARG(4))); }
HLE(kernel32, CreateFileA) { RET_STD(7, open_file(GSTR(ARG(0)), ARG(1), ARG(4))); }

HLE(kernel32, OpenFile) {
    // Legacy API (fmod): (lpFileName, lpReOpenBuff, uStyle). OF_EXIST = 0x4000
    std::string name = GSTR(ARG(0));
    uint32_t style = ARG(2);
    if (style & 0x4000) {
        RET_STD(3, vfs::to_host(name).empty() ? 0xFFFFFFFFu : 1);
    }
    uint32_t access = (style & 3) ? 0xC0000000u : 0x80000000u;
    RET_STD(3, open_file(name, access, (style & 0x1000) ? 2 : 3));
}

HLE(kernel32, CloseHandle) {
    uint32_t h = ARG(0);
    if (h >= 0xFFFFFFF4u) RET_STD(1, 1);
    if (!kobj::close(h)) {
        set_last_error(6);
        RET_STD(1, 0);
    }
    RET_STD(1, 1);
}

HLE(kernel32, ReadFile) {
    // (hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped)
    auto f = get_file(ARG(0));
    if (!f) {
        set_last_error(6);
        RET_STD(5, 0);
    }
    uint32_t buf = ARG(1), n = ARG(2);
    if (ARG(4)) {
        uint64_t off = G32(ARG(4) + 8) | ((uint64_t)G32(ARG(4) + 12) << 32);
        lseek(f->fd, (off_t)off, SEEK_SET);
    }
    uint32_t total = 0;
    while (total < n) {
        ssize_t r = ::read(f->fd, g_mem + buf + total, n - total);
        if (r <= 0) break;
        total += (uint32_t)r;
    }
    if (ARG(3)) G32(ARG(3)) = total;
    if (ARG(4)) {
        G32(ARG(4) + 0) = 0;  // Internal (status)
        G32(ARG(4) + 4) = total;
        if (G32(ARG(4) + 16)) {
            if (auto e = kobj::get_as<kobj::Event>(G32(ARG(4) + 16))) {
                std::lock_guard<std::mutex> l(kobj::wait_lock());
                e->state = true;
            }
            kobj::notify_all();
        }
    }
    RET_STD(5, 1);
}

HLE(kernel32, WriteFile) {
    auto f = get_file(ARG(0));
    if (!f) {
        set_last_error(6);
        RET_STD(5, 0);
    }
    uint32_t buf = ARG(1), n = ARG(2);
    if (ARG(4)) {
        uint64_t off = G32(ARG(4) + 8) | ((uint64_t)G32(ARG(4) + 12) << 32);
        lseek(f->fd, (off_t)off, SEEK_SET);
    }
    ssize_t r = ::write(f->fd, g_mem + buf, n);
    if (ARG(3)) G32(ARG(3)) = r > 0 ? (uint32_t)r : 0;
    RET_STD(5, r >= 0 ? 1 : 0);
}

HLE(kernel32, SetFilePointer) {
    // (hFile, lDistanceToMove, lpDistanceToMoveHigh, dwMoveMethod)
    auto f = get_file(ARG(0));
    if (!f) {
        set_last_error(6);
        RET_STD(4, 0xFFFFFFFFu);
    }
    int64_t dist = (int32_t)ARG(1);
    if (ARG(2)) dist = (int64_t)(((uint64_t)G32(ARG(2)) << 32) | ARG(1));
    int whence = ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END;
    off_t r = lseek(f->fd, (off_t)dist, whence);
    if (r < 0) {
        set_last_error(131);
        RET_STD(4, 0xFFFFFFFFu);
    }
    if (ARG(2)) G32(ARG(2)) = (uint32_t)((uint64_t)r >> 32);
    set_last_error(0);
    RET_STD(4, (uint32_t)r);
}

HLE(kernel32, SetEndOfFile) {
    auto f = get_file(ARG(0));
    if (!f) RET_STD(1, 0);
    off_t pos = lseek(f->fd, 0, SEEK_CUR);
    RET_STD(1, ftruncate(f->fd, pos) == 0 ? 1 : 0);
}

HLE(kernel32, FlushFileBuffers) { RET_STD(1, 1); }

HLE(kernel32, GetFileSize) {
    auto f = get_file(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0) {
        set_last_error(6);
        RET_STD(2, 0xFFFFFFFFu);
    }
    if (ARG(1)) G32(ARG(1)) = (uint32_t)((uint64_t)st.st_size >> 32);
    RET_STD(2, (uint32_t)st.st_size);
}

HLE(kernel32, GetFileSizeEx) {
    auto f = get_file(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0) {
        set_last_error(6);
        RET_STD(2, 0);
    }
    G32(ARG(1)) = (uint32_t)st.st_size;
    G32(ARG(1) + 4) = (uint32_t)((uint64_t)st.st_size >> 32);
    RET_STD(2, 1);
}

HLE(kernel32, GetFileType) {
    uint32_t h = ARG(0);
    if (h >= 0xFFFFFFF4u) RET_STD(1, 2);  // FILE_TYPE_CHAR
    RET_STD(1, get_file(h) ? 1 : 0);      // FILE_TYPE_DISK
}

HLE(kernel32, GetFileInformationByHandle) {
    auto f = get_file(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0) RET_STD(2, 0);
    uint32_t o = ARG(1);
    memset(g_mem + o, 0, 52);
    G32(o) = attrs_of(st);
    uint64_t ft = to_filetime(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec);
    for (int k = 0; k < 3; k++) {
        G32(o + 4 + 8 * k) = (uint32_t)ft;
        G32(o + 8 + 8 * k) = (uint32_t)(ft >> 32);
    }
    G32(o + 28) = (uint32_t)st.st_dev;
    G32(o + 32) = (uint32_t)((uint64_t)st.st_size >> 32);
    G32(o + 36) = (uint32_t)st.st_size;
    G32(o + 40) = (uint32_t)st.st_nlink;
    G32(o + 44) = (uint32_t)((uint64_t)st.st_ino >> 32);
    G32(o + 48) = (uint32_t)st.st_ino;
    RET_STD(2, 1);
}

HLE(kernel32, DeviceIoControl) {
    set_last_error(1);  // ERROR_INVALID_FUNCTION
    RET_STD(8, 0);
}

HLE(kernel32, GetFileAttributesW) { RET_STD(1, get_attrs(GWSTR(ARG(0)))); }
HLE(kernel32, GetFileAttributesA) { RET_STD(1, get_attrs(GSTR(ARG(0)))); }

static uint32_t set_attrs(const std::string& win, uint32_t attrs) {
    std::string host = vfs::to_host(win);
    if (host.empty()) {
        set_last_error(2);
        return 0;
    }
    struct stat st;
    if (stat(host.c_str(), &st) == 0) {
        mode_t m = st.st_mode;
        if (attrs & 1) m &= ~(S_IWUSR | S_IWGRP | S_IWOTH);
        else m |= S_IWUSR;
        chmod(host.c_str(), m);
    }
    return 1;
}
HLE(kernel32, SetFileAttributesW) { RET_STD(2, set_attrs(GWSTR(ARG(0)), ARG(1))); }
HLE(kernel32, SetFileAttributesA) { RET_STD(2, set_attrs(GSTR(ARG(0)), ARG(1))); }

static uint32_t delete_file(const std::string& win) {
    std::string host = vfs::to_host(win);
    if (host.empty() || unlink(host.c_str()) != 0) {
        set_last_error(2);
        return 0;
    }
    return 1;
}
HLE(kernel32, DeleteFileW) { RET_STD(1, delete_file(GWSTR(ARG(0)))); }
HLE(kernel32, DeleteFileA) { RET_STD(1, delete_file(GSTR(ARG(0)))); }

static uint32_t create_dir(const std::string& win) {
    std::string host = vfs::to_host(win, true);
    if (host.empty()) {
        set_last_error(3);
        return 0;
    }
    if (mkdir(host.c_str(), 0755) != 0) {
        set_last_error(errno == EEXIST ? 183 : 3);
        return 0;
    }
    return 1;
}
HLE(kernel32, CreateDirectoryW) { RET_STD(2, create_dir(GWSTR(ARG(0)))); }
HLE(kernel32, CreateDirectoryA) { RET_STD(2, create_dir(GSTR(ARG(0)))); }

static uint32_t remove_dir(const std::string& win) {
    std::string host = vfs::to_host(win);
    if (host.empty() || rmdir(host.c_str()) != 0) {
        set_last_error(errno_to_win(errno));
        return 0;
    }
    return 1;
}
HLE(kernel32, RemoveDirectoryW) { RET_STD(1, remove_dir(GWSTR(ARG(0)))); }
HLE(kernel32, RemoveDirectoryA) { RET_STD(1, remove_dir(GSTR(ARG(0)))); }

static uint32_t copy_file(const std::string& from, const std::string& to, bool fail_if_exists) {
    std::string src = vfs::to_host(from);
    std::string dst = vfs::to_host(to, true);
    if (src.empty() || dst.empty()) {
        set_last_error(2);
        return 0;
    }
    struct stat st;
    if (fail_if_exists && stat(dst.c_str(), &st) == 0) {
        set_last_error(80);
        return 0;
    }
    FILE* in = fopen(src.c_str(), "rb");
    FILE* out = in ? fopen(dst.c_str(), "wb") : nullptr;
    if (!in || !out) {
        if (in) fclose(in);
        set_last_error(5);
        return 0;
    }
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    return 1;
}
HLE(kernel32, CopyFileW) { RET_STD(3, copy_file(GWSTR(ARG(0)), GWSTR(ARG(1)), ARG(2) != 0)); }
HLE(kernel32, CopyFileA) { RET_STD(3, copy_file(GSTR(ARG(0)), GSTR(ARG(1)), ARG(2) != 0)); }

static uint32_t move_file(const std::string& from, const std::string& to) {
    std::string src = vfs::to_host(from);
    std::string dst = vfs::to_host(to, true);
    if (src.empty() || dst.empty() || rename(src.c_str(), dst.c_str()) != 0) {
        set_last_error(2);
        return 0;
    }
    return 1;
}
HLE(kernel32, MoveFileW) { RET_STD(2, move_file(GWSTR(ARG(0)), GWSTR(ARG(1)))); }
HLE(kernel32, MoveFileA) { RET_STD(2, move_file(GSTR(ARG(0)), GSTR(ARG(1)))); }

HLE(kernel32, FindFirstFileW) { RET_STD(2, find_first(GWSTR(ARG(0)), ARG(1), true)); }
HLE(kernel32, FindFirstFileA) { RET_STD(2, find_first(GSTR(ARG(0)), ARG(1), false)); }
HLE(kernel32, FindNextFileW) { RET_STD(2, find_next(ARG(0), ARG(1), true)); }
HLE(kernel32, FindNextFileA) { RET_STD(2, find_next(ARG(0), ARG(1), false)); }
HLE(kernel32, FindClose) { RET_STD(1, kobj::close(ARG(0)) ? 1 : 0); }

HLE(kernel32, GetCurrentDirectoryW) {
    RET_STD(2, vfs::write_wstr(ARG(1), ARG(0), vfs::cwd()));
}
HLE(kernel32, SetCurrentDirectoryW) {
    std::string p = GWSTR(ARG(0));
    bool ok = vfs::set_cwd(p);
    LOG("SetCurrentDirectory(%s) -> %d", p.c_str(), ok);
    RET_STD(1, ok ? 1 : 0);
}
HLE(kernel32, SetCurrentDirectoryA) { RET_STD(1, vfs::set_cwd(GSTR(ARG(0))) ? 1 : 0); }

static uint32_t full_path_name(Ctx* c, const std::string& in, uint32_t cap, uint32_t buf, uint32_t file_part, bool wide) {
    std::string full = vfs::full_path(in);
    uint32_t n = wide ? vfs::write_wstr(buf, cap, full) : vfs::write_str(buf, cap, full);
    if (n <= full.size() && file_part) {
        size_t s = full.find_last_of('\\');
        G32(file_part) = buf + (uint32_t)(s + 1) * (wide ? 2 : 1);
    }
    return n;
}
HLE(kernel32, GetFullPathNameW) { RET_STD(4, full_path_name(c, GWSTR(ARG(0)), ARG(1), ARG(2), ARG(3), true)); }
HLE(kernel32, GetFullPathNameA) { RET_STD(4, full_path_name(c, GSTR(ARG(0)), ARG(1), ARG(2), ARG(3), false)); }

HLE(kernel32, GetDriveTypeA) { RET_STD(1, 3); }  // DRIVE_FIXED

// ---- file mappings ------------------------------------------------------------------------
HLE(kernel32, CreateFileMappingA) {
    // (hFile, attrs, flProtect, dwMaximumSizeHigh, dwMaximumSizeLow, lpName)
    std::string name = GSTR(ARG(5));
    if (!name.empty()) {
        if (auto existing = kobj::find_named(name)) {
            set_last_error(183);
            RET_STD(6, kobj::add(existing));
        }
    }
    auto m = std::make_shared<Mapping>();
    m->name = name;
    uint32_t size = ARG(4);
    if (ARG(0) != INVALID_HANDLE) {
        auto f = get_file(ARG(0));
        if (!f) RET_STD(6, 0);
        struct stat st;
        fstat(f->fd, &st);
        if (!size) size = (uint32_t)st.st_size;
        m->guest = mem::virtual_alloc(0, size, mem::MEM_RESERVE_ | mem::MEM_COMMIT_, 4);
        pread(f->fd, g_mem + m->guest, size, 0);
    } else {
        m->guest = mem::virtual_alloc(0, size, mem::MEM_RESERVE_ | mem::MEM_COMMIT_, 4);
    }
    m->size = size;
    set_last_error(0);
    RET_STD(6, kobj::add(m));
}
HLE(kernel32, OpenFileMappingA) {
    auto o = kobj::find_named(GSTR(ARG(2)));
    if (!o) {
        set_last_error(2);
        RET_STD(3, 0);
    }
    RET_STD(3, kobj::add(o));
}
HLE(kernel32, MapViewOfFile) {
    // (hFileMappingObject, dwDesiredAccess, dwFileOffsetHigh, dwFileOffsetLow, dwNumberOfBytesToMap)
    auto m = kobj::get_as<Mapping>(ARG(0));
    if (!m) RET_STD(5, 0);
    RET_STD(5, m->guest + ARG(3));
}
HLE(kernel32, UnmapViewOfFile) { RET_STD(1, 1); }
