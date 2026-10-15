"""Project layout: which guest modules are recompiled, where they load, what is HLE'd."""
from __future__ import annotations

import re
from dataclasses import dataclass


@dataclass(frozen=True)
class ModuleCfg:
    file: str  # file name inside Binaries/
    base: int  # guest load base (relocations are applied for it)
    prefix: str  # short identifier used in generated file names


# Modules we statically recompile. DP.exe keeps its preferred base; DLLs get distinct bases
# so every guest code address in the process is unique.
MODULES = [
    ModuleCfg("DP.exe", 0x00400000, "dp"),
    ModuleCfg("PhysXLoader.dll", 0x20000000, "pxloader"),
    ModuleCfg("PhysXCore.dll", 0x20100000, "pxcore"),
    ModuleCfg("PhysXCooking.dll", 0x20500000, "pxcooking"),
    ModuleCfg("PhysXExtensions.dll", 0x20600000, "pxext"),
    ModuleCfg("PhysXDevice.dll", 0x20700000, "pxdevice"),
    ModuleCfg("ApexFrameworkSHIPPING_x86.dll", 0x20800000, "apexfw"),
    ModuleCfg("APEX_ClothingSHIPPING_x86.dll", 0x20900000, "apexcloth"),
    ModuleCfg("APEX_DestructibleSHIPPING_x86.dll", 0x20A00000, "apexdestr"),
    ModuleCfg("APEX_release.dll", 0x20B00000, "apexrel"),
    ModuleCfg("binkw32.dll", 0x21000000, "bink"),
    ModuleCfg("fmodex.dll", 0x21200000, "fmod"),
]

# Calls that never return (used by the analyzer to stop decoding after them).
NORETURN = {
    "kernel32.dll!ExitProcess", "kernel32.dll!ExitThread", "kernel32.dll!TerminateProcess",
    "kernel32.dll!FatalAppExitA",
    "msvcr100.dll!_CxxThrowException", "msvcr100.dll!exit", "msvcr100.dll!_exit",
    "msvcr100.dll!_invoke_watson", "msvcr100.dll!?terminate@@YAXXZ", "msvcr100.dll!_amsg_exit",
    "msvcr90.dll!_CxxThrowException", "msvcr90.dll!exit", "msvcr90.dll!_exit",
    "msvcr90.dll!?terminate@@YAXXZ", "msvcr90.dll!_amsg_exit", "msvcr90.dll!_invoke_watson",
}

# Address ranges inside executable sections that are data (never decode as code).
DATA_RANGES = {
    "dp.exe": [(0x01924018, 0x01933658)],  # Steam CEG table in .flt
}


def hle_symbol(dll: str, name: str) -> str:
    """Host symbol implementing an imported function: hle_<dll>_<name>."""
    stem = dll.lower().rsplit(".", 1)[0]
    stem = re.sub(r"[^0-9a-zA-Z]", "_", stem)
    if name.startswith("#"):
        clean = "ord" + name[1:]
    else:
        clean = re.sub(r"[^0-9a-zA-Z_]", "_", name)
    return f"hle_{stem}__{clean}"
