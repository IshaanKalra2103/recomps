"""PE image loading for the recompiler: section mapping, relocations, imports, exports."""
from __future__ import annotations

from dataclasses import dataclass, field

import pefile


@dataclass
class Section:
    name: str
    va: int  # absolute virtual address (at the chosen load base)
    size: int  # virtual size
    executable: bool
    writable: bool


@dataclass
class Import:
    dll: str  # lower-case dll name, e.g. "kernel32.dll"
    name: str  # symbol name or "#<ordinal>"
    iat_va: int  # absolute address of the IAT slot
    delay: bool = False  # delay-load import (resolved at run time by the module's own helper)


@dataclass
class Image:
    path: str
    name: str  # lower-case module file name
    base: int  # load base (may differ from preferred base after rebasing)
    preferred_base: int
    size: int
    entry: int
    is_dll: bool
    sections: list[Section]
    data: bytearray  # whole image, indexed by RVA, already relocated to `base`
    relocs: dict[int, int] = field(default_factory=dict)  # slot va -> target va (HIGHLOW)
    imports: list[Import] = field(default_factory=list)
    exports: dict[str, int] = field(default_factory=dict)  # name or "#ord" -> va
    tls_callbacks: list[int] = field(default_factory=list)

    def contains(self, va: int) -> bool:
        return self.base <= va < self.base + self.size

    def section_of(self, va: int) -> Section | None:
        for s in self.sections:
            if s.va <= va < s.va + s.size:
                return s
        return None

    def is_code(self, va: int) -> bool:
        s = self.section_of(va)
        return s is not None and s.executable

    def read(self, va: int, n: int) -> bytes:
        off = va - self.base
        return bytes(self.data[off:off + n])

    def u32(self, va: int) -> int:
        off = va - self.base
        return int.from_bytes(self.data[off:off + 4], "little")

    def u8(self, va: int) -> int:
        return self.data[va - self.base]


def load(path: str, base: int | None = None) -> Image:
    pe = pefile.PE(path, fast_load=False)
    oh = pe.OPTIONAL_HEADER
    pref = oh.ImageBase
    base = pref if base is None else base
    delta = (base - pref) & 0xFFFFFFFF

    data = bytearray(oh.SizeOfImage)
    hdr = pe.get_data(0, oh.SizeOfHeaders)
    data[: len(hdr)] = hdr
    sections = []
    for s in pe.sections:
        raw = s.get_data()[: max(s.Misc_VirtualSize, 0) or s.SizeOfRawData]
        raw = raw[: s.SizeOfRawData]
        data[s.VirtualAddress : s.VirtualAddress + len(raw)] = raw
        sections.append(
            Section(
                name=s.Name.rstrip(b"\0").decode(errors="replace"),
                va=base + s.VirtualAddress,
                size=max(s.Misc_VirtualSize, s.SizeOfRawData),
                executable=bool(s.Characteristics & 0x20000000),
                writable=bool(s.Characteristics & 0x80000000),
            )
        )

    img = Image(
        path=path,
        name=path.replace("\\", "/").split("/")[-1].lower(),
        base=base,
        preferred_base=pref,
        size=oh.SizeOfImage,
        entry=base + oh.AddressOfEntryPoint if oh.AddressOfEntryPoint else 0,
        is_dll=bool(pe.FILE_HEADER.Characteristics & 0x2000),
        sections=sections,
        data=data,
    )

    # Relocations: apply the delta and remember every slot -> target.
    for block in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for e in block.entries:
            if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                rva = e.rva
                v = int.from_bytes(data[rva : rva + 4], "little")
                v = (v + delta) & 0xFFFFFFFF
                data[rva : rva + 4] = v.to_bytes(4, "little")
                img.relocs[base + rva] = v
            elif e.type != 0:
                raise ValueError(f"unsupported reloc type {e.type} in {path}")

    for imp in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        dll = imp.dll.decode().lower()
        for i in imp.imports:
            name = i.name.decode() if i.name else f"#{i.ordinal}"
            img.imports.append(Import(dll, name, (i.address - pref + base) & 0xFFFFFFFF))
    for imp in getattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT", []):
        dll = imp.dll.decode().lower()
        for i in imp.imports:
            name = i.name.decode() if i.name else f"#{i.ordinal}"
            img.imports.append(Import(dll, name, (i.address - pref + base) & 0xFFFFFFFF, delay=True))

    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        for e in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            if e.forwarder:
                continue
            va = base + e.address
            if e.name:
                img.exports[e.name.decode()] = va
            img.exports[f"#{e.ordinal}"] = va

    if hasattr(pe, "DIRECTORY_ENTRY_TLS"):
        cb = pe.DIRECTORY_ENTRY_TLS.struct.AddressOfCallBacks
        if cb:
            cb = (cb + delta) & 0xFFFFFFFF
            while True:
                v = img.u32(cb)
                if not v:
                    break
                img.tls_callbacks.append(v)
                cb += 4
    return img
