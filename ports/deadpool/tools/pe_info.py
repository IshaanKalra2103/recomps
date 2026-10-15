"""Summarise a PE image: sections, entropy, imports, exports, TLS, relocs, Rich header.

usage: uv run python -I tools/pe_info.py <file.exe|dll> [--imports]
"""
import math
import sys
from collections import Counter

import pefile


def entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = Counter(data)
    n = len(data)
    return -sum(c / n * math.log2(c / n) for c in counts.values())


def main() -> None:
    path = sys.argv[1]
    show_imports = "--imports" in sys.argv
    pe = pefile.PE(path)
    oh = pe.OPTIONAL_HEADER
    fh = pe.FILE_HEADER
    print(f"file: {path}")
    print(f"machine=0x{fh.Machine:x} chars=0x{fh.Characteristics:x} "
          f"dllchars=0x{oh.DllCharacteristics:x} subsystem={oh.Subsystem}")
    print(f"imagebase=0x{oh.ImageBase:08x} entry=0x{oh.ImageBase + oh.AddressOfEntryPoint:08x} "
          f"sizeofimage=0x{oh.SizeOfImage:x} linker={oh.MajorLinkerVersion}.{oh.MinorLinkerVersion}")
    print("sections:")
    for s in pe.sections:
        name = s.Name.rstrip(b"\0").decode(errors="replace")
        data = s.get_data()
        print(f"  {name:8s} va=0x{oh.ImageBase + s.VirtualAddress:08x} vsz=0x{s.Misc_VirtualSize:08x} "
              f"rsz=0x{s.SizeOfRawData:08x} chars=0x{s.Characteristics:08x} H={entropy(data):.2f}")
    rich = pe.parse_rich_header()
    if rich:
        ids = rich["values"]
        comps = sorted({(ids[i] >> 16, ids[i] & 0xFFFF) for i in range(0, len(ids), 2)})
        print("rich (prodid, build):", comps[:40])
    if hasattr(pe, "DIRECTORY_ENTRY_TLS"):
        tls = pe.DIRECTORY_ENTRY_TLS.struct
        print(f"TLS: callbacks@0x{tls.AddressOfCallBacks:08x} index@0x{tls.AddressOfIndex:08x}")
    relocs = getattr(pe, "DIRECTORY_ENTRY_BASERELOC", [])
    print(f"reloc blocks: {len(relocs)} entries: {sum(len(b.entries) for b in relocs)}")
    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        exps = pe.DIRECTORY_ENTRY_EXPORT.symbols
        print(f"exports: {len(exps)}")
        for e in exps[:15]:
            print(f"   {e.ordinal} {e.name}")
    total = 0
    for imp in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        names = [(i.name.decode() if i.name else f"#{i.ordinal}") for i in imp.imports]
        total += len(names)
        print(f"import {imp.dll.decode()}: {len(names)}")
        if show_imports:
            print("    " + " ".join(sorted(names)))
    for imp in getattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT", []):
        names = [(i.name.decode() if i.name else f"#{i.ordinal}") for i in imp.imports]
        total += len(names)
        print(f"delay-import {imp.dll.decode()}: {len(names)}")
        if show_imports:
            print("    " + " ".join(sorted(names)))
    print(f"total imports: {total}")


if __name__ == "__main__":
    main()
