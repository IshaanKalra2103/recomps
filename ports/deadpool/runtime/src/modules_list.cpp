// The recompiled guest modules linked into this executable (tables from generated/*/table.cpp).
#include "module_table.h"

extern "C" const ModuleTable mod_dp, mod_pxloader, mod_pxcore, mod_pxcooking, mod_pxext, mod_pxdevice,
    mod_apexfw, mod_apexcloth, mod_apexdestr, mod_apexrel, mod_bink, mod_fmod;

extern const ModuleTable* const g_module_tables[] = {
    &mod_dp,     &mod_pxloader, &mod_pxcore,    &mod_pxcooking, &mod_pxext, &mod_pxdevice,
    &mod_apexfw, &mod_apexcloth, &mod_apexdestr, &mod_apexrel,   &mod_bink,  &mod_fmod,
};
extern const size_t g_module_table_count = sizeof(g_module_tables) / sizeof(g_module_tables[0]);
