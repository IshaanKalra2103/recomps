"""x86-32 -> C++ code generator.

One guest function becomes one C++ function `f_XXXXXXXX(Ctx*)`. Basic blocks are labels;
integer registers are locals synced to Ctx around calls; flags are computed only where
consumed (see flags.py). All integer operand values are handled as uint32_t holding the
zero-extended N-bit value.
"""
from __future__ import annotations

from dataclasses import dataclass, field

from iced_x86 import (Code, ConditionCode, FlowControl, Instruction, MemorySize, MemorySizeInfo,
                      Mnemonic, OpKind, Register, RegisterExt, RegisterInfo)

from . import flags as fl
from .analyze import (T_FALL, T_IJMP, T_JCC, T_JMP, T_NORET, T_RET, T_SWITCH, T_TAIL, T_TRAP,
                      Analyzer, Function)

MN = {v: k for k, v in Mnemonic.__dict__.items() if not k.startswith("_")}
CODE_NAMES = {v: k for k, v in Code.__dict__.items() if not k.startswith("_")}
R = Register

R32 = {R.EAX: "eax", R.ECX: "ecx", R.EDX: "edx", R.EBX: "ebx", R.ESP: "esp", R.EBP: "ebp",
       R.ESI: "esi", R.EDI: "edi"}
R16 = {R.AX: "eax", R.CX: "ecx", R.DX: "edx", R.BX: "ebx", R.SP: "esp", R.BP: "ebp",
       R.SI: "esi", R.DI: "edi"}
R8L = {R.AL: "eax", R.CL: "ecx", R.DL: "edx", R.BL: "ebx"}
R8H = {R.AH: "eax", R.CH: "ecx", R.DH: "edx", R.BH: "ebx"}
XMM = {getattr(R, f"XMM{i}"): i for i in range(8)}
MMX = {getattr(R, f"MM{i}"): i for i in range(8)}
STR = {getattr(R, f"ST{i}"): i for i in range(8)}

CC_NAMES = {ConditionCode.O: "O", ConditionCode.NO: "NO", ConditionCode.B: "B", ConditionCode.AE: "AE",
            ConditionCode.E: "E", ConditionCode.NE: "NE", ConditionCode.BE: "BE", ConditionCode.A: "A",
            ConditionCode.S: "S", ConditionCode.NS: "NS", ConditionCode.P: "P", ConditionCode.NP: "NP",
            ConditionCode.L: "L", ConditionCode.GE: "GE", ConditionCode.LE: "LE", ConditionCode.G: "G"}

MASK = {8: "0xFFu", 16: "0xFFFFu", 32: "0xFFFFFFFFu"}
SIGNED = {8: "int8_t", 16: "int16_t", 32: "int32_t"}

# Producer kinds whose operands can be captured for fused conditions.
FUSABLE = {"ADD", "SUB", "CMP", "AND", "OR", "XOR", "TEST", "INC", "DEC", "NEG", "XADD", "CMPXCHG",
           "ADC", "SBB"}


class Unsupported(Exception):
    pass


import re  # noqa: E402

ORDERED_MAP = {"ld8": "ldo8", "ld16": "ldo16", "ld32": "ldo32", "ld64": "ldo64", "ldf32": "ldof32",
               "ldf64": "ldof64", "ld128": "ldo128", "st8": "sto8", "st16": "sto16", "st32": "sto32",
               "st64": "sto64", "stf32": "stof32", "stf64": "stof64", "st128": "sto128"}
ORDERED_RE = re.compile(r"\b(" + "|".join(sorted(ORDERED_MAP, key=len, reverse=True)) + r")\(")


def h(v: int) -> str:
    return f"0x{v & 0xFFFFFFFF:x}u"


@dataclass
class Binding:
    """How a direct call/jump target or an IAT slot is bound at generation time."""
    host_symbols: dict[int, str] = field(default_factory=dict)  # guest addr -> host function name
    iat: dict[int, str] = field(default_factory=dict)  # IAT slot va -> host function name


class FuncGen:
    def __init__(self, gen: "Generator", f: Function):
        self.gen = gen
        self.an = gen.an
        self.f = f
        self.lines: list[str] = []
        self.captures: set[int] = set()
        self.callees: set[str] = set()
        self.tmp = 0
        self.uses_ret_addr = False

    # ------------------------------------------------------------------ utils
    def out(self, s: str) -> None:
        self.lines.append(s)

    def newtmp(self) -> str:
        self.tmp += 1
        return f"t{self.tmp}"

    @staticmethod
    def label(a: int) -> str:
        return f"L_{a:08x}"

    # --------------------------------------------------------------- operands
    def opsize(self, ins: Instruction, i: int) -> int:
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            return RegisterInfo(ins.op_register(i)).size * 8
        if k == OpKind.MEMORY:
            return MemorySizeInfo(ins.memory_size).size * 8
        if k in (OpKind.IMMEDIATE8, OpKind.IMMEDIATE8_2ND):
            return 8
        if k in (OpKind.IMMEDIATE16, OpKind.IMMEDIATE8TO16):
            return 16
        return 32

    def addr(self, ins: Instruction) -> str:
        parts = []
        if ins.memory_base != R.NONE:
            parts.append(R32[ins.memory_base])
        if ins.memory_index != R.NONE:
            idx = R32[ins.memory_index]
            sc = ins.memory_index_scale
            parts.append(idx if sc == 1 else f"{idx}*{sc}u")
        disp = ins.memory_displacement & 0xFFFFFFFF
        if disp or not parts:
            parts.append(h(disp))
        seg = ins.memory_segment
        if seg == R.FS:
            parts.insert(0, "c->fs_base")
        elif seg == R.GS:
            raise Unsupported("gs segment")
        return "(uint32_t)(" + " + ".join(parts) + ")"

    def ea(self, ins: Instruction) -> str:
        """Compute the effective address once into a temp; returns the temp name."""
        t = self.newtmp()
        self.out(f"uint32_t {t} = {self.addr(ins)};")
        return t

    def rd(self, ins: Instruction, i: int, ea: str | None = None, size: int | None = None) -> str:
        """Read an integer operand as a uint32_t expression (zero-extended)."""
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            r = ins.op_register(i)
            if r in R32:
                return R32[r]
            if r in R16:
                return f"({R16[r]} & 0xFFFFu)"
            if r in R8L:
                return f"({R8L[r]} & 0xFFu)"
            if r in R8H:
                return f"(({R8H[r]} >> 8) & 0xFFu)"
            raise Unsupported(f"read reg {r}")
        if k == OpKind.MEMORY:
            size = size or self.opsize(ins, i)
            a = ea or self.addr(ins)
            return {8: f"(uint32_t)ld8({a})", 16: f"(uint32_t)ld16({a})", 32: f"ld32({a})"}[size]
        if k in (OpKind.IMMEDIATE8, OpKind.IMMEDIATE16, OpKind.IMMEDIATE32, OpKind.IMMEDIATE8TO16,
                 OpKind.IMMEDIATE8TO32, OpKind.IMMEDIATE8_2ND):
            size = size or self.opsize(ins, 0 if i > 0 else i)
            v = ins.immediate(i) & ((1 << size) - 1 if size < 32 else 0xFFFFFFFF)
            return h(v)
        raise Unsupported(f"operand kind {k}")

    def wr(self, ins: Instruction, i: int, val: str, ea: str | None = None, size: int | None = None) -> None:
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            r = ins.op_register(i)
            if r in R32:
                self.out(f"{R32[r]} = (uint32_t)({val});")
            elif r in R16:
                n = R16[r]
                self.out(f"{n} = ({n} & 0xFFFF0000u) | ((uint32_t)({val}) & 0xFFFFu);")
            elif r in R8L:
                n = R8L[r]
                self.out(f"{n} = ({n} & 0xFFFFFF00u) | ((uint32_t)({val}) & 0xFFu);")
            elif r in R8H:
                n = R8H[r]
                self.out(f"{n} = ({n} & 0xFFFF00FFu) | (((uint32_t)({val}) & 0xFFu) << 8);")
            else:
                raise Unsupported(f"write reg {r}")
            return
        if k == OpKind.MEMORY:
            size = size or self.opsize(ins, i)
            a = ea or self.addr(ins)
            fn = {8: "st8", 16: "st16", 32: "st32"}[size]
            self.out(f"{fn}({a}, {val});")
            return
        raise Unsupported(f"write operand kind {k}")

    def mem_ea_if(self, ins: Instruction, i: int) -> str | None:
        return self.ea(ins) if ins.op_kind(i) == OpKind.MEMORY else None

    # ------------------------------------------------------------------ flags
    def set_flags(self, ins: Instruction, kind: str, size: int, a: str = "0", b: str = "0",
                  r: str = "0", cin: str = "0", explicit: dict[str, str] | None = None) -> None:
        """Emit captures / materialized flags for a producer, as the flag analysis requires."""
        ip = ins.ip
        info = self.finfo
        if ip in info.capture:
            self.captures.add(ip)
            self.out(f"ca_{ip:x} = {a}; cb_{ip:x} = {b}; cr_{ip:x} = {r}; cc_{ip:x} = {cin};")
        need = info.materialize.get(ip, 0)
        if not need:
            return
        exprs = explicit if explicit is not None else self.flag_exprs(kind, size, a, b, r, cin)
        for bit, name in fl.FLAG_LIST:
            if need & bit:
                e = exprs.get(name)
                if e is None:
                    e = "false"  # undefined flag
                self.out(f"{name} = {e};")

    @staticmethod
    def flag_exprs(kind: str, n: int, a: str, b: str, r: str, cin: str = "0") -> dict[str, str]:
        sb = n - 1
        zf = f"({r}) == 0"
        sf = f"((({r}) >> {sb}) & 1)"
        pf = f"parity8({r})"
        af = f"(((({a}) ^ ({b}) ^ ({r})) >> 4) & 1)"
        if kind in ("ADD", "XADD"):
            return {"CF": f"({r}) < ({a})", "OF": f"((((({a}) ^ ({r})) & (({b}) ^ ({r}))) >> {sb}) & 1)",
                    "ZF": zf, "SF": sf, "PF": pf, "AF": af}
        if kind == "ADC":
            return {"CF": f"(({cin}) ? ({r}) <= ({a}) : ({r}) < ({a}))",
                    "OF": f"((((({a}) ^ ({r})) & (({b}) ^ ({r}))) >> {sb}) & 1)",
                    "ZF": zf, "SF": sf, "PF": pf, "AF": af}
        if kind in ("SUB", "CMP", "CMPXCHG"):
            return {"CF": f"({a}) < ({b})", "OF": f"((((({a}) ^ ({b})) & (({a}) ^ ({r}))) >> {sb}) & 1)",
                    "ZF": zf, "SF": sf, "PF": pf, "AF": af}
        if kind == "SBB":
            return {"CF": f"(({cin}) ? ({a}) <= ({b}) : ({a}) < ({b}))",
                    "OF": f"((((({a}) ^ ({b})) & (({a}) ^ ({r}))) >> {sb}) & 1)",
                    "ZF": zf, "SF": sf, "PF": pf, "AF": af}
        if kind in ("AND", "OR", "XOR", "TEST"):
            return {"CF": "false", "OF": "false", "AF": "false", "ZF": zf, "SF": sf, "PF": pf}
        if kind == "INC":
            return {"OF": f"({r}) == {h(1 << sb)}", "ZF": zf, "SF": sf, "PF": pf,
                    "AF": f"((({r}) & 0xFu) == 0)"}
        if kind == "DEC":
            return {"OF": f"({a}) == {h(1 << sb)}", "ZF": zf, "SF": sf, "PF": pf,
                    "AF": f"((({a}) & 0xFu) == 0)"}
        if kind == "NEG":
            return {"CF": f"({a}) != 0", "OF": f"({a}) == {h(1 << sb)}", "ZF": zf, "SF": sf, "PF": pf,
                    "AF": f"((({a}) & 0xFu) != 0)"}
        raise Unsupported(f"flag kind {kind}")

    def flag(self, ins: Instruction, name: str) -> str:
        """Value of one flag as seen by consumer `ins`."""
        p = self.finfo.fused.get(ins.ip)
        if p is None:
            return name
        pk, n = self.gen.producer_kind[p]
        e = self.flag_exprs(pk, n, f"ca_{p:x}", f"cb_{p:x}", f"cr_{p:x}", f"cc_{p:x}")
        return f"({e.get(name, 'false')})"

    def cond(self, ins: Instruction, cc: int) -> str:
        name = CC_NAMES[cc]
        p = self.finfo.fused.get(ins.ip)
        if p is not None:
            pk, n = self.gen.producer_kind[p]
            a, b, r = f"ca_{p:x}", f"cb_{p:x}", f"cr_{p:x}"
            s = SIGNED[n]
            if pk in ("SUB", "CMP", "CMPXCHG"):
                direct = {"B": f"{a} < {b}", "AE": f"{a} >= {b}", "E": f"{a} == {b}", "NE": f"{a} != {b}",
                          "BE": f"{a} <= {b}", "A": f"{a} > {b}", "L": f"({s}){a} < ({s}){b}",
                          "GE": f"({s}){a} >= ({s}){b}", "LE": f"({s}){a} <= ({s}){b}",
                          "G": f"({s}){a} > ({s}){b}", "S": f"({s}){r} < 0", "NS": f"({s}){r} >= 0"}
                if name in direct:
                    return f"({direct[name]})"
            if pk in ("AND", "OR", "XOR", "TEST"):
                direct = {"E": f"{r} == 0", "NE": f"{r} != 0", "S": f"({s}){r} < 0", "NS": f"({s}){r} >= 0",
                          "L": f"({s}){r} < 0", "GE": f"({s}){r} >= 0", "LE": f"({s}){r} <= 0",
                          "G": f"({s}){r} > 0", "B": "false", "AE": "true", "BE": f"{r} == 0",
                          "A": f"{r} != 0", "O": "false", "NO": "true"}
                if name in direct:
                    return f"({direct[name]})"
            if name in ("E", "NE", "S", "NS"):
                return {"E": f"({r} == 0)", "NE": f"({r} != 0)", "S": f"(({s}){r} < 0)",
                        "NS": f"(({s}){r} >= 0)"}[name]
        F = lambda x: self.flag(ins, x)  # noqa: E731
        return {
            "O": F("OF"), "NO": f"!{F('OF')}", "B": F("CF"), "AE": f"!{F('CF')}",
            "E": F("ZF"), "NE": f"!{F('ZF')}", "BE": f"({F('CF')} || {F('ZF')})",
            "A": f"(!{F('CF')} && !{F('ZF')})", "S": F("SF"), "NS": f"!{F('SF')}",
            "P": F("PF"), "NP": f"!{F('PF')}", "L": f"({F('SF')} != {F('OF')})",
            "GE": f"({F('SF')} == {F('OF')})", "LE": f"({F('ZF')} || {F('SF')} != {F('OF')})",
            "G": f"(!{F('ZF')} && {F('SF')} == {F('OF')})",
        }[name]

    # ------------------------------------------------------------- generation
    def generate(self) -> str:
        an = self.an
        f = self.f
        self.block_insns = {}
        for s, b in f.blocks.items():
            insns = []
            a = s
            while a < b.end:
                ins = an.decode_at(a)
                if ins is None:
                    break
                insns.append(ins)
                a = ins.next_ip
            self.block_insns[s] = insns
        self.finfo = fl.analyze(f, self.block_insns, self.gen.can_fuse)

        body_start = len(self.lines)
        for s in sorted(f.blocks):
            b = f.blocks[s]
            self.out(f"{self.label(s)}:;")
            insns = self.block_insns[s]
            for idx, ins in enumerate(insns):
                # Line tables map host code back to guest addresses (decimal line = guest EIP).
                self.lines.append(f"#line {ins.ip} \"g\"")
                is_last = idx == len(insns) - 1
                if is_last and b.term in (T_JMP, T_JCC, T_RET, T_TAIL, T_SWITCH, T_IJMP):
                    self.out("{")
                    self.emit_terminator(b, ins)
                    self.out("}")
                else:
                    self.emit_insn(ins)
            if b.term == T_FALL:
                if b.succs and b.succs[0] != self.next_block(s):
                    self.out(f"goto {self.label(b.succs[0])};")
            elif b.term == T_TRAP:
                self.out(f"rt_trap(c, {h(b.end)}, \"trap/invalid\");")
            elif b.term == T_NORET:
                self.out(f"rt_trap(c, {h(b.end)}, \"returned from noreturn call\");")
        body = self.lines[body_start:]
        del self.lines[body_start:]

        name = f"f_{f.entry:08x}"
        head = [f"extern \"C\" void {name}(Ctx* __restrict c) {{",
                "  uint8_t* const M = g_mem; (void)M;",
                "  uint32_t eax = c->eax, ecx = c->ecx, edx = c->edx, ebx = c->ebx;",
                "  uint32_t esp = c->esp, ebp = c->ebp, esi = c->esi, edi = c->edi;"]
        if self.finfo.materialize or self.finfo.undefined_reads:
            head.append("  bool CF = false, PF = false, AF = false, ZF = false, SF = false, OF = false;")
        for p in sorted(self.captures):
            head.append(f"  uint32_t ca_{p:x}, cb_{p:x}, cr_{p:x}, cc_{p:x};")
        if self.uses_ret_addr:
            head.append("  const uint32_t ret_addr = ld32(esp);")
        head.append(f"  goto {self.label(f.entry)};")
        return "\n".join(head + ["  " + x for x in body] + ["}"])

    def next_block(self, s: int) -> int | None:
        nxt = [x for x in self.f.blocks if x > s]
        return min(nxt) if nxt else None

    # --------------------------------------------------------- control flow
    def call_target_expr(self, ins: Instruction) -> tuple[str | None, str | None]:
        """(direct host symbol, dynamic target expr) for call/jmp operands."""
        if ins.op0_kind in (OpKind.NEAR_BRANCH32, OpKind.NEAR_BRANCH16):
            t = ins.near_branch_target
            sym = self.gen.direct_symbol(t)
            if sym:
                return sym, None
            return None, h(t)
        if ins.op0_kind == OpKind.MEMORY and ins.memory_base == R.NONE and ins.memory_index == R.NONE:
            slot = ins.memory_displacement & 0xFFFFFFFF
            sym = self.gen.binding.iat.get(slot)
            if sym:
                return sym, None
        return None, self.rd(ins, 0)

    def emit_call_to(self, sym: str | None, dyn: str | None) -> None:
        if sym:
            self.callees.add(sym)
            self.out(f"SYNC_OUT(); {sym}(c); SYNC_IN();")
        else:
            self.out(f"SYNC_OUT(); rt_call_indirect(c, {dyn}); SYNC_IN();")

    def emit_terminator(self, b, ins: Instruction) -> None:
        if b.term == T_JMP:
            self.emit_insn_body_only_effects(ins)
            self.out(f"goto {self.label(b.succs[0])};")
        elif b.term == T_JCC:
            cc = self.cond(ins, ins.condition_code)
            t, nxt = b.succs
            self.out(f"if ({cc}) goto {self.label(t)};")
            if nxt != self.next_block(b.start):
                self.out(f"goto {self.label(nxt)};")
        elif b.term == T_RET:
            n = ins.immediate(0) if ins.op_count else 0
            self.out(f"esp += {4 + n}; SYNC_OUT(); return;")
        elif b.term == T_TAIL:
            sym = self.gen.direct_symbol(b.target)
            if sym:
                self.callees.add(sym)
                self.out(f"SYNC_OUT(); {sym}(c); return;")
            else:
                self.out(f"SYNC_OUT(); rt_call_indirect(c, {h(b.target)}); return;")
        elif b.term == T_SWITCH:
            t = self.newtmp()
            self.out(f"uint32_t {t} = {self.rd(ins, 0)};")
            self.out(f"switch ({t}) {{")
            for tgt in b.succs:
                self.out(f"  case {h(tgt)}: goto {self.label(tgt)};")
            self.out(f"  default: SYNC_OUT(); rt_bad_switch(c, {h(ins.ip)}, {t}); return;")
            self.out("}")
        elif b.term == T_IJMP:
            sym, dyn = self.call_target_expr(ins)
            if sym:
                self.callees.add(sym)
                self.out(f"SYNC_OUT(); {sym}(c); return;")
            else:
                t = self.newtmp()
                self.out(f"uint32_t {t} = {dyn};")
                # A jump to our own return address is a return (e.g. _chkstk-style helpers).
                self.uses_ret_addr = True
                self.out(f"if ({t} == ret_addr) {{ SYNC_OUT(); return; }}")
                self.out(f"SYNC_OUT(); rt_call_indirect(c, {t}); return;")

    def emit_insn_body_only_effects(self, ins: Instruction) -> None:
        """Unconditional direct jmp has no effects besides control flow."""
        return

    # ----------------------------------------------------------- instructions
    def emit_insn(self, ins: Instruction) -> None:
        mn = MN[ins.mnemonic]
        if ins.ip in self.gen.probes:
            self.out(f"SYNC_OUT(); rt_probe(c, {h(ins.ip)});")
        if ins.has_rep_prefix or ins.has_repe_prefix or ins.has_repne_prefix:
            if mn in ("MOVSB", "MOVSW", "MOVSD", "STOSB", "STOSW", "STOSD", "CMPSB", "CMPSW", "CMPSD",
                      "SCASB", "SCASW", "SCASD", "LODSB", "LODSW", "LODSD") and \
                    CODE_NAMES[ins.code].endswith(("_M8_M8", "_M16_M16", "_M32_M32", "_M8_AL", "_M16_AX",
                                                   "_M32_EAX", "_AL_M8", "_AX_M16", "_EAX_M32")):
                self.out("{")
                self.emit_string(ins, mn, rep=True)
                self.out("}")
                return
            if mn == "RET":
                pass  # "rep ret" handled as terminator elsewhere
        handler = getattr(self, "i_" + mn, None)
        if handler is None:
            self.out(f"rt_trap(c, {h(ins.ip)}, \"unsupported {mn}\");")
            self.gen.unsupported[mn] = self.gen.unsupported.get(mn, 0) + 1
            return
        self.out("{")
        first = len(self.lines)
        try:
            handler(ins)
        except Unsupported as e:
            self.out(f"rt_trap(c, {h(ins.ip)}, \"unsupported {mn}: {e}\");")
            self.gen.unsupported[f"{mn}:{e}"] = self.gen.unsupported.get(f"{mn}:{e}", 0) + 1
        if self.ordered_memory(ins):
            for i in range(first, len(self.lines)):
                self.lines[i] = ORDERED_RE.sub(lambda m: ORDERED_MAP[m.group(1)] + "(", self.lines[i])
        self.out("}")

    def ordered_memory(self, ins: Instruction) -> bool:
        """Does this instruction touch guest memory that other threads may see (not esp-based)?"""
        if self.gen.tso is False:
            return False
        for i in range(ins.op_count):
            if ins.op_kind(i) == OpKind.MEMORY:
                return ins.memory_base not in (R.ESP,) or ins.memory_index != R.NONE
        return False

    # --- data movement
    def i_MOV(self, ins):
        if ins.op0_kind == OpKind.REGISTER and RegisterExt.is_segment_register(ins.op0_register):
            return  # mov sreg, x : ignore
        if ins.op1_kind == OpKind.REGISTER and RegisterExt.is_segment_register(ins.op1_register):
            self.wr(ins, 0, "0x23u")
            return
        self.wr(ins, 0, self.rd(ins, 1))

    def i_MOVZX(self, ins):
        self.wr(ins, 0, self.rd(ins, 1))

    def i_MOVSX(self, ins):
        n = self.opsize(ins, 1)
        self.wr(ins, 0, f"(uint32_t)(int32_t)({SIGNED[n]})({self.rd(ins, 1)})")

    def i_LEA(self, ins):
        a = self.addr(ins)
        self.wr(ins, 0, a)

    def i_XCHG(self, ins):
        if ins.op0_kind == OpKind.MEMORY or ins.op1_kind == OpKind.MEMORY:
            mi = 0 if ins.op0_kind == OpKind.MEMORY else 1
            ri = 1 - mi
            n = self.opsize(ins, mi)
            a = self.ea(ins)
            t = self.newtmp()
            ptr = {8: "GPTR8", 16: "GPTR16", 32: "GPTR32"}[n]
            ty = {8: "uint8_t", 16: "uint16_t", 32: "uint32_t"}[n]
            self.out(f"uint32_t {t} = __atomic_exchange_n({ptr}({a}), ({ty}){self.rd(ins, ri)}, __ATOMIC_SEQ_CST);")
            self.wr(ins, ri, t)
            return
        t = self.newtmp()
        self.out(f"uint32_t {t} = {self.rd(ins, 0)};")
        self.wr(ins, 0, self.rd(ins, 1))
        self.wr(ins, 1, t)

    def i_PUSH(self, ins):
        k = ins.op0_kind
        if k == OpKind.REGISTER and RegisterExt.is_segment_register(ins.op0_register):
            self.out("esp -= 4; st32(esp, 0x23u);")
            return
        size = 16 if (k == OpKind.REGISTER and ins.op0_register in R16) or \
            (k == OpKind.MEMORY and self.opsize(ins, 0) == 16) or ins.code == Code.PUSHW_IMM8 \
            or ins.code == Code.PUSH_IMM16 else 32
        if k in (OpKind.IMMEDIATE8TO32, OpKind.IMMEDIATE32, OpKind.IMMEDIATE8TO16, OpKind.IMMEDIATE16):
            v = h(ins.immediate(0))
        else:
            v = self.rd(ins, 0)
        t = self.newtmp()
        self.out(f"uint32_t {t} = {v};")
        if size == 16:
            self.out(f"esp -= 2; st16(esp, {t});")
        else:
            self.out(f"esp -= 4; st32(esp, {t});")

    def i_POP(self, ins):
        if ins.op0_kind == OpKind.REGISTER and RegisterExt.is_segment_register(ins.op0_register):
            self.out("esp += 4;")
            return
        n = self.opsize(ins, 0)
        t = self.newtmp()
        if n == 16:
            self.out(f"uint32_t {t} = ld16(esp); esp += 2;")
        else:
            self.out(f"uint32_t {t} = ld32(esp); esp += 4;")
        # pop [esp+x] computes the address after the increment, which wr() does naturally.
        self.wr(ins, 0, t)

    def i_PUSHAD(self, ins):
        self.out("uint32_t t0 = esp; esp -= 32;")
        for i, r in enumerate(["eax", "ecx", "edx", "ebx", "t0", "ebp", "esi", "edi"]):
            self.out(f"st32(esp + {28 - 4 * i}, {r});")

    def i_POPAD(self, ins):
        for i, r in enumerate(["edi", "esi", "ebp", None, "ebx", "edx", "ecx", "eax"]):
            if r:
                self.out(f"{r} = ld32(esp + {4 * i});")
        self.out("esp += 32;")

    def eflags_value(self, ins) -> str:
        F = lambda x: f"(uint32_t)({self.flag(ins, x)} ? 1 : 0)"  # noqa: E731
        return (f"(0x2u | {F('CF')} | ({F('PF')} << 2) | ({F('AF')} << 4) | ({F('ZF')} << 6) | "
                f"({F('SF')} << 7) | (c->df << 10) | ({F('OF')} << 11) | c->eflags_misc)")

    def i_PUSHFD(self, ins):
        self.out(f"uint32_t t0 = {self.eflags_value(ins)};")
        self.out("esp -= 4; st32(esp, t0);")

    def i_POPFD(self, ins):
        self.out("uint32_t t0 = ld32(esp); esp += 4;")
        self.out("c->df = (t0 >> 10) & 1; c->eflags_misc = t0 & 0x240200u;")
        ex = {"CF": "(t0 & 1)", "PF": "((t0 >> 2) & 1)", "AF": "((t0 >> 4) & 1)", "ZF": "((t0 >> 6) & 1)",
              "SF": "((t0 >> 7) & 1)", "OF": "((t0 >> 11) & 1)"}
        self.set_flags(ins, "RAW", 32, explicit=ex)

    def i_LAHF(self, ins):
        F = lambda x: f"(uint32_t)({self.flag(ins, x)} ? 1 : 0)"  # noqa: E731
        self.out(f"uint32_t t0 = 0x2u | {F('CF')} | ({F('PF')} << 2) | ({F('AF')} << 4) | "
                 f"({F('ZF')} << 6) | ({F('SF')} << 7);")
        self.out("eax = (eax & 0xFFFF00FFu) | (t0 << 8);")

    def i_SAHF(self, ins):
        self.out("uint32_t t0 = (eax >> 8) & 0xFFu;")
        ex = {"CF": "(t0 & 1)", "PF": "((t0 >> 2) & 1)", "AF": "((t0 >> 4) & 1)", "ZF": "((t0 >> 6) & 1)",
              "SF": "((t0 >> 7) & 1)"}
        self.set_flags(ins, "RAW", 32, explicit=ex)

    def i_LEAVE(self, ins):
        self.out("esp = ebp; ebp = ld32(esp); esp += 4;")

    def i_CWDE(self, ins):
        self.out("eax = (uint32_t)(int32_t)(int16_t)(eax & 0xFFFFu);")

    def i_CBW(self, ins):
        self.out("eax = (eax & 0xFFFF0000u) | ((uint32_t)(int16_t)(int8_t)(eax & 0xFFu) & 0xFFFFu);")

    def i_CDQ(self, ins):
        self.out("edx = (uint32_t)((int32_t)eax >> 31);")

    def i_CWD(self, ins):
        self.out("edx = (edx & 0xFFFF0000u) | (((int16_t)(eax & 0xFFFFu) < 0) ? 0xFFFFu : 0u);")

    def i_BSWAP(self, ins):
        self.wr(ins, 0, f"__builtin_bswap32({self.rd(ins, 0)})")

    def i_XLATB(self, ins):
        self.out("eax = (eax & 0xFFFFFF00u) | ld8(ebx + (eax & 0xFFu));")

    def i_NOP(self, ins):
        pass

    i_PAUSE = i_NOP
    i_WAIT = i_NOP
    i_PREFETCHT0 = i_NOP
    i_PREFETCHT1 = i_NOP
    i_PREFETCHT2 = i_NOP
    i_PREFETCHNTA = i_NOP
    i_EMMS = i_NOP
    i_FNCLEX = i_NOP

    def i_STC(self, ins):
        self.set_flags(ins, "RAW", 32, explicit={"CF": "true"})

    def i_CLC(self, ins):
        self.set_flags(ins, "RAW", 32, explicit={"CF": "false"})

    def i_CMC(self, ins):
        self.set_flags(ins, "RAW", 32, explicit={"CF": f"!{self.flag(ins, 'CF')}"})

    def i_STD(self, ins):
        self.out("c->df = 1;")

    def i_CLD(self, ins):
        self.out("c->df = 0;")

    def i_CMOVA(self, ins):
        self._cmov(ins)

    def _cmov(self, ins):
        cc = self.cond(ins, ins.condition_code)
        v = self.rd(ins, 1)
        # cmov always reads its source; a 32-bit destination is written either way.
        t = self.newtmp()
        self.out(f"uint32_t {t} = {v};")
        self.out(f"if ({cc}) {{")
        self.wr(ins, 0, t)
        self.out("}")

    i_CMOVAE = i_CMOVB = i_CMOVBE = i_CMOVE = i_CMOVNE = i_CMOVG = i_CMOVGE = i_CMOVL = i_CMOVLE = \
        i_CMOVS = i_CMOVNS = i_CMOVO = i_CMOVNO = i_CMOVP = i_CMOVNP = i_CMOVA

    def i_SETA(self, ins):
        self.wr(ins, 0, f"(({self.cond(ins, ins.condition_code)}) ? 1u : 0u)")

    i_SETAE = i_SETB = i_SETBE = i_SETE = i_SETNE = i_SETG = i_SETGE = i_SETL = i_SETLE = \
        i_SETS = i_SETNS = i_SETO = i_SETNO = i_SETP = i_SETNP = i_SETA

    # --- ALU
    def _binop(self, ins, kind: str, op: str | None, write: bool = True):
        n = self.opsize(ins, 0)
        e = self.mem_ea_if(ins, 0)
        a = self.rd(ins, 0, e)
        b = self.rd(ins, 1, size=n)
        self.out(f"uint32_t a = {a}, b = {b};")
        if kind in ("ADC", "SBB"):
            self.out(f"uint32_t ci = {self.flag(ins, 'CF')} ? 1u : 0u;")
            self.out(f"uint32_t r = (a {op} b {op} ci) & {MASK[n]};")
        else:
            self.out(f"uint32_t r = (a {op} b) & {MASK[n]};")
        if ins.has_lock_prefix and e is not None and write:
            self._locked_rmw(ins, kind, n, e)
        elif write:
            self.wr(ins, 0, "r", e)
        self.set_flags(ins, kind, n, "a", "b", "r", "ci" if kind in ("ADC", "SBB") else "0")

    def _locked_rmw(self, ins, kind, n, e):
        """lock add/sub/and/or/xor [mem], x: atomic fetch-op; recompute a/r from the old value."""
        ptr = {8: "GPTR8", 16: "GPTR16", 32: "GPTR32"}[n]
        ty = {8: "uint8_t", 16: "uint16_t", 32: "uint32_t"}[n]
        fn = {"ADD": "__atomic_fetch_add", "SUB": "__atomic_fetch_sub", "AND": "__atomic_fetch_and",
              "OR": "__atomic_fetch_or", "XOR": "__atomic_fetch_xor"}.get(kind)
        if fn is None:
            raise Unsupported(f"lock {kind}")
        self.out(f"a = {fn}({ptr}({e}), ({ty})b, __ATOMIC_SEQ_CST);")
        op = {"ADD": "+", "SUB": "-", "AND": "&", "OR": "|", "XOR": "^"}[kind]
        self.out(f"r = (a {op} b) & {MASK[n]};")

    def i_ADD(self, ins):
        self._binop(ins, "ADD", "+")

    def i_ADC(self, ins):
        self._binop(ins, "ADC", "+")

    def i_SUB(self, ins):
        self._binop(ins, "SUB", "-")

    def i_SBB(self, ins):
        self._binop(ins, "SBB", "-")

    def i_CMP(self, ins):
        self._binop(ins, "CMP", "-", write=False)

    def i_AND(self, ins):
        self._binop(ins, "AND", "&")

    def i_OR(self, ins):
        self._binop(ins, "OR", "|")

    def i_XOR(self, ins):
        if ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER and \
                ins.op0_register == ins.op1_register and not ins.has_lock_prefix:
            n = self.opsize(ins, 0)
            self.wr(ins, 0, "0u")
            self.set_flags(ins, "XOR", n, "0u", "0u", "0u")
            return
        self._binop(ins, "XOR", "^")

    def i_TEST(self, ins):
        self._binop(ins, "TEST", "&", write=False)

    def _incdec(self, ins, kind):
        n = self.opsize(ins, 0)
        e = self.mem_ea_if(ins, 0)
        op = "+" if kind == "INC" else "-"
        if ins.has_lock_prefix and e is not None:
            ptr = {8: "GPTR8", 16: "GPTR16", 32: "GPTR32"}[n]
            fn = "__atomic_fetch_add" if kind == "INC" else "__atomic_fetch_sub"
            self.out(f"uint32_t a = {fn}({ptr}({e}), 1, __ATOMIC_SEQ_CST);")
            self.out(f"uint32_t r = (a {op} 1u) & {MASK[n]};")
        else:
            self.out(f"uint32_t a = {self.rd(ins, 0, e)};")
            self.out(f"uint32_t r = (a {op} 1u) & {MASK[n]};")
            self.wr(ins, 0, "r", e)
        self.set_flags(ins, kind, n, "a", "1u", "r")

    def i_INC(self, ins):
        self._incdec(ins, "INC")

    def i_DEC(self, ins):
        self._incdec(ins, "DEC")

    def i_NEG(self, ins):
        n = self.opsize(ins, 0)
        e = self.mem_ea_if(ins, 0)
        self.out(f"uint32_t a = {self.rd(ins, 0, e)};")
        self.out(f"uint32_t r = (0u - a) & {MASK[n]};")
        self.wr(ins, 0, "r", e)
        self.set_flags(ins, "NEG", n, "a", "0u", "r")

    def i_NOT(self, ins):
        n = self.opsize(ins, 0)
        e = self.mem_ea_if(ins, 0)
        self.wr(ins, 0, f"(~{self.rd(ins, 0, e)}) & {MASK[n]}", e)

    def _shift(self, ins, kind):
        n = self.opsize(ins, 0)
        e = self.mem_ea_if(ins, 0)
        if ins.op_count == 1:  # shl r/m, 1 encoded without count operand
            cnt = "1u"
        elif ins.op1_kind == OpKind.REGISTER:
            cnt = "(ecx & 0x1Fu)"
        else:
            cnt = h(ins.immediate(1) & 0x1F)
        sb = n - 1
        s = SIGNED[n]
        self.out(f"uint32_t a = {self.rd(ins, 0, e)}; uint32_t k = {cnt};")
        if kind == "SHL":
            self.out(f"uint32_t r = (a << k) & {MASK[n]};")
            cf = f"(k <= {n} ? ((a >> ({n} - k)) & 1) : 0)"
            of = f"((((r >> {sb}) & 1) ^ {cf}) & 1)"
        elif kind == "SHR":
            self.out(f"uint32_t r = k >= {n} ? 0u : (a >> k);")
            cf = f"(k <= {n} ? ((a >> (k - 1)) & 1) : 0)"
            of = f"((a >> {sb}) & 1)"
        elif kind == "SAR":
            self.out(f"uint32_t r = (uint32_t)((int32_t)({s})a >> (k > 31 ? 31 : k)) & {MASK[n]};")
            cf = f"((uint32_t)((int32_t)({s})a >> ((k - 1) > 31 ? 31 : (k - 1))) & 1)"
            of = "0"
        elif kind == "ROL":
            self.out(f"uint32_t kk = k % {n}; uint32_t r = kk ? (((a << kk) | (a >> ({n} - kk))) & {MASK[n]}) : a;")
            cf = "(r & 1)"
            of = f"(((r >> {sb}) ^ r) & 1)"
        elif kind == "ROR":
            self.out(f"uint32_t kk = k % {n}; uint32_t r = kk ? (((a >> kk) | (a << ({n} - kk))) & {MASK[n]}) : a;")
            cf = f"((r >> {sb}) & 1)"
            of = f"(((r >> {sb}) ^ (r >> {sb - 1})) & 1)"
        elif kind in ("RCL", "RCR"):
            self.out(f"uint64_t w = ((uint64_t)({self.flag(ins, 'CF')} ? 1 : 0) << {n}) | a;")
            self.out(f"uint32_t kk = k % {n + 1};")
            if kind == "RCL":
                self.out(f"uint64_t ww = kk ? (((w << kk) | (w >> ({n + 1} - kk))) & ((1ull << {n + 1}) - 1)) : w;")
                self.out(f"uint32_t r = (uint32_t)(ww & {MASK[n]}); uint32_t ncf = (uint32_t)(ww >> {n}) & 1;")
                of = f"((((r >> {sb}) & 1) ^ ncf) & 1)"
            else:
                self.out(f"uint64_t ww = kk ? (((w >> kk) | (w << ({n + 1} - kk))) & ((1ull << {n + 1}) - 1)) : w;")
                self.out(f"uint32_t r = (uint32_t)(ww & {MASK[n]}); uint32_t ncf = (uint32_t)(ww >> {n}) & 1;")
                of = f"(((r >> {sb}) ^ (r >> {sb - 1})) & 1)"
            cf = "ncf"
        else:
            raise Unsupported(kind)
        self.wr(ins, 0, "r", e)
        if kind in ("ROL", "ROR", "RCL", "RCR"):
            ex = {"CF": cf, "OF": of}
        else:
            ex = {"CF": cf, "OF": of, "ZF": "r == 0", "SF": f"((r >> {sb}) & 1)", "PF": "parity8(r)",
                  "AF": "false"}
        need = self.finfo.materialize.get(ins.ip, 0)
        if need:
            self.out("if (k) {")
            self.set_flags(ins, kind, n, explicit=ex)
            self.out("}")

    def i_SHL(self, ins):
        self._shift(ins, "SHL")

    i_SAL = i_SHL

    def i_SHR(self, ins):
        self._shift(ins, "SHR")

    def i_SAR(self, ins):
        self._shift(ins, "SAR")

    def i_ROL(self, ins):
        self._shift(ins, "ROL")

    def i_ROR(self, ins):
        self._shift(ins, "ROR")

    def i_RCL(self, ins):
        self._shift(ins, "RCL")

    def i_RCR(self, ins):
        self._shift(ins, "RCR")

    def _shxd(self, ins, left: bool):
        n = self.opsize(ins, 0)
        if n != 32:
            raise Unsupported("16-bit shld/shrd")
        e = self.mem_ea_if(ins, 0)
        cnt = "(ecx & 0x1Fu)" if ins.op2_kind == OpKind.REGISTER else h(ins.immediate(2) & 0x1F)
        self.out(f"uint32_t a = {self.rd(ins, 0, e)}, b = {self.rd(ins, 1)}; uint32_t k = {cnt};")
        if left:
            self.out("uint32_t r = k ? ((a << k) | (b >> (32 - k))) : a;")
            cf = "((a >> (32 - k)) & 1)"
        else:
            self.out("uint32_t r = k ? ((a >> k) | (b << (32 - k))) : a;")
            cf = "((a >> (k - 1)) & 1)"
        self.wr(ins, 0, "r", e)
        if self.finfo.materialize.get(ins.ip, 0):
            self.out("if (k) {")
            self.set_flags(ins, "SHXD", 32, explicit={"CF": cf, "OF": "(((r ^ a) >> 31) & 1)", "ZF": "r == 0",
                                                      "SF": "(r >> 31)", "PF": "parity8(r)"})
            self.out("}")

    def i_SHLD(self, ins):
        self._shxd(ins, True)

    def i_SHRD(self, ins):
        self._shxd(ins, False)

    def i_MUL(self, ins):
        n = self.opsize(ins, 0)
        v = self.rd(ins, 0)
        if n == 32:
            self.out(f"uint64_t p = (uint64_t)eax * (uint64_t){v};")
            self.out("eax = (uint32_t)p; edx = (uint32_t)(p >> 32);")
            hi = "edx != 0"
        elif n == 16:
            self.out(f"uint32_t p = (eax & 0xFFFFu) * {v};")
            self.out("eax = (eax & 0xFFFF0000u) | (p & 0xFFFFu); edx = (edx & 0xFFFF0000u) | (p >> 16);")
            hi = "(p >> 16) != 0"
        else:
            self.out(f"uint32_t p = (eax & 0xFFu) * {v};")
            self.out("eax = (eax & 0xFFFF0000u) | (p & 0xFFFFu);")
            hi = "(p >> 8) != 0"
        self.set_flags(ins, "MUL", n, explicit={"CF": hi, "OF": hi})

    def i_IMUL(self, ins):
        if ins.op_count == 1:
            n = self.opsize(ins, 0)
            v = self.rd(ins, 0)
            if n == 32:
                self.out(f"int64_t p = (int64_t)(int32_t)eax * (int64_t)(int32_t){v};")
                self.out("eax = (uint32_t)p; edx = (uint32_t)((uint64_t)p >> 32);")
                ov = "p != (int64_t)(int32_t)p"
            elif n == 16:
                self.out(f"int32_t p = (int32_t)(int16_t)(eax & 0xFFFFu) * (int32_t)(int16_t){v};")
                self.out("eax = (eax & 0xFFFF0000u) | ((uint32_t)p & 0xFFFFu); "
                         "edx = (edx & 0xFFFF0000u) | (((uint32_t)p >> 16) & 0xFFFFu);")
                ov = "p != (int32_t)(int16_t)p"
            else:
                self.out(f"int32_t p = (int32_t)(int8_t)(eax & 0xFFu) * (int32_t)(int8_t){v};")
                self.out("eax = (eax & 0xFFFF0000u) | ((uint32_t)p & 0xFFFFu);")
                ov = "p != (int32_t)(int8_t)p"
            self.set_flags(ins, "MUL", n, explicit={"CF": ov, "OF": ov})
            return
        n = self.opsize(ins, 0)
        if ins.op_count == 2:
            a, b = self.rd(ins, 0), self.rd(ins, 1)
        else:
            a, b = self.rd(ins, 1), h(ins.immediate(2))
        s = SIGNED[n]
        self.out(f"int64_t p = (int64_t)({s}){a} * (int64_t)({s}){b};")
        self.wr(ins, 0, f"(uint32_t)p & {MASK[n]}")
        ov = f"p != (int64_t)({s})p"
        self.set_flags(ins, "MUL", n, explicit={"CF": ov, "OF": ov})

    def i_DIV(self, ins):
        n = self.opsize(ins, 0)
        v = self.rd(ins, 0)
        self.out(f"uint32_t d = {v};")
        self.out(f"if (d == 0) {{ SYNC_OUT(); rt_trap(c, {h(ins.ip)}, \"divide by zero\"); }}")
        if n == 32:
            self.out("uint64_t nn = ((uint64_t)edx << 32) | eax; uint64_t q = nn / d;")
            self.out(f"if (q > 0xFFFFFFFFull) {{ SYNC_OUT(); rt_trap(c, {h(ins.ip)}, \"divide overflow\"); }}")
            self.out("edx = (uint32_t)(nn % d); eax = (uint32_t)q;")
        elif n == 16:
            self.out("uint32_t nn = ((edx & 0xFFFFu) << 16) | (eax & 0xFFFFu); uint32_t q = nn / d;")
            self.out("eax = (eax & 0xFFFF0000u) | (q & 0xFFFFu); edx = (edx & 0xFFFF0000u) | ((nn % d) & 0xFFFFu);")
        else:
            self.out("uint32_t nn = eax & 0xFFFFu; uint32_t q = nn / d;")
            self.out("eax = (eax & 0xFFFF0000u) | ((nn % d) << 8) | (q & 0xFFu);")

    def i_IDIV(self, ins):
        n = self.opsize(ins, 0)
        v = self.rd(ins, 0)
        s = SIGNED[n]
        self.out(f"int32_t d = ({s}){v};")
        self.out(f"if (d == 0) {{ SYNC_OUT(); rt_trap(c, {h(ins.ip)}, \"divide by zero\"); }}")
        if n == 32:
            self.out("int64_t nn = (int64_t)(((uint64_t)edx << 32) | eax);")
            self.out(f"if (nn == INT64_MIN && d == -1) {{ SYNC_OUT(); rt_trap(c, {h(ins.ip)}, \"divide overflow\"); }}")
            self.out("int64_t q = nn / d;")
            self.out(f"if (q != (int32_t)q) {{ SYNC_OUT(); rt_trap(c, {h(ins.ip)}, \"divide overflow\"); }}")
            self.out("edx = (uint32_t)(int32_t)(nn % d); eax = (uint32_t)(int32_t)q;")
        elif n == 16:
            self.out("int32_t nn = (int32_t)(((edx & 0xFFFFu) << 16) | (eax & 0xFFFFu)); int32_t q = nn / d;")
            self.out("eax = (eax & 0xFFFF0000u) | ((uint32_t)q & 0xFFFFu); "
                     "edx = (edx & 0xFFFF0000u) | ((uint32_t)(nn % d) & 0xFFFFu);")
        else:
            self.out("int32_t nn = (int16_t)(eax & 0xFFFFu); int32_t q = nn / d;")
            self.out("eax = (eax & 0xFFFF0000u) | (((uint32_t)(nn % d) & 0xFFu) << 8) | ((uint32_t)q & 0xFFu);")

    def i_BSF(self, ins):
        self.out(f"uint32_t s = {self.rd(ins, 1)};")
        self.out("if (s) {")
        self.wr(ins, 0, "(uint32_t)__builtin_ctz(s)")
        self.out("}")
        self.set_flags(ins, "BSF", 32, explicit={"ZF": "s == 0"})

    def i_BSR(self, ins):
        self.out(f"uint32_t s = {self.rd(ins, 1)};")
        self.out("if (s) {")
        self.wr(ins, 0, "(uint32_t)(31 - __builtin_clz(s))")
        self.out("}")
        self.set_flags(ins, "BSF", 32, explicit={"ZF": "s == 0"})

    def i_BT(self, ins):
        if ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
            raise Unsupported("bt mem, reg")
        n = self.opsize(ins, 0)
        self.out(f"uint32_t a = {self.rd(ins, 0)}; uint32_t k = {self.rd(ins, 1)} & {n - 1}u;")
        self.set_flags(ins, "BT", 32, explicit={"CF": "((a >> k) & 1)"})

    def i_CMPXCHG(self, ins):
        n = self.opsize(ins, 0)
        acc = {8: "(eax & 0xFFu)", 16: "(eax & 0xFFFFu)", 32: "eax"}[n]
        if ins.op0_kind == OpKind.MEMORY:
            e = self.ea(ins)
            ptr = {8: "GPTR8", 16: "GPTR16", 32: "GPTR32"}[n]
            ty = {8: "uint8_t", 16: "uint16_t", 32: "uint32_t"}[n]
            self.out(f"{ty} expected = ({ty}){acc};")
            self.out(f"bool ok = __atomic_compare_exchange_n({ptr}({e}), &expected, ({ty}){self.rd(ins, 1)}, "
                     f"false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);")
            self.out(f"uint32_t a = {acc}, b = expected, r = (a - b) & {MASK[n]};")
            self.out("if (!ok) {")
            self.out({8: "eax = (eax & 0xFFFFFF00u) | b;", 16: "eax = (eax & 0xFFFF0000u) | b;",
                      32: "eax = b;"}[n])
            self.out("}")
        else:
            self.out(f"uint32_t a = {acc}, b = {self.rd(ins, 0)}, r = (a - b) & {MASK[n]};")
            self.out("if (a == b) {")
            self.wr(ins, 0, self.rd(ins, 1))
            self.out("} else {")
            self.out({8: "eax = (eax & 0xFFFFFF00u) | b;", 16: "eax = (eax & 0xFFFF0000u) | b;",
                      32: "eax = b;"}[n])
            self.out("}")
        self.set_flags(ins, "CMPXCHG", n, "a", "b", "r")

    def i_CMPXCHG8B(self, ins):
        e = self.ea(ins)
        self.out("uint64_t expected = ((uint64_t)edx << 32) | eax;")
        self.out(f"bool ok = __atomic_compare_exchange_n(GPTR64({e}), &expected, ((uint64_t)ecx << 32) | ebx, "
                 "false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);")
        self.out("if (!ok) { eax = (uint32_t)expected; edx = (uint32_t)(expected >> 32); }")
        self.set_flags(ins, "RAW", 32, explicit={"ZF": "ok"})

    def i_XADD(self, ins):
        n = self.opsize(ins, 0)
        if ins.op0_kind == OpKind.MEMORY:
            e = self.ea(ins)
            ptr = {8: "GPTR8", 16: "GPTR16", 32: "GPTR32"}[n]
            ty = {8: "uint8_t", 16: "uint16_t", 32: "uint32_t"}[n]
            self.out(f"uint32_t b = {self.rd(ins, 1)};")
            self.out(f"uint32_t a = __atomic_fetch_add({ptr}({e}), ({ty})b, __ATOMIC_SEQ_CST);")
        else:
            self.out(f"uint32_t a = {self.rd(ins, 0)}, b = {self.rd(ins, 1)};")
            self.wr(ins, 0, f"(a + b) & {MASK[n]}")
        self.out(f"uint32_t r = (a + b) & {MASK[n]};")
        self.wr(ins, 1, "a")
        self.set_flags(ins, "XADD", n, "a", "b", "r")

    # --- control flow inside blocks
    def i_CALL(self, ins):
        if ins.op0_kind == OpKind.NEAR_BRANCH32 and ins.near_branch_target == ins.next_ip:
            # call $+5 / pop reg: the classic get-EIP idiom is just a push.
            self.out(f"esp -= 4; st32(esp, {h(ins.next_ip)});")
            return
        sym, dyn = self.call_target_expr(ins)
        if dyn is not None:
            t = self.newtmp()
            self.out(f"uint32_t {t} = {dyn};")
            dyn = t
        self.out(f"esp -= 4; st32(esp, {h(ins.next_ip)});")
        self.emit_call_to(sym, dyn)

    def i_INT3(self, ins):
        self.out(f"SYNC_OUT(); rt_int(c, {h(ins.ip)}, 3); SYNC_IN();")

    def i_INT(self, ins):
        self.out(f"SYNC_OUT(); rt_int(c, {h(ins.ip)}, {ins.immediate(0)}); SYNC_IN();")

    def i_CPUID(self, ins):
        self.out("SYNC_OUT(); rt_cpuid(c); SYNC_IN();")

    def i_RDTSC(self, ins):
        self.out("uint64_t t = rt_rdtsc(); eax = (uint32_t)t; edx = (uint32_t)(t >> 32);")

    def i_RET(self, ins):
        # Only reached for "rep ret" in a non-terminator position (shouldn't happen).
        raise Unsupported("ret in block body")

    # --- string instructions
    def emit_string(self, ins, mn, rep):
        self.out("DPR_FENCE();")
        self._emit_string(ins, mn, rep)
        self.out("DPR_FENCE();")

    def _emit_string(self, ins, mn, rep):
        unit = {"B": 1, "W": 2, "D": 4}[mn[-1]]
        ld = {1: "ld8", 2: "ld16", 4: "ld32"}[unit]
        st = {1: "st8", 2: "st16", 4: "st32"}[unit]
        acc = {1: "(eax & 0xFFu)", 2: "(eax & 0xFFFFu)", 4: "eax"}[unit]
        base = mn[:-1]
        step = f"(c->df ? -{unit} : {unit})"
        n = unit * 8
        if base == "MOVS":
            if rep:
                self.out(f"if (c->df == 0 && ecx) {{ uint32_t nb = ecx * {unit}u; "
                         f"if (edi + nb <= esi || esi + nb <= edi || edi <= esi) "
                         f"{{ memmove(GADDR(edi), GADDR(esi), nb); esi += nb; edi += nb; ecx = 0; }} }}")
                self.out(f"while (ecx) {{ {st}(edi, {ld}(esi)); esi += {step}; edi += {step}; ecx--; }}")
            else:
                self.out(f"{st}(edi, {ld}(esi)); esi += {step}; edi += {step};")
        elif base == "STOS":
            if rep:
                if unit == 1:
                    self.out("if (c->df == 0 && ecx) { memset(GADDR(edi), (int)(eax & 0xFF), ecx); edi += ecx; ecx = 0; }")
                self.out(f"while (ecx) {{ {st}(edi, {acc}); edi += {step}; ecx--; }}")
            else:
                self.out(f"{st}(edi, {acc}); edi += {step};")
        elif base == "LODS":
            w = {1: "eax = (eax & 0xFFFFFF00u) | ld8(esi);", 2: "eax = (eax & 0xFFFF0000u) | ld16(esi);",
                 4: "eax = ld32(esi);"}[unit]
            if rep:
                self.out(f"while (ecx) {{ {w} esi += {step}; ecx--; }}")
            else:
                self.out(f"{w} esi += {step};")
        elif base in ("CMPS", "SCAS"):
            if base == "CMPS":
                one = f"a = {ld}(esi); b = {ld}(edi); esi += {step}; edi += {step};"
            else:
                one = f"a = {acc}; b = {ld}(edi); edi += {step};"
            self.out("uint32_t a = 0, b = 0;")
            if rep:
                stop = "a != b" if ins.has_repe_prefix else "a == b"
                self.out("bool any = false;")
                self.out(f"while (ecx) {{ {one} ecx--; any = true; if ({stop}) break; }}")
                self.out(f"uint32_t r = (a - b) & {MASK[n]};")
                # With ecx == 0 initially, flags are unchanged; we approximate with a compare of 0, 0.
            else:
                self.out(one)
                self.out(f"uint32_t r = (a - b) & {MASK[n]};")
            self.set_flags(ins, "CMP", n, "a", "b", "r")
        else:
            raise Unsupported(f"string {mn}")

    def _string(self, ins):
        mn = MN[ins.mnemonic]
        name = CODE_NAMES[ins.code]
        if mn in ("MOVSD", "CMPSD") and "XMM" in name:
            return False
        self.emit_string(ins, mn, rep=False)
        return True

    def i_MOVSB(self, ins):
        self._string(ins)

    i_MOVSW = i_STOSB = i_STOSW = i_STOSD = i_LODSB = i_LODSW = i_LODSD = i_SCASB = i_SCASW = i_SCASD = \
        i_CMPSB = i_CMPSW = i_MOVSB

    def i_MOVSD(self, ins):
        if not self._string(ins):
            self.sse_movsd(ins)

    def i_CMPSD(self, ins):
        if not self._string(ins):
            self.sse_cmp(ins, "d", scalar=True)

    # ===================================================================== x87
    def fsrc(self, ins, i) -> str:
        """Read an x87 source operand (memory float/int or ST(i)) as a double expression."""
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            return f"FST({STR[ins.op_register(i)]})"
        ms = ins.memory_size
        a = self.addr(ins)
        if ms == MemorySize.FLOAT32:
            return f"(double)ldf32({a})"
        if ms == MemorySize.FLOAT64:
            return f"ldf64({a})"
        if ms == MemorySize.INT16:
            return f"(double)(int16_t)ld16({a})"
        if ms == MemorySize.INT32:
            return f"(double)(int32_t)ld32({a})"
        if ms == MemorySize.INT64:
            return f"(double)(int64_t)ld64({a})"
        if ms == MemorySize.FLOAT80:
            return f"rt_ld80(M, {a})"
        raise Unsupported(f"x87 mem size {ms}")

    def i_FLD(self, ins):
        self.out(f"double v = {self.fsrc(ins, 0)}; fpush(c, v);")

    i_FILD = i_FLD

    def i_FLDZ(self, ins):
        self.out("fpush(c, 0.0);")

    def i_FLD1(self, ins):
        self.out("fpush(c, 1.0);")

    def i_FLDPI(self, ins):
        self.out("fpush(c, 3.14159265358979323846);")

    def i_FLDL2E(self, ins):
        self.out("fpush(c, 1.44269504088896340736);")

    def i_FLDLN2(self, ins):
        self.out("fpush(c, 0.693147180559945309417);")

    def i_FLDLG2(self, ins):
        self.out("fpush(c, 0.301029995663981195214);")

    def i_FLDL2T(self, ins):
        self.out("fpush(c, 3.32192809488736234787);")

    def _fstore(self, ins, pop: bool):
        if ins.op0_kind == OpKind.REGISTER:
            self.out(f"FST({STR[ins.op0_register]}) = FST(0);")
        else:
            ms = ins.memory_size
            a = self.addr(ins)
            if ms == MemorySize.FLOAT32:
                self.out(f"stf32({a}, (float)FST(0));")
            elif ms == MemorySize.FLOAT64:
                self.out(f"stf64({a}, FST(0));")
            elif ms == MemorySize.FLOAT80:
                self.out(f"rt_st80(M, {a}, FST(0));")
            else:
                raise Unsupported(f"fst size {ms}")
        if pop:
            self.out("fpop(c);")

    def i_FST(self, ins):
        self._fstore(ins, False)

    def i_FSTP(self, ins):
        self._fstore(ins, True)

    def _fistore(self, ins, pop: bool, trunc: bool = False):
        ms = ins.memory_size
        a = self.addr(ins)
        v = "trunc(FST(0))" if trunc else "FST(0)"
        if ms == MemorySize.INT16:
            self.out(f"st16({a}, (uint16_t)fist16(c, {v}));")
        elif ms == MemorySize.INT32:
            self.out(f"st32({a}, (uint32_t)fist32(c, {v}));")
        elif ms == MemorySize.INT64:
            self.out(f"st64({a}, (uint64_t)fist64(c, {v}));")
        else:
            raise Unsupported(f"fist size {ms}")
        if pop:
            self.out("fpop(c);")

    def i_FIST(self, ins):
        self._fistore(ins, False)

    def i_FISTP(self, ins):
        self._fistore(ins, True)

    def i_FISTTP(self, ins):
        self._fistore(ins, True, trunc=True)

    def i_FXCH(self, ins):
        i = STR[ins.op1_register] if ins.op_count == 2 else 1
        self.out(f"double v = FST(0); FST(0) = FST({i}); FST({i}) = v;")

    def _farith(self, ins, op: str, pop: bool = False, rev: bool = False):
        """fadd/fsub/fmul/fdiv family. Forms: (mem) -> st0 op= mem; (st0, sti); (sti, st0)."""
        if ins.op_count == 1 and ins.op0_kind == OpKind.MEMORY:
            dst, src = "FST(0)", self.fsrc(ins, 0)
        elif ins.op_count == 0:  # e.g. faddp with no operands == faddp st1, st0
            dst, src = "FST(1)", "FST(0)"
        else:
            dst = f"FST({STR[ins.op0_register]})"
            src = f"FST({STR[ins.op1_register]})"
        self.out(f"double s = {src}; double d = {dst};")
        expr = f"s {op} d" if rev else f"d {op} s"
        self.out(f"{dst} = {expr};")
        if pop:
            self.out("fpop(c);")

    def i_FADD(self, ins):
        self._farith(ins, "+")

    def i_FADDP(self, ins):
        self._farith(ins, "+", pop=True)

    def i_FIADD(self, ins):
        self._farith(ins, "+")

    def i_FSUB(self, ins):
        self._farith(ins, "-")

    def i_FSUBP(self, ins):
        self._farith(ins, "-", pop=True)

    def i_FISUB(self, ins):
        self._farith(ins, "-")

    def i_FSUBR(self, ins):
        self._farith(ins, "-", rev=True)

    def i_FSUBRP(self, ins):
        self._farith(ins, "-", pop=True, rev=True)

    def i_FISUBR(self, ins):
        self._farith(ins, "-", rev=True)

    def i_FMUL(self, ins):
        self._farith(ins, "*")

    def i_FMULP(self, ins):
        self._farith(ins, "*", pop=True)

    def i_FIMUL(self, ins):
        self._farith(ins, "*")

    def i_FDIV(self, ins):
        self._farith(ins, "/")

    def i_FDIVP(self, ins):
        self._farith(ins, "/", pop=True)

    def i_FIDIV(self, ins):
        self._farith(ins, "/")

    def i_FDIVR(self, ins):
        self._farith(ins, "/", rev=True)

    def i_FDIVRP(self, ins):
        self._farith(ins, "/", pop=True, rev=True)

    def i_FIDIVR(self, ins):
        self._farith(ins, "/", rev=True)

    def i_FCHS(self, ins):
        self.out("FST(0) = -FST(0);")

    def i_FABS(self, ins):
        self.out("FST(0) = fabs(FST(0));")

    def i_FSQRT(self, ins):
        self.out("FST(0) = sqrt(FST(0));")

    def i_FSIN(self, ins):
        self.out("FST(0) = sin(FST(0)); c->fsw &= ~0x400;")

    def i_FCOS(self, ins):
        self.out("FST(0) = cos(FST(0)); c->fsw &= ~0x400;")

    def i_FSINCOS(self, ins):
        self.out("double v = FST(0); FST(0) = sin(v); fpush(c, cos(v)); c->fsw &= ~0x400;")

    def i_FPTAN(self, ins):
        self.out("FST(0) = tan(FST(0)); fpush(c, 1.0); c->fsw &= ~0x400;")

    def i_FPATAN(self, ins):
        self.out("double v = atan2(FST(1), FST(0)); fpop(c); FST(0) = v;")

    def i_FYL2X(self, ins):
        self.out("double v = FST(1) * log2(FST(0)); fpop(c); FST(0) = v;")

    def i_FYL2XP1(self, ins):
        self.out("double v = FST(1) * log2(FST(0) + 1.0); fpop(c); FST(0) = v;")

    def i_F2XM1(self, ins):
        self.out("FST(0) = exp2(FST(0)) - 1.0;")

    def i_FSCALE(self, ins):
        self.out("double sc = trunc(FST(1)); if (sc > 65536.0) sc = 65536.0; if (sc < -65536.0) sc = -65536.0;")
        self.out("FST(0) = (sc != sc) ? sc : ldexp(FST(0), (int)sc);")

    def i_FPREM(self, ins):
        self.out("FST(0) = fmod(FST(0), FST(1)); c->fsw &= ~0x400;")

    def i_FPREM1(self, ins):
        self.out("FST(0) = remainder(FST(0), FST(1)); c->fsw &= ~0x400;")

    def i_FRNDINT(self, ins):
        self.out("FST(0) = fround(c, FST(0));")

    def i_FXAM(self, ins):
        self.out("double v = FST(0); uint16_t sw = c->fsw & ~0x4700;")
        self.out("if (signbit(v)) sw |= 0x200;")
        self.out("if (v != v) sw |= 0x100; else if (isinf(v)) sw |= 0x500; else if (v == 0) sw |= 0x4000; "
                 "else if (fpclassify(v) == FP_SUBNORMAL) sw |= 0x4400; else sw |= 0x400;")
        self.out("c->fsw = sw;")

    def i_FTST(self, ins):
        self.out("fcom_sw(c, FST(0), 0.0);")

    def _fcom(self, ins, pops: int):
        if ins.op_count == 0:
            src = "FST(1)"
        elif ins.op_count == 1:
            src = self.fsrc(ins, 0)
        else:
            src = f"FST({STR[ins.op1_register]})"
        self.out(f"fcom_sw(c, FST(0), {src});")
        for _ in range(pops):
            self.out("fpop(c);")

    def i_FCOM(self, ins):
        self._fcom(ins, 0)

    def i_FCOMP(self, ins):
        self._fcom(ins, 1)

    def i_FCOMPP(self, ins):
        self._fcom(ins, 2)

    i_FUCOM = i_FCOM
    i_FUCOMP = i_FCOMP
    i_FUCOMPP = i_FCOMPP
    i_FICOM = i_FCOM
    i_FICOMP = i_FCOMP

    def _fcomi(self, ins, pop: bool):
        src = f"FST({STR[ins.op1_register]})"
        self.out(f"double a = FST(0), b = {src}; bool un = (a != a) || (b != b);")
        if pop:
            self.out("fpop(c);")
        self.set_flags(ins, "FCOMI", 32, explicit={
            "ZF": "(un || a == b)", "PF": "un", "CF": "(un || a < b)", "OF": "false", "SF": "false",
            "AF": "false"})

    def i_FCOMI(self, ins):
        self._fcomi(ins, False)

    def i_FCOMIP(self, ins):
        self._fcomi(ins, True)

    i_FUCOMI = i_FCOMI
    i_FUCOMIP = i_FCOMIP

    def i_FNSTSW(self, ins):
        if ins.op0_kind == OpKind.REGISTER:
            self.out("eax = (eax & 0xFFFF0000u) | fnstsw(c);")
        else:
            self.out(f"st16({self.addr(ins)}, fnstsw(c));")

    def i_FNSTCW(self, ins):
        self.out(f"st16({self.addr(ins)}, c->fcw);")

    def i_FLDCW(self, ins):
        self.out(f"c->fcw = ld16({self.addr(ins)});")

    def i_FNINIT(self, ins):
        self.out("c->fcw = 0x37F; c->fsw = 0; c->ftop = 0;")

    def i_FNSTENV(self, ins):
        self.out(f"rt_fnstenv(c, {self.addr(ins)});")

    def i_FLDENV(self, ins):
        self.out(f"rt_fldenv(c, {self.addr(ins)});")

    def i_FNSAVE(self, ins):
        self.out(f"rt_fnsave(c, {self.addr(ins)});")

    def i_FRSTOR(self, ins):
        self.out(f"rt_frstor(c, {self.addr(ins)});")

    def i_FFREE(self, ins):
        pass

    def i_FDECSTP(self, ins):
        self.out("c->ftop = (c->ftop - 1) & 7;")

    def i_FINCSTP(self, ins):
        self.out("c->ftop = (c->ftop + 1) & 7;")

    # ===================================================================== SSE
    def xreg(self, r) -> str:
        if r in XMM:
            return f"c->xmm[{XMM[r]}]"
        raise Unsupported(f"xmm reg {r}")

    def xsrc(self, ins, i, width: int = 128) -> str:
        """Vec128 expression for an xmm/m128 (or narrower memory, zero-filled) source."""
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            r = ins.op_register(i)
            if r in XMM:
                return self.xreg(r)
            if r in MMX:
                return f"rt_mmvec(c->mm[{MMX[r]}])"
            raise Unsupported(f"vec src reg {r}")
        a = self.addr(ins)
        size = MemorySizeInfo(ins.memory_size).size
        if size == 16:
            return f"ld128({a})"
        if size == 8:
            return f"rt_vec64(ld64({a}))"
        if size == 4:
            return f"rt_vec32(ld32({a}))"
        raise Unsupported(f"vec mem size {size}")

    def sfloat(self, ins, i) -> str:
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            return f"{self.xreg(ins.op_register(i))}.f[0]"
        return f"ldf32({self.addr(ins)})"

    def sdouble(self, ins, i) -> str:
        k = ins.op_kind(i)
        if k == OpKind.REGISTER:
            return f"{self.xreg(ins.op_register(i))}.d[0]"
        return f"ldf64({self.addr(ins)})"

    def i_MOVSS(self, ins):
        if ins.op0_kind == OpKind.MEMORY:
            self.out(f"stf32({self.addr(ins)}, {self.xreg(ins.op1_register)}.f[0]);")
        elif ins.op1_kind == OpKind.MEMORY:
            d = self.xreg(ins.op0_register)
            self.out(f"{d}.u32[0] = ld32({self.addr(ins)}); {d}.u32[1] = 0; {d}.u64[1] = 0;")
        else:
            self.out(f"{self.xreg(ins.op0_register)}.u32[0] = {self.xreg(ins.op1_register)}.u32[0];")

    def sse_movsd(self, ins):
        if ins.op0_kind == OpKind.MEMORY:
            self.out(f"st64({self.addr(ins)}, {self.xreg(ins.op1_register)}.u64[0]);")
        elif ins.op1_kind == OpKind.MEMORY:
            d = self.xreg(ins.op0_register)
            self.out(f"{d}.u64[0] = ld64({self.addr(ins)}); {d}.u64[1] = 0;")
        else:
            self.out(f"{self.xreg(ins.op0_register)}.u64[0] = {self.xreg(ins.op1_register)}.u64[0];")

    def _mov128(self, ins):
        if ins.op0_kind == OpKind.MEMORY:
            self.out(f"st128({self.addr(ins)}, {self.xreg(ins.op1_register)});")
        else:
            self.out(f"{self.xreg(ins.op0_register)} = {self.xsrc(ins, 1)};")

    i_MOVAPS = i_MOVUPS = i_MOVAPD = i_MOVUPD = i_MOVDQA = i_MOVDQU = i_MOVNTPS = i_MOVNTDQ = _mov128

    def i_MOVLPS(self, ins):
        if ins.op0_kind == OpKind.MEMORY:
            self.out(f"st64({self.addr(ins)}, {self.xreg(ins.op1_register)}.u64[0]);")
        else:
            self.out(f"{self.xreg(ins.op0_register)}.u64[0] = ld64({self.addr(ins)});")

    i_MOVLPD = i_MOVLPS

    def i_MOVHPS(self, ins):
        if ins.op0_kind == OpKind.MEMORY:
            self.out(f"st64({self.addr(ins)}, {self.xreg(ins.op1_register)}.u64[1]);")
        else:
            self.out(f"{self.xreg(ins.op0_register)}.u64[1] = ld64({self.addr(ins)});")

    i_MOVHPD = i_MOVHPS

    def i_MOVHLPS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.u64[0] = {self.xreg(ins.op1_register)}.u64[1];")

    def i_MOVLHPS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.u64[1] = {self.xreg(ins.op1_register)}.u64[0];")

    def i_MOVMSKPS(self, ins):
        s = self.xreg(ins.op1_register)
        self.wr(ins, 0, f"(({s}.u32[0] >> 31) | (({s}.u32[1] >> 31) << 1) | (({s}.u32[2] >> 31) << 2) | "
                        f"(({s}.u32[3] >> 31) << 3))")

    def i_MOVMSKPD(self, ins):
        s = self.xreg(ins.op1_register)
        self.wr(ins, 0, f"(uint32_t)(({s}.u64[0] >> 63) | (({s}.u64[1] >> 63) << 1))")

    def _sse_scalar(self, ins, op: str, dbl: bool = False):
        d = self.xreg(ins.op0_register)
        if dbl:
            self.out(f"double s = {self.sdouble(ins, 1)}; {d}.d[0] = {d}.d[0] {op} s;")
        else:
            self.out(f"float s = {self.sfloat(ins, 1)}; {d}.f[0] = {d}.f[0] {op} s;")

    def i_ADDSS(self, ins):
        self._sse_scalar(ins, "+")

    def i_SUBSS(self, ins):
        self._sse_scalar(ins, "-")

    def i_MULSS(self, ins):
        self._sse_scalar(ins, "*")

    def i_DIVSS(self, ins):
        self._sse_scalar(ins, "/")

    def i_ADDSD(self, ins):
        self._sse_scalar(ins, "+", True)

    def i_SUBSD(self, ins):
        self._sse_scalar(ins, "-", True)

    def i_MULSD(self, ins):
        self._sse_scalar(ins, "*", True)

    def i_DIVSD(self, ins):
        self._sse_scalar(ins, "/", True)

    def i_SQRTSS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.f[0] = sqrtf({self.sfloat(ins, 1)});")

    def i_SQRTSD(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.d[0] = sqrt({self.sdouble(ins, 1)});")

    def i_RSQRTSS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.f[0] = 1.0f / sqrtf({self.sfloat(ins, 1)});")

    def i_RCPSS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.f[0] = 1.0f / {self.sfloat(ins, 1)};")

    def i_MINSS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"{d}.f[0] = x86_minf({d}.f[0], {self.sfloat(ins, 1)});")

    def i_MAXSS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"{d}.f[0] = x86_maxf({d}.f[0], {self.sfloat(ins, 1)});")

    def _packed(self, ins, lane: str, n: int, expr: str):
        """d.lane[i] = expr(d, s, i) for i < n (s = source vector)."""
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 d = {d};")
        self.out(f"for (int i = 0; i < {n}; i++) d.{lane}[i] = {expr};")
        self.out(f"{d} = d;")

    def i_ADDPS(self, ins):
        self._packed(ins, "f", 4, "d.f[i] + s.f[i]")

    def i_SUBPS(self, ins):
        self._packed(ins, "f", 4, "d.f[i] - s.f[i]")

    def i_MULPS(self, ins):
        self._packed(ins, "f", 4, "d.f[i] * s.f[i]")

    def i_DIVPS(self, ins):
        self._packed(ins, "f", 4, "d.f[i] / s.f[i]")

    def i_MINPS(self, ins):
        self._packed(ins, "f", 4, "x86_minf(d.f[i], s.f[i])")

    def i_MAXPS(self, ins):
        self._packed(ins, "f", 4, "x86_maxf(d.f[i], s.f[i])")

    def i_SQRTPS(self, ins):
        self._packed(ins, "f", 4, "sqrtf(s.f[i])")

    def i_RSQRTPS(self, ins):
        self._packed(ins, "f", 4, "1.0f / sqrtf(s.f[i])")

    def i_RCPPS(self, ins):
        self._packed(ins, "f", 4, "1.0f / s.f[i]")

    def i_ADDPD(self, ins):
        self._packed(ins, "d", 2, "d.d[i] + s.d[i]")

    def i_SUBPD(self, ins):
        self._packed(ins, "d", 2, "d.d[i] - s.d[i]")

    def i_MULPD(self, ins):
        self._packed(ins, "d", 2, "d.d[i] * s.d[i]")

    def i_DIVPD(self, ins):
        self._packed(ins, "d", 2, "d.d[i] / s.d[i]")

    def i_ANDPS(self, ins):
        self._packed(ins, "u64", 2, "d.u64[i] & s.u64[i]")

    def i_ANDNPS(self, ins):
        self._packed(ins, "u64", 2, "~d.u64[i] & s.u64[i]")

    def i_ORPS(self, ins):
        self._packed(ins, "u64", 2, "d.u64[i] | s.u64[i]")

    def i_XORPS(self, ins):
        if ins.op1_kind == OpKind.REGISTER and ins.op0_register == ins.op1_register:
            d = self.xreg(ins.op0_register)
            self.out(f"{d}.u64[0] = 0; {d}.u64[1] = 0;")
            return
        self._packed(ins, "u64", 2, "d.u64[i] ^ s.u64[i]")

    i_ANDPD = i_ANDPS
    i_ANDNPD = i_ANDNPS
    i_ORPD = i_ORPS
    i_XORPD = i_XORPS

    def sse_cmp(self, ins, t: str, scalar: bool):
        pred = ins.immediate(2) & 7
        d = self.xreg(ins.op0_register)
        if t == "s":
            if scalar:
                self.out(f"float s = {self.sfloat(ins, 1)};")
                self.out(f"{d}.u32[0] = sse_cmp({d}.f[0], s, {pred}) ? 0xFFFFFFFFu : 0u;")
            else:
                self._packed(ins, "u32", 4, f"sse_cmp(d.f[i], s.f[i], {pred}) ? 0xFFFFFFFFu : 0u")
        else:
            if scalar:
                self.out(f"double s = {self.sdouble(ins, 1)};")
                self.out(f"{d}.u64[0] = sse_cmp({d}.d[0], s, {pred}) ? ~0ull : 0ull;")
            else:
                self._packed(ins, "u64", 2, f"sse_cmp(d.d[i], s.d[i], {pred}) ? ~0ull : 0ull")

    def i_CMPSS(self, ins):
        self.sse_cmp(ins, "s", True)

    def i_CMPPS(self, ins):
        self.sse_cmp(ins, "s", False)

    def i_CMPPD(self, ins):
        self.sse_cmp(ins, "d", False)

    def _comis(self, ins, dbl: bool):
        if dbl:
            self.out(f"double a = {self.xreg(ins.op0_register)}.d[0], b = {self.sdouble(ins, 1)};")
        else:
            self.out(f"float a = {self.xreg(ins.op0_register)}.f[0], b = {self.sfloat(ins, 1)};")
        self.out("bool un = (a != a) || (b != b);")
        self.set_flags(ins, "COMIS", 32, explicit={
            "ZF": "(un || a == b)", "PF": "un", "CF": "(un || a < b)", "OF": "false", "SF": "false",
            "AF": "false"})

    def i_COMISS(self, ins):
        self._comis(ins, False)

    i_UCOMISS = i_COMISS

    def i_COMISD(self, ins):
        self._comis(ins, True)

    i_UCOMISD = i_COMISD

    def i_SHUFPS(self, ins):
        imm = ins.immediate(2) & 0xFF
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {d}; Vec128 r;")
        self.out(f"r.u32[0] = dd.u32[{imm & 3}]; r.u32[1] = dd.u32[{(imm >> 2) & 3}]; "
                 f"r.u32[2] = s.u32[{(imm >> 4) & 3}]; r.u32[3] = s.u32[{(imm >> 6) & 3}];")
        self.out(f"{d} = r;")

    def i_SHUFPD(self, ins):
        imm = ins.immediate(2) & 3
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {d}; Vec128 r;")
        self.out(f"r.u64[0] = dd.u64[{imm & 1}]; r.u64[1] = s.u64[{(imm >> 1) & 1}];")
        self.out(f"{d} = r;")

    def i_UNPCKLPS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {d}; Vec128 r;")
        self.out("r.u32[0] = dd.u32[0]; r.u32[1] = s.u32[0]; r.u32[2] = dd.u32[1]; r.u32[3] = s.u32[1];")
        self.out(f"{d} = r;")

    def i_UNPCKHPS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {d}; Vec128 r;")
        self.out("r.u32[0] = dd.u32[2]; r.u32[1] = s.u32[2]; r.u32[2] = dd.u32[3]; r.u32[3] = s.u32[3];")
        self.out(f"{d} = r;")

    def i_UNPCKLPD(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.u64[1] = s.u64[0];")

    def i_UNPCKHPD(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.u64[0] = {d}.u64[1]; {d}.u64[1] = s.u64[1];")

    # conversions
    def i_CVTSI2SS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.f[0] = (float)(int32_t){self.rd(ins, 1)};")

    def i_CVTSI2SD(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.d[0] = (double)(int32_t){self.rd(ins, 1)};")

    def i_CVTTSS2SI(self, ins):
        self.wr(ins, 0, f"(uint32_t)cvtt_f2i({self.sfloat(ins, 1)})")

    def i_CVTSS2SI(self, ins):
        self.wr(ins, 0, f"(uint32_t)cvt_f2i(c, {self.sfloat(ins, 1)})")

    def i_CVTTSD2SI(self, ins):
        self.wr(ins, 0, f"(uint32_t)cvtt_f2i({self.sdouble(ins, 1)})")

    def i_CVTSD2SI(self, ins):
        self.wr(ins, 0, f"(uint32_t)cvt_f2i(c, {self.sdouble(ins, 1)})")

    def i_CVTSS2SD(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.d[0] = (double){self.sfloat(ins, 1)};")

    def i_CVTSD2SS(self, ins):
        self.out(f"{self.xreg(ins.op0_register)}.f[0] = (float){self.sdouble(ins, 1)};")

    def i_CVTPS2PD(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.d[0] = s.f[0]; {d}.d[1] = s.f[1];")

    def i_CVTPD2PS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.f[0] = (float)s.d[0]; {d}.f[1] = (float)s.d[1]; "
                 f"{d}.u64[1] = 0;")

    def i_CVTDQ2PS(self, ins):
        self._packed(ins, "f", 4, "(float)s.i32[i]")

    def i_CVTPS2DQ(self, ins):
        self._packed(ins, "i32", 4, "cvt_f2i(c, s.f[i])")

    def i_CVTTPS2DQ(self, ins):
        self._packed(ins, "i32", 4, "cvtt_f2i(s.f[i])")

    def i_CVTDQ2PD(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.d[0] = s.i32[0]; {d}.d[1] = s.i32[1];")

    def i_CVTPI2PS(self, ins):
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; {d}.f[0] = (float)s.i32[0]; {d}.f[1] = (float)s.i32[1];")

    def i_CVTTPS2PI(self, ins):
        s = self.xsrc(ins, 1)
        self.out(f"Vec128 s = {s}; c->mm[{MMX[ins.op0_register]}] = (uint64_t)(uint32_t)cvtt_f2i(s.f[0]) | "
                 f"((uint64_t)(uint32_t)cvtt_f2i(s.f[1]) << 32);")

    def i_STMXCSR(self, ins):
        self.out(f"st32({self.addr(ins)}, c->mxcsr);")

    def i_LDMXCSR(self, ins):
        self.out(f"c->mxcsr = ld32({self.addr(ins)});")

    # MMX / SSE2 integer: operate on a Vec128, width 8 (mm) or 16 (xmm) bytes.
    def vdst(self, ins):
        r = ins.op0_register
        if r in XMM:
            return self.xreg(r), 16
        if r in MMX:
            return f"c->mm[{MMX[r]}]", 8
        raise Unsupported(f"vec dst {r}")

    def _int_packed(self, ins, lane: str, lanes16: int, expr: str):
        dst, width = self.vdst(ins)
        n = lanes16 if width == 16 else lanes16 // 2
        if width == 16:
            self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 d = {dst};")
        else:
            self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 d = rt_mmvec({dst});")
        self.out(f"for (int i = 0; i < {n}; i++) d.{lane}[i] = {expr};")
        self.out(f"{dst} = d;" if width == 16 else f"{dst} = d.u64[0];")

    def i_MOVD(self, ins):
        if ins.op0_kind == OpKind.REGISTER and (ins.op0_register in XMM or ins.op0_register in MMX):
            dst, width = self.vdst(ins)
            v = self.rd(ins, 1, size=32)
            if width == 16:
                self.out(f"{dst}.u64[0] = {v}; {dst}.u64[1] = 0;")
            else:
                self.out(f"{dst} = (uint64_t){v};")
        else:
            r = ins.op1_register
            src = f"{self.xreg(r)}.u32[0]" if r in XMM else f"(uint32_t)c->mm[{MMX[r]}]"
            self.wr(ins, 0, src, size=32)

    def i_MOVQ(self, ins):
        k0, k1 = ins.op0_kind, ins.op1_kind
        if k0 == OpKind.MEMORY:
            r = ins.op1_register
            src = f"{self.xreg(r)}.u64[0]" if r in XMM else f"c->mm[{MMX[r]}]"
            self.out(f"st64({self.addr(ins)}, {src});")
            return
        dst, width = self.vdst(ins)
        if k1 == OpKind.MEMORY:
            v = f"ld64({self.addr(ins)})"
        else:
            r = ins.op1_register
            v = f"{self.xreg(r)}.u64[0]" if r in XMM else f"c->mm[{MMX[r]}]"
        if width == 16:
            self.out(f"{{ uint64_t v = {v}; {dst}.u64[0] = v; {dst}.u64[1] = 0; }}")
        else:
            self.out(f"{dst} = {v};")

    def i_PADDW(self, ins):
        self._int_packed(ins, "u16", 8, "(uint16_t)(d.u16[i] + s.u16[i])")

    def i_PADDD(self, ins):
        self._int_packed(ins, "u32", 4, "d.u32[i] + s.u32[i]")

    def i_PADDB(self, ins):
        self._int_packed(ins, "u8", 16, "(uint8_t)(d.u8[i] + s.u8[i])")

    def i_PADDQ(self, ins):
        self._int_packed(ins, "u64", 2, "d.u64[i] + s.u64[i]")

    def i_PADDSW(self, ins):
        self._int_packed(ins, "i16", 8, "sat_s16(d.i16[i] + s.i16[i])")

    def i_PADDUSW(self, ins):
        self._int_packed(ins, "u16", 8, "sat_u16(d.u16[i] + s.u16[i])")

    def i_PADDUSB(self, ins):
        self._int_packed(ins, "u8", 16, "sat_u8(d.u8[i] + s.u8[i])")

    def i_PSUBW(self, ins):
        self._int_packed(ins, "u16", 8, "(uint16_t)(d.u16[i] - s.u16[i])")

    def i_PSUBD(self, ins):
        self._int_packed(ins, "u32", 4, "d.u32[i] - s.u32[i]")

    def i_PSUBB(self, ins):
        self._int_packed(ins, "u8", 16, "(uint8_t)(d.u8[i] - s.u8[i])")

    def i_PSUBQ(self, ins):
        self._int_packed(ins, "u64", 2, "d.u64[i] - s.u64[i]")

    def i_PSUBUSW(self, ins):
        self._int_packed(ins, "u16", 8, "sat_u16((int)d.u16[i] - (int)s.u16[i])")

    def i_PSUBUSB(self, ins):
        self._int_packed(ins, "u8", 16, "sat_u8((int)d.u8[i] - (int)s.u8[i])")

    def i_PSUBSW(self, ins):
        self._int_packed(ins, "i16", 8, "sat_s16(d.i16[i] - s.i16[i])")

    def i_PMULHW(self, ins):
        self._int_packed(ins, "i16", 8, "(int16_t)(((int32_t)d.i16[i] * s.i16[i]) >> 16)")

    def i_PMULLW(self, ins):
        self._int_packed(ins, "i16", 8, "(int16_t)((int32_t)d.i16[i] * s.i16[i])")

    def i_PMADDWD(self, ins):
        self._int_packed(ins, "i32", 4,
                         "(int32_t)d.i16[2*i] * s.i16[2*i] + (int32_t)d.i16[2*i+1] * s.i16[2*i+1]")

    def i_PMAXSW(self, ins):
        self._int_packed(ins, "i16", 8, "d.i16[i] > s.i16[i] ? d.i16[i] : s.i16[i]")

    def i_PMINSW(self, ins):
        self._int_packed(ins, "i16", 8, "d.i16[i] < s.i16[i] ? d.i16[i] : s.i16[i]")

    def i_PAND(self, ins):
        self._int_packed(ins, "u64", 2, "d.u64[i] & s.u64[i]")

    def i_PANDN(self, ins):
        self._int_packed(ins, "u64", 2, "~d.u64[i] & s.u64[i]")

    def i_POR(self, ins):
        self._int_packed(ins, "u64", 2, "d.u64[i] | s.u64[i]")

    def i_PXOR(self, ins):
        self._int_packed(ins, "u64", 2, "d.u64[i] ^ s.u64[i]")

    def i_PCMPEQD(self, ins):
        self._int_packed(ins, "u32", 4, "d.u32[i] == s.u32[i] ? 0xFFFFFFFFu : 0u")

    def i_PCMPEQW(self, ins):
        self._int_packed(ins, "u16", 8, "d.u16[i] == s.u16[i] ? 0xFFFF : 0")

    def i_PCMPEQB(self, ins):
        self._int_packed(ins, "u8", 16, "d.u8[i] == s.u8[i] ? 0xFF : 0")

    def i_PCMPGTD(self, ins):
        self._int_packed(ins, "u32", 4, "d.i32[i] > s.i32[i] ? 0xFFFFFFFFu : 0u")

    def i_PCMPGTW(self, ins):
        self._int_packed(ins, "u16", 8, "d.i16[i] > s.i16[i] ? 0xFFFF : 0")

    def _pshift(self, ins, lane: str, lanes16: int, bits: int, op: str):
        if ins.op1_kind == OpKind.IMMEDIATE8:
            cnt = str(ins.immediate(1) & 0xFF)
            dst, width = self.vdst(ins)
            n = lanes16 if width == 16 else lanes16 // 2
            self.out(f"Vec128 d = {dst if width == 16 else f'rt_mmvec({dst})'}; uint64_t k = {cnt};")
        else:
            dst, width = self.vdst(ins)
            n = lanes16 if width == 16 else lanes16 // 2
            self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 d = {dst if width == 16 else f'rt_mmvec({dst})'}; "
                     "uint64_t k = s.u64[0];")
        if op == "sra":
            self.out(f"for (int i = 0; i < {n}; i++) d.{lane}[i] = d.{lane}[i] >> (k > {bits - 1} ? {bits - 1} : k);")
        else:
            o = "<<" if op == "sll" else ">>"
            self.out(f"for (int i = 0; i < {n}; i++) d.{lane}[i] = k > {bits - 1} ? 0 : (d.{lane}[i] {o} k);")
        self.out(f"{dst} = d;" if width == 16 else f"{dst} = d.u64[0];")

    def i_PSLLW(self, ins):
        self._pshift(ins, "u16", 8, 16, "sll")

    def i_PSLLD(self, ins):
        self._pshift(ins, "u32", 4, 32, "sll")

    def i_PSLLQ(self, ins):
        self._pshift(ins, "u64", 2, 64, "sll")

    def i_PSRLW(self, ins):
        self._pshift(ins, "u16", 8, 16, "srl")

    def i_PSRLD(self, ins):
        self._pshift(ins, "u32", 4, 32, "srl")

    def i_PSRLQ(self, ins):
        self._pshift(ins, "u64", 2, 64, "srl")

    def i_PSRAW(self, ins):
        self._pshift(ins, "i16", 8, 16, "sra")

    def i_PSRAD(self, ins):
        self._pshift(ins, "i32", 4, 32, "sra")

    def _unpack(self, ins, lane: str, lanes16: int, high: bool):
        dst, width = self.vdst(ins)
        n = lanes16 if width == 16 else lanes16 // 2
        half = n // 2
        off = half if high else 0
        dsrc = dst if width == 16 else f"rt_mmvec({dst})"
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {dsrc}; Vec128 r = dd;")
        self.out(f"for (int i = 0; i < {half}; i++) {{ r.{lane}[2*i] = dd.{lane}[{off}+i]; "
                 f"r.{lane}[2*i+1] = s.{lane}[{off}+i]; }}")
        self.out(f"{dst} = r;" if width == 16 else f"{dst} = r.u64[0];")

    def i_PUNPCKLBW(self, ins):
        self._unpack(ins, "u8", 16, False)

    def i_PUNPCKHBW(self, ins):
        self._unpack(ins, "u8", 16, True)

    def i_PUNPCKLWD(self, ins):
        self._unpack(ins, "u16", 8, False)

    def i_PUNPCKHWD(self, ins):
        self._unpack(ins, "u16", 8, True)

    def i_PUNPCKLDQ(self, ins):
        self._unpack(ins, "u32", 4, False)

    def i_PUNPCKHDQ(self, ins):
        self._unpack(ins, "u32", 4, True)

    def i_PUNPCKLQDQ(self, ins):
        self._unpack(ins, "u64", 2, False)

    def i_PUNPCKHQDQ(self, ins):
        self._unpack(ins, "u64", 2, True)

    def _pack(self, ins, src_lane: str, dst_lane: str, lanes16_src: int, sat: str):
        dst, width = self.vdst(ins)
        n = lanes16_src if width == 16 else lanes16_src // 2
        dsrc = dst if width == 16 else f"rt_mmvec({dst})"
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 dd = {dsrc}; Vec128 r;")
        self.out(f"for (int i = 0; i < {n}; i++) {{ r.{dst_lane}[i] = {sat}(dd.{src_lane}[i]); "
                 f"r.{dst_lane}[{n}+i] = {sat}(s.{src_lane}[i]); }}")
        self.out(f"{dst} = r;" if width == 16 else f"{dst} = r.u64[0];")

    def i_PACKUSWB(self, ins):
        self._pack(ins, "i16", "u8", 8, "sat_u8")

    def i_PACKSSWB(self, ins):
        self._pack(ins, "i16", "i8", 8, "sat_s8")

    def i_PACKSSDW(self, ins):
        self._pack(ins, "i32", "i16", 4, "sat_s16")

    def i_PSHUFD(self, ins):
        imm = ins.immediate(2) & 0xFF
        d = self.xreg(ins.op0_register)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 r;")
        self.out(f"r.u32[0] = s.u32[{imm & 3}]; r.u32[1] = s.u32[{(imm >> 2) & 3}]; "
                 f"r.u32[2] = s.u32[{(imm >> 4) & 3}]; r.u32[3] = s.u32[{(imm >> 6) & 3}];")
        self.out(f"{d} = r;")

    def i_PSHUFW(self, ins):
        imm = ins.immediate(2) & 0xFF
        dst, _ = self.vdst(ins)
        self.out(f"Vec128 s = {self.xsrc(ins, 1)}; Vec128 r = s;")
        self.out(f"r.u16[0] = s.u16[{imm & 3}]; r.u16[1] = s.u16[{(imm >> 2) & 3}]; "
                 f"r.u16[2] = s.u16[{(imm >> 4) & 3}]; r.u16[3] = s.u16[{(imm >> 6) & 3}];")
        self.out(f"{dst} = r.u64[0];")

    def i_PEXTRW(self, ins):
        imm = ins.immediate(2)
        r = ins.op1_register
        if r in XMM:
            self.wr(ins, 0, f"(uint32_t){self.xreg(r)}.u16[{imm & 7}]", size=32)
        else:
            self.wr(ins, 0, f"(uint32_t)((c->mm[{MMX[r]}] >> {16 * (imm & 3)}) & 0xFFFF)", size=32)

    def i_PINSRW(self, ins):
        imm = ins.immediate(2)
        dst, width = self.vdst(ins)
        v = self.rd(ins, 1, size=16 if ins.op1_kind == OpKind.MEMORY else 32)
        if width == 16:
            self.out(f"{dst}.u16[{imm & 7}] = (uint16_t){v};")
        else:
            sh = 16 * (imm & 3)
            self.out(f"{dst} = ({dst} & ~(0xFFFFull << {sh})) | ((uint64_t)({v} & 0xFFFF) << {sh});")

    def i_PMOVMSKB(self, ins):
        r = ins.op1_register
        if r in XMM:
            s = self.xreg(r)
            self.out(f"uint32_t m = 0; for (int i = 0; i < 16; i++) m |= (uint32_t)({s}.u8[i] >> 7) << i;")
        else:
            self.out(f"Vec128 s = rt_mmvec(c->mm[{MMX[r]}]); uint32_t m = 0; "
                     "for (int i = 0; i < 8; i++) m |= (uint32_t)(s.u8[i] >> 7) << i;")
        self.wr(ins, 0, "m", size=32)

    def i_PFRCP(self, ins):
        raise Unsupported("3dnow")


class Generator:
    def __init__(self, an: Analyzer, binding: Binding):
        self.an = an
        self.binding = binding
        self.unsupported: dict[str, int] = {}
        self.producer_kind: dict[int, tuple[str, int]] = {}
        self.functions = an.functions
        self.probes: set[int] = set()
        self.tso = True

    def can_fuse(self, ins: Instruction) -> bool:
        mn = MN[ins.mnemonic]
        if mn not in FUSABLE:
            return False
        if ins.has_lock_prefix and mn not in ("XADD", "CMPXCHG"):
            return False
        n = 32
        if ins.op_count:
            k = ins.op0_kind
            if k == OpKind.REGISTER:
                n = RegisterInfo(ins.op0_register).size * 8
            elif k == OpKind.MEMORY:
                n = MemorySizeInfo(ins.memory_size).size * 8
        if n not in (8, 16, 32):
            return False
        self.producer_kind[ins.ip] = (mn, n)
        return True

    def direct_symbol(self, target: int) -> str | None:
        if target in self.binding.host_symbols:
            return self.binding.host_symbols[target]
        if target in self.functions:
            return f"f_{target:08x}"
        return None

    def gen_function(self, f: Function) -> tuple[str, set[str]]:
        fg = FuncGen(self, f)
        try:
            code = fg.generate()
        except Unsupported as e:
            code = (f"extern \"C\" void f_{f.entry:08x}(Ctx* __restrict c) {{ "
                    f"rt_trap(c, {h(f.entry)}, \"generation failed: {e}\"); }}")
        return code, fg.callees
