"""Recursive-descent analysis of a 32-bit PE: functions, basic blocks, jump tables.

Relocations do most of the heavy lifting: in a relocatable MSVC image every absolute
address is a reloc slot, so code pointers in data (vtables, callbacks, SEH/C++ EH
tables) are found exactly, and switch tables in .text are recognised as runs of
relocated slots referenced by `jmp [reg*4+table]`.
"""
from __future__ import annotations

import sys
from collections import Counter
from dataclasses import dataclass, field

from iced_x86 import Code, Decoder, FlowControl, Instruction, OpKind, Register

from .pe import Image

CODE_NAMES = {v: k for k, v in Code.__dict__.items() if not k.startswith("_")}
REG_NAMES = {v: k.lower() for k, v in Register.__dict__.items() if not k.startswith("_")}

# Block terminator kinds
T_FALL = "fall"  # falls into the next block (split point)
T_JMP = "jmp"
T_JCC = "jcc"
T_RET = "ret"
T_TAIL = "tail"  # direct jump to another function entry
T_SWITCH = "switch"  # jmp [reg*4 + table], resolved
T_IJMP = "ijmp"  # unresolved indirect jump (treated as indirect tail call)
T_TRAP = "trap"  # int3 / invalid / hlt / ud2
T_NORET = "noret"  # call to a function that never returns


@dataclass
class Block:
    start: int
    end: int  # exclusive
    term: str
    succs: list[int] = field(default_factory=list)
    target: int = 0  # T_TAIL target, T_SWITCH table address


@dataclass
class Function:
    entry: int
    blocks: dict[int, Block] = field(default_factory=dict)
    switches: dict[int, list[int]] = field(default_factory=dict)  # jmp insn va -> case targets


class Analyzer:
    def __init__(self, img: Image, noreturn_imports: set[str] | None = None,
                 data_ranges: list[tuple[int, int]] = ()):
        self.img = img
        self.text = [s for s in img.sections if s.executable]
        self.decoders = {}
        self.functions: dict[int, Function] = {}
        self.entries: set[int] = set()
        self.case_labels: set[int] = set()
        self.data_in_code: list[tuple[int, int, str]] = []  # (start, end, kind)
        self.data_in_code_set: set[int] = set()
        self.reloc_targets_from_code: dict[int, set[int]] = {}  # target -> insn vas
        self.iat = {i.iat_va: i for i in img.imports}
        self.noreturn_imports = noreturn_imports or set()
        self.noreturn_funcs: set[int] = set()
        self.problems: list[str] = []
        self.covered: set[int] = set()  # insn start addresses decoded
        for lo, hi in data_ranges:
            self.mark_data(lo, hi, "manual")

    # -- decoding -----------------------------------------------------------
    def decode_at(self, va: int) -> Instruction | None:
        sec = self.img.section_of(va)
        if sec is None or not sec.executable:
            return None
        dec = self.decoders.get(sec.va)
        if dec is None:
            data = self.img.read(sec.va, sec.size)
            dec = Decoder(32, data, ip=sec.va)
            self.decoders[sec.va] = dec
        dec.position = va - sec.va
        dec.ip = va
        ins = dec.decode()
        if ins.code == Code.INVALID:
            return None
        return ins

    # -- helpers ------------------------------------------------------------
    def reloc_in(self, ins: Instruction) -> list[tuple[int, int]]:
        """(slot va, target) for relocations that fall inside this instruction."""
        out = []
        for a in range(ins.ip, ins.next_ip):
            t = self.img.relocs.get(a)
            if t is not None:
                out.append((a, t))
        return out

    def code_pointer_immediates(self, ins: Instruction) -> list[int]:
        """Relocated immediate operands pointing into code (push offset fn / mov r, offset fn).

        Relocated memory displacements are data references (globals, switch tables), never
        function pointers, so they are deliberately ignored here.
        """
        out = []
        relocs = self.reloc_in(ins)
        if not relocs:
            return out
        imms = set()
        for i in range(ins.op_count):
            k = ins.op_kind(i)
            if k in (OpKind.IMMEDIATE32, OpKind.IMMEDIATE8TO32):
                imms.add(ins.immediate(i) & 0xFFFFFFFF)
        for _, t in relocs:
            if t in imms and self.img.is_code(t):
                out.append(t)
        return out

    def is_iat_call(self, ins: Instruction) -> str | None:
        if ins.op0_kind == OpKind.MEMORY and ins.memory_base == Register.NONE and ins.memory_index == Register.NONE:
            imp = self.iat.get(ins.memory_displacement)
            if imp:
                return f"{imp.dll}!{imp.name}"
        return None

    def resolve_switch(self, ins: Instruction, prev: list[Instruction]) -> list[int] | None:
        """jmp dword ptr [reg*4 + table] -> possible case targets (a superset is fine).

        The generated code switches on the target loaded at run time, so it only needs every
        label the table could produce. We take the whole run of contiguous relocated slots
        around `table` (covers 1-based tables, negative indexing from the table end, and
        adjacent tables), limited to targets near the jump.
        """
        if not (ins.op0_kind == OpKind.MEMORY and ins.memory_base == Register.NONE
                and ins.memory_index != Register.NONE and ins.memory_index_scale == 4):
            return None
        table = ins.memory_displacement
        near = lambda t: self.img.is_code(t) and abs(t - ins.ip) < 0x20000  # noqa: E731

        def slot_ok(a: int) -> bool:
            t = self.img.relocs.get(a)
            return t is not None and near(t) and a not in self.covered

        if not (slot_ok(table) or slot_ok(table + 4) or slot_ok(table - 4)):
            return None
        lo = table if slot_ok(table) else (table + 4 if slot_ok(table + 4) else table - 4)
        hi = lo
        while slot_ok(lo - 4):
            lo -= 4
        while slot_ok(hi + 4):
            hi += 4
        targets = [self.img.relocs[a] for a in range(lo, hi + 4, 4)]
        self.mark_data(lo, hi + 4, "switch-table")
        self.case_labels.update(targets)

        # A byte index table (movzx idx, byte [r + tbl]) is data in .text too.
        idx = ins.memory_index
        for p in reversed(prev[-6:]):
            if CODE_NAMES[p.code].startswith("MOVZX_R32_RM8") and p.op0_register == idx \
                    and p.op1_kind == OpKind.MEMORY and p.memory_index == Register.NONE \
                    and self.img.is_code(p.memory_displacement):
                bound = None
                for q in reversed(prev[:prev.index(p)][-4:]):
                    if CODE_NAMES[q.code].startswith("CMP_") and q.op0_kind == OpKind.REGISTER \
                            and q.op0_register == p.memory_base and q.op1_kind in (
                                OpKind.IMMEDIATE8TO32, OpKind.IMMEDIATE32, OpKind.IMMEDIATE8):
                        bound = q.immediate(1) & 0xFFFFFFFF
                        break
                if bound is not None:
                    bt = p.memory_displacement
                    self.mark_data(bt, bt + bound + 1, "switch-index")
                break
        return targets

    def mark_data(self, start: int, end: int, kind: str) -> None:
        self.data_in_code.append((start, end, kind))
        self.data_in_code_set.update(range(start, end))

    # -- function discovery ------------------------------------------------
    def add_entry(self, va: int) -> bool:
        if va in self.entries or not self.img.is_code(va) or va in self.data_in_code_set:
            return False
        self.entries.add(va)
        return True

    def analyze_function(self, entry: int) -> tuple[Function, set[int]]:
        f = Function(entry)
        new_entries: set[int] = set()
        work = [entry]
        starts: set[int] = set()
        insn_owner: dict[int, int] = {}  # insn va -> block start (within this function)
        while work:
            va = work.pop()
            if va in starts:
                continue
            if va in insn_owner and insn_owner[va] != va:
                # jump into the middle of an existing block: split it
                old = f.blocks[insn_owner[va]]
                nb = Block(va, old.end, old.term, old.succs, old.target)
                old.end, old.term, old.succs, old.target = va, T_FALL, [va], 0
                f.blocks[va] = nb
                starts.add(va)
                a = va
                while a < nb.end:
                    insn_owner[a] = va
                    ins = self.decode_at(a)
                    a = ins.next_ip
                continue
            starts.add(va)
            a = va
            prev: list[Instruction] = []
            while True:
                if a != va and (a in starts):
                    f.blocks[va] = Block(va, a, T_FALL, [a])
                    break
                if a in self.data_in_code_set:
                    f.blocks[va] = Block(va, a, T_TRAP)
                    self.problems.append(f"fn {entry:08x}: ran into data at {a:08x}")
                    break
                ins = self.decode_at(a)
                if ins is None:
                    f.blocks[va] = Block(va, a, T_TRAP)
                    self.problems.append(f"fn {entry:08x}: invalid insn at {a:08x}")
                    break
                insn_owner[a] = va
                self.covered.add(a)
                for t in self.code_pointer_immediates(ins):
                    self.reloc_targets_from_code.setdefault(t, set()).add(a)
                fc = ins.flow_control
                nxt = ins.next_ip
                if fc == FlowControl.NEXT:
                    prev.append(ins)
                    a = nxt
                    continue
                if fc == FlowControl.CALL:
                    t = ins.near_branch_target
                    if self.img.is_code(t):
                        new_entries.add(t)
                    if t in self.noreturn_funcs:
                        f.blocks[va] = Block(va, nxt, T_NORET)
                        break
                    prev.append(ins)
                    a = nxt
                    continue
                if fc == FlowControl.INDIRECT_CALL:
                    imp = self.is_iat_call(ins)
                    if imp and imp in self.noreturn_imports:
                        f.blocks[va] = Block(va, nxt, T_NORET)
                        break
                    prev.append(ins)
                    a = nxt
                    continue
                if fc == FlowControl.UNCONDITIONAL_BRANCH:
                    t = ins.near_branch_target
                    if t in self.entries and t != entry:
                        f.blocks[va] = Block(va, nxt, T_TAIL, [], t)
                    else:
                        f.blocks[va] = Block(va, nxt, T_JMP, [t])
                        work.append(t)
                    break
                if fc == FlowControl.CONDITIONAL_BRANCH:
                    t = ins.near_branch_target
                    f.blocks[va] = Block(va, nxt, T_JCC, [t, nxt])
                    work.append(t)
                    work.append(nxt)
                    break
                if fc == FlowControl.RETURN:
                    f.blocks[va] = Block(va, nxt, T_RET)
                    break
                if fc == FlowControl.INDIRECT_BRANCH:
                    imp = self.is_iat_call(ins)
                    targets = None if imp else self.resolve_switch(ins, prev)
                    if targets:
                        f.blocks[va] = Block(va, nxt, T_SWITCH, sorted(set(targets)), ins.memory_displacement)
                        f.switches[a] = targets
                        work.extend(targets)
                    else:
                        f.blocks[va] = Block(va, nxt, T_IJMP)
                    break
                # A deliberate int3 inside code (SEH tricks) continues afterwards; int3 followed
                # by more int3 is inter-function padding.
                if ins.code == Code.INT3 and self.img.is_code(nxt) and self.img.u8(nxt) != 0xCC:
                    prev.append(ins)
                    a = nxt
                    continue
                # INTERRUPT (int n), EXCEPTION (ud2), XBEGIN...
                f.blocks[va] = Block(va, nxt, T_TRAP)
                break
        return f, new_entries

    def run(self, extra_entries: list[int] = ()) -> None:
        img = self.img
        seeds = set(extra_entries)
        if img.entry:
            seeds.add(img.entry)
        seeds.update(v for v in img.exports.values() if img.is_code(v))
        seeds.update(img.tls_callbacks)
        # Code pointers stored in data sections are function entries (vtables, callbacks, EH tables).
        for slot, t in img.relocs.items():
            if img.is_code(t) and not img.is_code(slot):
                seeds.add(t)
        for s in seeds:
            self.add_entry(s)

        pending = sorted(self.entries)
        rounds = 0
        while pending:
            rounds += 1
            for e in pending:
                if e in self.functions:
                    continue
                f, new = self.analyze_function(e)
                self.functions[e] = f
                for n in new:
                    self.add_entry(n)
            # Code pointers held in instruction immediates (push offset fn / mov [x], offset fn).
            for t in list(self.reloc_targets_from_code):
                if t in self.case_labels or t in self.data_in_code_set:
                    continue
                self.add_entry(t)
            pending = sorted(e for e in self.entries if e not in self.functions)
            print(f"  round {rounds}: {len(self.functions)} functions, {len(pending)} pending", file=sys.stderr)

        # Functions created from a pointer that later proved to be a switch case label.
        bogus = [e for e in self.functions if e in self.case_labels and e not in seeds]
        for e in bogus:
            del self.functions[e]
            self.entries.discard(e)

    # -- reporting ----------------------------------------------------------
    def unexplained_code_relocs(self) -> list[int]:
        """Reloc slots inside executable sections not covered by a decoded insn or a table."""
        covered_bytes = set()
        for f in self.functions.values():
            for b in f.blocks.values():
                covered_bytes.update(range(b.start, b.end))
        out = []
        for slot in self.img.relocs:
            if self.img.is_code(slot) and slot not in covered_bytes and slot not in self.data_in_code_set:
                out.append(slot)
        return sorted(out)

    def stats(self) -> dict:
        codes: Counter = Counter()
        terms: Counter = Counter()
        n_insn = 0
        code_bytes = 0
        seen_blocks = set()
        for f in self.functions.values():
            for b in f.blocks.values():
                terms[b.term] += 1
                key = (b.start, b.end)
                if key in seen_blocks:
                    continue
                seen_blocks.add(key)
                code_bytes += b.end - b.start
                a = b.start
                while a < b.end:
                    ins = self.decode_at(a)
                    if ins is None:
                        break
                    n_insn += 1
                    name = CODE_NAMES[ins.code]
                    if ins.has_lock_prefix:
                        name = "LOCK " + name
                    if ins.has_rep_prefix or ins.has_repe_prefix:
                        name = "REP " + name
                    if ins.has_repne_prefix:
                        name = "REPNE " + name
                    if ins.segment_prefix not in (Register.NONE, Register.DS, Register.SS):
                        name += f" [{REG_NAMES[ins.segment_prefix]}:]"
                    codes[name] += 1
                    a = ins.next_ip
        return {"functions": len(self.functions), "instructions": n_insn, "code_bytes": code_bytes,
                "codes": codes, "terms": terms}
