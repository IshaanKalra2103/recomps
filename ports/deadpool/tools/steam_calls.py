"""Find virtual calls made on Steam interface pointers right after SteamX() accessor calls.

For each `call [IAT steam_api!SteamX]`, follow the block forward to the first `call [reg+off]` /
`call reg` that uses a vtable slot loaded from the returned pointer, and report the slot and
the bytes pushed between the accessor and the method call (thiscall: callee pops these).

usage: uv run python -I tools/steam_calls.py <DP.exe>
"""
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from iced_x86 import FlowControl, Mnemonic, OpKind, Register  # noqa: E402

from dprecomp import pe  # noqa: E402
from dprecomp.analyze import Analyzer  # noqa: E402

MN = {v: k for k, v in Mnemonic.__dict__.items() if not k.startswith("_")}


def main() -> None:
    img = pe.load(sys.argv[1])
    an = Analyzer(img)
    an.run()
    accessors = {i.iat_va: i.name for i in img.imports if i.dll == "steam_api.dll" and i.name.startswith("Steam")
                 and not i.name.startswith("SteamAPI")}
    found = defaultdict(list)  # (iface, slot) -> [(site, pushed_after)]
    for f in an.functions.values():
        for b in f.blocks.values():
            a = b.start
            insns = []
            while a < b.end:
                ins = an.decode_at(a)
                insns.append(ins)
                a = ins.next_ip
            for i, ins in enumerate(insns):
                if ins.flow_control != FlowControl.INDIRECT_CALL or ins.op0_kind != OpKind.MEMORY:
                    continue
                if ins.memory_base != Register.NONE or ins.memory_displacement not in accessors:
                    continue
                iface = accessors[ins.memory_displacement]
                vt_regs = {}  # reg -> holds vtable of the object
                obj_regs = {Register.EAX}
                pushed = 0
                for j in range(i + 1, min(i + 40, len(insns))):
                    x = insns[j]
                    name = MN[x.mnemonic]
                    if name == "PUSH":
                        pushed += 4
                    if name == "MOV" and x.op0_kind == OpKind.REGISTER and x.op1_kind == OpKind.MEMORY \
                            and x.memory_base in obj_regs and x.memory_displacement == 0 and x.memory_index == Register.NONE:
                        vt_regs[x.op0_register] = True
                        continue
                    if name == "MOV" and x.op0_kind == OpKind.REGISTER and x.op1_kind == OpKind.REGISTER \
                            and x.op1_register in obj_regs:
                        obj_regs.add(x.op0_register)
                        continue
                    if name == "MOV" and x.op0_kind == OpKind.REGISTER and x.op1_kind == OpKind.MEMORY \
                            and x.memory_base in vt_regs and x.memory_index == Register.NONE:
                        vt_regs[x.op0_register] = ("slot", x.memory_displacement & 0xFFFFFFFF)
                        continue
                    if x.flow_control == FlowControl.INDIRECT_CALL:
                        slot = None
                        if x.op0_kind == OpKind.MEMORY and x.memory_base in vt_regs and x.memory_index == Register.NONE:
                            slot = x.memory_displacement & 0xFFFFFFFF
                        elif x.op0_kind == OpKind.REGISTER and isinstance(vt_regs.get(x.op0_register), tuple):
                            slot = vt_regs[x.op0_register][1]
                        if slot is not None:
                            found[(iface, slot // 4)].append((ins.ip, pushed))
                        break
                    if x.flow_control in (FlowControl.CALL, FlowControl.RETURN, FlowControl.UNCONDITIONAL_BRANCH):
                        break
    for (iface, slot), sites in sorted(found.items()):
        pushes = sorted({p for _, p in sites})
        print(f"{iface:16s} slot {slot:3d}  pushed-after {pushes}  sites {len(sites)}  e.g. {sites[0][0]:08x}")


if __name__ == "__main__":
    main()
