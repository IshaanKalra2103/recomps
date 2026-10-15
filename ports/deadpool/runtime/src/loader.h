// Guest module loader: maps recompiled PE images into guest memory and resolves imports.
#pragma once

#include <stdint.h>

#include <string>

#include "module_table.h"

namespace loader {

struct Module {
    const ModuleTable* table = nullptr;  // null for emulated (HLE) system DLLs
    std::string name;                    // lower-case file name
    uint32_t base = 0, size = 0, entry = 0;
    bool loaded = false;
    bool is_dll = false;
    uint32_t refcount = 0;
};

void init(const std::string& bin_dir);
// LoadLibrary semantics: returns the module handle (base) or 0.
uint32_t load_library(const char* path, struct Ctx* c);
uint32_t get_module_handle(const char* name);  // nullptr name -> exe
uint32_t get_proc_address(uint32_t hmod, const char* name_or_ordinal, bool by_ordinal, uint32_t ordinal);
Module* by_handle(uint32_t hmod);
Module* exe();
std::string module_file_name(uint32_t hmod);  // Windows-style full path

// Imported data symbols (e.g. msvcr100!_acmdln) live in guest memory.
void register_data_import(const char* dll, const char* name, uint32_t guest_addr);

}  // namespace loader
