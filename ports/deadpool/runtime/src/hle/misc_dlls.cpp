// Small system DLLs: advapi32, shell32, ole32/oleaut32, gdi32, winmm timers, sockets,
// imm32, powrprof, wintrust, iphlpapi, msacm32, cudart, nvtt, d3dx9, steam_api.
#include <SDL3/SDL.h>
#include <mach/mach_time.h>
#include <string.h>
#include <uuid/uuid.h>

#include <chrono>
#include <map>
#include <thread>

#include <stdlib.h>

#include "hle.h"

// ---- advapi32: an empty registry (every lookup misses, writes are accepted) --------------
// RtlGenRandom (exported by name only as SystemFunction036): (RandomBuffer, RandomBufferLength).
HLE(advapi32, SystemFunction036) {
    if (ARG(1)) arc4random_buf(g_mem + ARG(0), ARG(1));
    RET_STD(2, 1);
}
HLE(advapi32, RegOpenKeyExW) { RET_STD(5, 2); }
HLE(advapi32, RegOpenKeyExA) {
    TRACE("RegOpenKeyExA(%s)", GSTR(ARG(1)).c_str());
    RET_STD(5, 2);
}
HLE(advapi32, RegOpenKeyA) { RET_STD(3, 2); }
HLE(advapi32, RegCreateKeyExW) {
    if (ARG(7)) G32(ARG(7)) = 0x80001000;
    if (ARG(8)) G32(ARG(8)) = 1;  // REG_CREATED_NEW_KEY
    RET_STD(9, 0);
}
HLE(advapi32, RegCreateKeyExA) {
    if (ARG(7)) G32(ARG(7)) = 0x80001000;
    if (ARG(8)) G32(ARG(8)) = 1;
    RET_STD(9, 0);
}
HLE(advapi32, RegQueryValueExW) { RET_STD(6, 2); }
HLE(advapi32, RegQueryValueExA) { RET_STD(6, 2); }
HLE(advapi32, RegSetValueExW) { RET_STD(6, 0); }
HLE(advapi32, RegSetValueExA) { RET_STD(6, 0); }
HLE(advapi32, RegCloseKey) { RET_STD(1, 0); }
HLE(advapi32, RegEnumKeyA) { RET_STD(4, 259); }
HLE(advapi32, GetUserNameW) {
    G32(ARG(1)) = 7;
    vfs::write_wstr(ARG(0), 16, "Player");
    RET_STD(2, 1);
}
HLE(advapi32, GetUserNameA) {
    G32(ARG(1)) = 7;
    vfs::write_str(ARG(0), 16, "Player");
    RET_STD(2, 1);
}
HLE(advapi32, InitializeSecurityDescriptor) {
    memset(g_mem + ARG(0), 0, 20);
    g_mem[ARG(0)] = 1;
    RET_STD(2, 1);
}
HLE(advapi32, SetSecurityDescriptorDacl) { RET_STD(4, 1); }

// ---- shell32 -------------------------------------------------------------------------------
HLE(shell32, SHGetFolderPathW) {
    // (hwnd, csidl, hToken, dwFlags, pszPath)
    uint32_t csidl = ARG(1) & 0xFF;
    std::string p;
    switch (csidl) {
        case 0x05: p = "C:\\Users\\Player\\Documents"; break;          // CSIDL_PERSONAL
        case 0x1A: p = "C:\\Users\\Player\\AppData\\Roaming"; break;   // CSIDL_APPDATA
        case 0x1C: p = "C:\\Users\\Player\\AppData\\Local"; break;     // CSIDL_LOCAL_APPDATA
        case 0x23: p = "C:\\ProgramData"; break;                      // CSIDL_COMMON_APPDATA
        case 0x2E: p = "C:\\Users\\Public\\Documents"; break;          // CSIDL_COMMON_DOCUMENTS
        case 0x10: p = "C:\\Users\\Player\\Desktop"; break;
        default: p = "C:\\Users\\Player"; break;
    }
    vfs::to_host(p + "\\x", true);  // make sure the directory exists on the host
    vfs::write_wstr(ARG(4), 260, p);
    LOG("SHGetFolderPath(%x) -> %s", csidl, p.c_str());
    RET_STD(5, 0);
}
HLE(shell32, ShellExecuteW) {
    LOG("ShellExecute(%s) ignored", GWSTR(ARG(2)).c_str());
    RET_STD(6, 2);
}
HLE(shell32, ShellExecuteA) {
    LOG("ShellExecute(%s) ignored", GSTR(ARG(2)).c_str());
    RET_STD(6, 2);
}

// ---- ole32 / oleaut32 ---------------------------------------------------------------------
HLE(ole32, CoInitializeEx) { RET_STD(2, 0); }
HLE(ole32, CoInitialize) { RET_STD(1, 0); }
HLE(ole32, CoUninitialize) { RET_STD(0, 0); }
HLE(ole32, CoSetProxyBlanket) { RET_STD(8, 0); }
HLE(ole32, CoCreateInstance) {
    // (rclsid, pUnkOuter, dwClsContext, riid, ppv) -- nothing is registered
    if (ARG(4)) G32(ARG(4)) = 0;
    RET_STD(5, 0x80040154u);  // REGDB_E_CLASSNOTREG
}
HLE(ole32, CoCreateGuid) {
    uuid_t u;
    uuid_generate(u);
    memcpy(g_mem + ARG(0), u, 16);
    RET_STD(1, 0);
}
HLE(ole32, CoTaskMemFree) {
    mem::gfree(ARG(0));
    RET_STD(1, 0);
}
HLE(ole32, CLSIDFromString) { RET_STD(2, 0x800401F3u); }
HLE(ole32, PropVariantClear) {
    memset(g_mem + ARG(0), 0, 16);
    RET_STD(1, 0);
}
HLE(oleaut32, SysAllocString) {
    std::string s = GWSTR(ARG(0));
    uint32_t n = (uint32_t)s.size();
    uint32_t p = mem::galloc(4 + (n + 1) * 2);
    G32(p) = n * 2;
    vfs::write_wstr(p + 4, n + 1, s);
    RET_STD(1, p + 4);
}
HLE(oleaut32, SysFreeString) {
    if (ARG(0)) mem::gfree(ARG(0) - 4);
    RET_STD(1, 0);
}

// ---- gdi32 (only what text measurement and bink's fallback blitter touch) ------------------
HLE(gdi32, CreateCompatibleDC) { RET_STD(1, 0x2100); }
HLE(gdi32, DeleteDC) { RET_STD(1, 1); }
HLE(gdi32, GetTextExtentPoint32W) {
    G32(ARG(3)) = ARG(2) * 8;
    G32(ARG(3) + 4) = 16;
    RET_STD(4, 1);
}
HLE(gdi32, GetDeviceCaps) {
    switch (ARG(1)) {
        case 12: RET_STD(2, 32);   // BITSPIXEL
        case 88: case 90: RET_STD(2, 96);  // LOGPIXELSX/Y
        case 116: RET_STD(2, 60);  // VREFRESH
        default: RET_STD(2, 0);
    }
}
HLE(gdi32, CreateCompatibleBitmap) { RET_STD(3, 0x2200); }
HLE(gdi32, CreateDIBSection) { RET_STD(6, 0); }
HLE(gdi32, DeleteObject) { RET_STD(1, 1); }
HLE(gdi32, SelectObject) { RET_STD(2, 0); }
HLE(gdi32, GetDIBits) { RET_STD(7, 0); }
HLE(gdi32, GetPixel) { RET_STD(3, 0); }
HLE(gdi32, SetPixel) { RET_STD(4, 0); }
HLE(gdi32, SetStretchBltMode) { RET_STD(2, 1); }
HLE(gdi32, StretchBlt) { RET_STD(11, 1); }

// ---- winmm timers (waveOut lives in audio code) -----------------------------------------------
HLE(winmm, timeBeginPeriod) { RET_STD(1, 0); }
HLE(winmm, timeEndPeriod) { RET_STD(1, 0); }
HLE(winmm, timeGetTime) { RET_STD(0, (uint32_t)SDL_GetTicks()); }
HLE(winmm, timeSetEvent) {
    LOG("timeSetEvent(%u ms) not supported", ARG(0));
    RET_STD(5, 0);
}
HLE(winmm, timeKillEvent) { RET_STD(1, 0); }
HLE(winmm, mciSendCommandA) { RET_STD(4, 1); }
HLE(winmm, waveInGetNumDevs) { RET_STD(0, 0); }

// ---- sockets: networking is offline -----------------------------------------------------------
#define SOCK_FAIL(n) RET_STD(n, 0xFFFFFFFFu)
#define WSOCK(name, n, ret)                       \
    HLE(wsock32, name) { RET_STD(n, ret); }       \
    HLE(ws2_32, name) { RET_STD(n, ret); }
HLE(wsock32, WSAStartup) {
    memset(g_mem + ARG(1), 0, 400);
    G16(ARG(1)) = 0x0202;
    G16(ARG(1) + 2) = 0x0202;
    RET_STD(2, 0);
}
HLE(ws2_32, WSAStartup) {
    memset(g_mem + ARG(1), 0, 400);
    G16(ARG(1)) = 0x0202;
    G16(ARG(1) + 2) = 0x0202;
    RET_STD(2, 0);
}
WSOCK(WSACleanup, 0, 0)
WSOCK(WSAGetLastError, 0, 10050)  // WSAENETDOWN
WSOCK(socket, 3, 0xFFFFFFFFu)
WSOCK(closesocket, 1, 0)
WSOCK(bind, 3, 0xFFFFFFFFu)
WSOCK(listen, 2, 0xFFFFFFFFu)
WSOCK(accept, 3, 0xFFFFFFFFu)
WSOCK(connect, 3, 0xFFFFFFFFu)
WSOCK(send, 4, 0xFFFFFFFFu)
WSOCK(recv, 4, 0xFFFFFFFFu)
WSOCK(select, 5, 0xFFFFFFFFu)
WSOCK(ioctlsocket, 3, 0xFFFFFFFFu)
WSOCK(setsockopt, 5, 0xFFFFFFFFu)
WSOCK(getsockopt, 5, 0xFFFFFFFFu)
WSOCK(gethostbyname, 1, 0)
WSOCK(gethostbyaddr, 3, 0)
WSOCK(inet_addr, 1, 0xFFFFFFFFu)
HLE(wsock32, htons) { RET_STD(1, __builtin_bswap16((uint16_t)ARG(0))); }
HLE(ws2_32, htons) { RET_STD(1, __builtin_bswap16((uint16_t)ARG(0))); }
HLE(wsock32, ntohs) { RET_STD(1, __builtin_bswap16((uint16_t)ARG(0))); }
HLE(wsock32, htonl) { RET_STD(1, __builtin_bswap32(ARG(0))); }
HLE(ws2_32, htonl) { RET_STD(1, __builtin_bswap32(ARG(0))); }
HLE(wsock32, ntohl) { RET_STD(1, __builtin_bswap32(ARG(0))); }
HLE(wsock32, sendto) { RET_STD(6, 0xFFFFFFFFu); }
HLE(wsock32, recvfrom) { RET_STD(6, 0xFFFFFFFFu); }
HLE(wsock32, getsockname) { RET_STD(3, 0xFFFFFFFFu); }
HLE(wsock32, gethostname) {
    vfs::write_str(ARG(0), ARG(1), "deadpool");
    RET_STD(2, 0);
}
HLE(wsock32, WSAAsyncGetHostByName) { RET_STD(5, 0); }
HLE(wsock32, WSACancelAsyncRequest) { RET_STD(1, 0); }
HLE(ws2_32, WSASendDisconnect) { RET_STD(2, 0xFFFFFFFFu); }
HLE(ws2_32, __WSAFDIsSet) { RET_STD(2, 0); }

// ---- imm32 / powrprof / wintrust / iphlpapi -------------------------------------------------
HLE(imm32, ImmGetContext) { RET_STD(1, 0); }
HLE(imm32, ImmReleaseContext) { RET_STD(2, 1); }
HLE(imm32, ImmCreateContext) { RET_STD(0, 0x3000); }
HLE(imm32, ImmDestroyContext) { RET_STD(1, 1); }
HLE(imm32, ImmAssociateContext) { RET_STD(2, 0); }
HLE(powrprof, CallNtPowerInformation) {
    // ProcessorInformation (11): PROCESSOR_POWER_INFORMATION per CPU (24 bytes)
    if (ARG(0) == 11 && ARG(3)) {
        uint32_t n = ARG(4) / 24;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t o = ARG(3) + 24 * i;
            G32(o + 0) = i;
            G32(o + 4) = 3200;
            G32(o + 8) = 3200;
            G32(o + 12) = 3200;
            G32(o + 16) = 0;
            G32(o + 20) = 0;
        }
    }
    RET_STD(5, 0);
}
HLE(wintrust, WinVerifyTrust) { RET_STD(3, 0); }
HLE(iphlpapi, GetAdaptersInfo) { RET_STD(2, 232); }  // ERROR_NO_DATA

// ---- msacm32 (fmod's ACM codec path): no codecs ---------------------------------------------
HLE(msacm32, acmFormatSuggest) { RET_STD(5, 512); }  // ACMERR_NOTPOSSIBLE
HLE(msacm32, acmStreamOpen) { RET_STD(8, 512); }
HLE(msacm32, acmStreamSize) { RET_STD(4, 512); }
HLE(msacm32, acmStreamPrepareHeader) { RET_STD(3, 512); }
HLE(msacm32, acmStreamUnprepareHeader) { RET_STD(3, 512); }
HLE(msacm32, acmStreamConvert) { RET_STD(3, 512); }

// ---- cudart: no CUDA device, so PhysX stays on its CPU path ---------------------------------
#define CUDA_ERR(name, n) HLE(cudart32_30_9, name) { RET_STD(n, 38); }  // cudaErrorNoDevice
HLE(cudart32_30_9, __cudaRegisterFatBinary) { RET_CDECL(0x00C0DA00); }
HLE(cudart32_30_9, __cudaUnregisterFatBinary) { RET_CDECL(0); }
HLE(cudart32_30_9, __cudaRegisterFunction) { RET_CDECL(0); }
HLE(cudart32_30_9, __cudaRegisterVar) { RET_CDECL(0); }
HLE(cudart32_30_9, __cudaRegisterTexture) { RET_CDECL(0); }
HLE(cudart32_30_9, __cudaRegisterShared) { RET_CDECL(0); }
HLE(cudart32_30_9, cudaGetErrorString) {
    static uint32_t s = 0;
    if (!s) s = mem::gstrdup("no CUDA-capable device is detected");
    RET_STD(1, s);
}
HLE(cudart32_30_9, cudaGetLastError) { RET_STD(0, 38); }
CUDA_ERR(cudaGetDeviceProperties, 2)
CUDA_ERR(cudaMalloc, 2)
CUDA_ERR(cudaMallocHost, 2)
CUDA_ERR(cudaFree, 1)
CUDA_ERR(cudaFreeHost, 1)
CUDA_ERR(cudaMemcpy, 4)
CUDA_ERR(cudaMemcpyAsync, 5)
CUDA_ERR(cudaMemcpyToSymbolAsync, 6)
CUDA_ERR(cudaMemset, 3)
CUDA_ERR(cudaConfigureCall, 8)
CUDA_ERR(cudaSetupArgument, 3)
CUDA_ERR(cudaLaunch, 1)
CUDA_ERR(cudaThreadSynchronize, 0)
CUDA_ERR(cudaStreamCreate, 1)
CUDA_ERR(cudaStreamDestroy, 1)
CUDA_ERR(cudaEventCreate, 1)
CUDA_ERR(cudaEventRecord, 2)
CUDA_ERR(cudaEventQuery, 1)
CUDA_ERR(cudaEventSynchronize, 1)
CUDA_ERR(cudaEventElapsedTime, 3)
CUDA_ERR(cudaBindTexture, 5)
CUDA_ERR(cudaUnbindTexture, 1)
HLE(cudart32_30_9, cudaCreateChannelDesc) {
    // Returns a 20-byte struct via hidden pointer (cdecl struct return): (ret*, x, y, z, w, kind)
    uint32_t r = ARG(0);
    for (int i = 0; i < 5; i++) G32(r + 4 * i) = ARG(1 + i);
    c->eax = r;
    c->esp += 4;
}

// ---- d3dx9: shaders come precompiled from the game's shader cache ---------------------------
HLE(d3dx9_43, D3DXCheckVersion) { RET_STD(2, 1); }
