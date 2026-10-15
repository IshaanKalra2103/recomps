// Tables emitted by the recompiler for each guest module (generated/<prefix>/table.cpp).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "recomp.h"

struct FnEntry {
    uint32_t addr;
    GuestFn fn;
};

struct ImportEntry {
    uint32_t iat;        // IAT slot (guest address)
    const char* dll;     // lower-case dll name
    const char* name;    // symbol or "#ordinal"
    GuestFn hle;         // host implementation, or nullptr when bound to a recompiled module
    uint32_t export_va;  // guest address of the export when bound to a recompiled module
};

struct ModuleTable {
    const char* file;
    uint32_t base;
    uint32_t entry;
    const FnEntry* fns;
    size_t nfns;
    const ImportEntry* imports;
    size_t nimports;
};
