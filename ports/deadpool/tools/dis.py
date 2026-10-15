"""Disassemble a range of a PE image (linear), marking relocs.

usage: uv run python -I tools/dis.py [--base HEX] <file> <va-hex> [count]
"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from iced_x86 import Decoder, Formatter, FormatterSyntax  # noqa: E402

from dprecomp import pe  # noqa: E402


def main() -> None:
    args = sys.argv[1:]
    base = None
    if args[0] == "--base":
        base = int(args[1], 16)
        args = args[2:]
    img = pe.load(args[0], base)
    va = int(args[1], 16)
    count = int(args[2]) if len(args) > 2 else 30
    fmt = Formatter(FormatterSyntax.INTEL)
    sec = img.section_of(va)
    data = img.read(va, sec.va + sec.size - va)
    dec = Decoder(32, data, ip=va)
    iat = {i.iat_va: f"{i.dll}!{i.name}" for i in img.imports}
    for _ in range(count):
        ins = dec.decode()
        rel = [hex(img.relocs[a]) for a in range(ins.ip, ins.next_ip) if a in img.relocs]
        note = ""
        if ins.memory_displacement in iat:
            note = "  ; " + iat[ins.memory_displacement]
        elif rel:
            note = "  ; reloc " + ",".join(rel)
        raw = img.read(ins.ip, ins.len).hex()
        print(f"{ins.ip:08x}  {raw:24s} {fmt.format(ins)}{note}")


if __name__ == "__main__":
    main()
