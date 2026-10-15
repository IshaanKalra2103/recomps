// steam_api.dll: the game runs offline without Steam. Init succeeds; interface accessors
// return null until we know which interfaces (and vtable slots) the game really uses.
#include "hle.h"

HLE(steam_api, SteamAPI_RestartAppIfNecessary) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_Init) {
    LOG("SteamAPI_Init -> true (offline)");
    RET_CDECL(1);
}
HLE(steam_api, SteamAPI_Shutdown) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_RunCallbacks) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_RegisterCallback) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_UnregisterCallback) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_RegisterCallResult) { RET_CDECL(0); }
HLE(steam_api, SteamAPI_UnregisterCallResult) { RET_CDECL(0); }
