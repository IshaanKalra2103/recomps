#include "loader.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <map>
#include <mutex>
#include <vector>

#include "dispatch.h"
#include "log.h"
#include "mem.h"
#include "thread.h"
#include "vfs.h"

extern const ModuleTable* const g_module_tables[];
extern const size_t g_module_table_count;

namespace loader {
namespace {

std::recursive_mutex g_lock;
std::string g_bin_dir;
std::map<std::string, Module*> g_modules;  // lower-case name -> module
std::map<std::string, uint32_t> g_data_imports;
uint32_t g_next_fake_base = 0x7E000000u;

std::string lower_base_name(const char* path) {
    std::string s(path);
    size_t p = s.find_last_of("\\/");
    if (p != std::string::npos) s = s.substr(p + 1);
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    if (s.find('.') == std::string::npos) s += ".dll";
    return s;
}

uint32_t& U32(uint32_t a) { return *(uint32_t*)(g_mem + a); }
uint16_t& U16(uint32_t a) { return *(uint16_t*)(g_mem + a); }

bool map_image(Module* m) {
    std::string path = g_bin_dir + "/" + m->table->file;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        LOG("cannot open module %s", path.c_str());
        return false;
    }
    std::vector<uint8_t> file;
    fseek(f, 0, SEEK_END);
    file.resize((size_t)ftell(f));
    fseek(f, 0, SEEK_SET);
    fread(file.data(), 1, file.size(), f);
    fclose(f);
    auto rd32 = [&](size_t o) { uint32_t v; memcpy(&v, &file[o], 4); return v; };
    auto rd16 = [&](size_t o) { uint16_t v; memcpy(&v, &file[o], 2); return v; };
    uint32_t nt = rd32(0x3C);
    uint16_t nsec = rd16(nt + 6);
    uint16_t optsz = rd16(nt + 20);
    uint32_t opt = nt + 24;
    uint32_t pref = rd32(opt + 0x1C);
    uint32_t size = rd32(opt + 0x38);
    uint32_t hdrs = rd32(opt + 0x3C);
    uint32_t base = m->table->base;
    if (!mem::map_fixed(base, size, m->name.c_str())) return false;
    memcpy(g_mem + base, file.data(), hdrs);
    uint32_t sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t va = rd32(sec + 12), rawsz = rd32(sec + 16), rawptr = rd32(sec + 20);
        uint32_t vsz = rd32(sec + 8);
        uint32_t n = rawsz < vsz || vsz == 0 ? rawsz : vsz;
        if (rawptr && n) memcpy(g_mem + base + va, &file[rawptr], n);
    }
    // Base relocations.
    uint32_t delta = base - pref;
    uint32_t rel_rva = rd32(opt + 0x60 + 5 * 8), rel_size = rd32(opt + 0x60 + 5 * 8 + 4);
    if (delta && rel_rva) {
        uint32_t p = base + rel_rva, end = p + rel_size;
        while (p < end) {
            uint32_t page = U32(p), bsz = U32(p + 4);
            if (!bsz) break;
            for (uint32_t e = p + 8; e < p + bsz; e += 2) {
                uint16_t ent = U16(e);
                if ((ent >> 12) == 3) U32(base + page + (ent & 0xFFF)) += delta;
            }
            p += bsz;
        }
    }
    m->base = base;
    m->size = size;
    m->entry = m->table->entry;
    m->is_dll = (rd16(nt + 22) & 0x2000) != 0;
    // Keep the PE header's ImageBase consistent with where we put it.
    U32(base + opt + 0x1C) = base;
    return true;
}

void resolve_imports(Module* m, Ctx* c) {
    const ModuleTable* t = m->table;
    for (size_t i = 0; i < t->nimports; i++) {
        const ImportEntry& ie = t->imports[i];
        uint32_t value = 0;
        auto d = g_data_imports.find(std::string(ie.dll) + "!" + ie.name);
        if (d != g_data_imports.end()) {
            value = d->second;
        } else if (ie.hle) {
            value = dispatch::thunk_for(ie.dll, ie.name, ie.hle);
        } else {
            if (!load_library(ie.dll, c)) LOG("%s: failed to load dependency %s", m->name.c_str(), ie.dll);
            value = ie.export_va;
        }
        U32(ie.iat) = value;
    }
}

Module* fake_module(const std::string& name) {
    Module* m = new Module();
    m->name = name;
    m->base = g_next_fake_base;
    g_next_fake_base += 0x10000;
    m->size = 0x1000;
    m->loaded = true;
    m->is_dll = true;
    // A minimal header so code peeking at "MZ" sees something sane.
    mem::map_fixed(m->base, 0x1000, name.c_str());
    g_mem[m->base] = 'M';
    g_mem[m->base + 1] = 'Z';
    g_modules[name] = m;
    return m;
}

}  // namespace

void init(const std::string& bin_dir) {
    g_bin_dir = bin_dir;
    for (size_t i = 0; i < g_module_table_count; i++) {
        const ModuleTable* t = g_module_tables[i];
        Module* m = new Module();
        m->table = t;
        m->name = lower_base_name(t->file);
        g_modules[m->name] = m;
        dispatch::add_module_functions(t);
    }
}

void register_data_import(const char* dll, const char* name, uint32_t addr) {
    g_data_imports[std::string(dll) + "!" + name] = addr;
}

uint32_t load_library(const char* path, Ctx* c) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    std::string name = lower_base_name(path);
    auto it = g_modules.find(name);
    Module* m;
    if (it == g_modules.end()) {
        // Not a recompiled module: emulated system DLL if we implement anything from it.
        if (!dispatch::has_hle_dll(name.c_str())) {
            LOG("LoadLibrary(%s): not available", path);
            return 0;
        }
        m = fake_module(name);
        LOG("LoadLibrary(%s) -> emulated %08x", path, m->base);
        return m->base;
    }
    m = it->second;
    if (m->loaded) {
        m->refcount++;
        return m->base;
    }
    if (!m->table) return m->base;
    if (!map_image(m)) return 0;
    m->loaded = true;
    m->refcount = 1;
    LOG("loaded %s at %08x (entry %08x)", m->table->file, m->base, m->entry);
    resolve_imports(m, c);
    if (m->is_dll && m->entry) {
        uint32_t ok = call_guest(c, m->entry, {m->base, 1 /* DLL_PROCESS_ATTACH */, 0}, CallConv::Stdcall);
        LOG("%s DllMain -> %u", m->table->file, ok);
    }
    return m->base;
}

uint32_t get_module_handle(const char* path) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    if (!path) return exe() ? exe()->base : 0;
    std::string name = lower_base_name(path);
    auto it = g_modules.find(name);
    if (it != g_modules.end() && it->second->loaded) return it->second->base;
    if (it == g_modules.end() && dispatch::has_hle_dll(name.c_str())) return fake_module(name)->base;
    return 0;
}

Module* by_handle(uint32_t h) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    for (auto& kv : g_modules)
        if (kv.second->loaded && kv.second->base == h) return kv.second;
    return nullptr;
}

Module* exe() {
    for (auto& kv : g_modules)
        if (kv.second->table && !kv.second->is_dll && kv.second->loaded) return kv.second;
    auto it = g_modules.find("dp.exe");
    return it == g_modules.end() ? nullptr : it->second;
}

uint32_t get_proc_address(uint32_t hmod, const char* name, bool by_ordinal, uint32_t ordinal) {
    Module* m = by_handle(hmod);
    if (!m) return 0;
    if (!m->table) {
        char ord[16];
        if (by_ordinal) snprintf(ord, sizeof ord, "#%u", ordinal);
        return dispatch::find_hle(m->name.c_str(), by_ordinal ? ord : name);
    }
    // Walk the guest image's export directory.
    uint32_t base = m->base;
    uint32_t nt = base + U32(base + 0x3C);
    uint32_t exp_rva = U32(nt + 24 + 0x60), exp_size = U32(nt + 24 + 0x64);
    if (!exp_rva) return 0;
    uint32_t ed = base + exp_rva;
    uint32_t ord_base = U32(ed + 16), nfuncs = U32(ed + 20), nnames = U32(ed + 24);
    uint32_t funcs = base + U32(ed + 28), names = base + U32(ed + 32), ords = base + U32(ed + 36);
    uint32_t idx = 0xFFFFFFFFu;
    if (by_ordinal) {
        idx = ordinal - ord_base;
    } else {
        for (uint32_t i = 0; i < nnames; i++) {
            if (strcmp((const char*)g_mem + base + U32(names + 4 * i), name) == 0) {
                idx = U16(ords + 2 * i);
                break;
            }
        }
    }
    if (idx >= nfuncs) return 0;
    uint32_t rva = U32(funcs + 4 * idx);
    if (rva >= exp_rva && rva < exp_rva + exp_size) {
        LOG("GetProcAddress: forwarded export %s not supported", (const char*)g_mem + base + rva);
        return 0;
    }
    return base + rva;
}

std::string module_file_name(uint32_t hmod) {
    Module* m = hmod ? by_handle(hmod) : exe();
    if (!m) return "";
    std::string fn = m->table ? m->table->file : m->name;
    if (!m->table) return "C:\\Windows\\System32\\" + fn;
    return vfs::game_root_win() + "\\Binaries\\" + fn;
}

}  // namespace loader
