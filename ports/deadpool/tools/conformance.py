"""Differential conformance tests for the code generator, with Rosetta as the x86 reference.

For every instruction form (iced `Code`) found in the guest modules, take a real instance,
point any memory operand at a scratch buffer ([ebx+16] / [rbx+16]) and run it on random
inputs twice:
  * natively as x86-64 machine code under Rosetta (same 32-bit operand semantics), and
  * through the C++ our generator emits for it (arm64),
then compare registers, defined flags, SSE registers, the x87 stack/status and scratch memory.

usage: uv run python -I tools/conformance.py <Binaries dir> [--filter SUBSTR] [--cases N]
"""
import os
import random
import struct
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from iced_x86 import (Code, Decoder, Encoder, FlowControl, Instruction, Mnemonic, OpKind,  # noqa: E402
                      Register, RegisterExt, RflagsBits)

from dprecomp import flags as fl  # noqa: E402
from dprecomp import pe  # noqa: E402
from dprecomp.analyze import Analyzer  # noqa: E402
from dprecomp.codegen import CODE_NAMES, MN, FuncGen, Generator, Binding  # noqa: E402
from dprecomp.project import MODULES  # noqa: E402

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "conf")
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

SKIP_MN = {"CALL", "JMP", "RET", "INT", "INT3", "CPUID", "RDTSC", "PUSH", "POP", "PUSHAD", "POPAD", "PUSHFD",
           "POPFD", "LEAVE", "ENTER", "OUT", "IN", "PFRCP", "NOP", "PAUSE", "WAIT", "PREFETCHT0", "PREFETCHNTA",
           "PREFETCHT1", "PREFETCHT2", "STMXCSR", "LDMXCSR", "FNSTENV", "FLDENV", "FNSAVE", "FRSTOR", "FNCLEX",
           "XLATB", "LES", "STD", "CLD", "EMMS", "FLDCW", "FNSTCW"}
FPU_LOAD = {"FLD", "FILD", "FLDZ", "FLD1", "FLDPI", "FLDL2E", "FLDLN2", "FLDLG2"}

GPR32 = [Register.EAX, Register.ECX, Register.EDX, Register.EBX, Register.ESP, Register.EBP, Register.ESI,
         Register.EDI]
STATE_SIZE = 384  # see struct layout in the generated C


def harvest(bin_dir):
    """One representative instance per Code, preferring register-only forms."""
    best = {}
    for m in MODULES:
        img = pe.load(os.path.join(bin_dir, m.file), m.base)
        an = Analyzer(img)
        an.run()
        seen = set()
        for f in an.functions.values():
            for b in f.blocks.values():
                if (b.start, b.end) in seen:
                    continue
                seen.add((b.start, b.end))
                a = b.start
                while a < b.end:
                    ins = an.decode_at(a)
                    if ins is None:
                        break
                    a = ins.next_ip
                    code = ins.code
                    mn = MN[ins.mnemonic]
                    if mn in SKIP_MN or ins.flow_control != FlowControl.NEXT:
                        continue
                    if ins.has_rep_prefix or ins.has_repe_prefix or ins.has_repne_prefix or ins.has_lock_prefix:
                        continue
                    if ins.segment_prefix not in (Register.NONE, Register.DS, Register.SS):
                        continue
                    if mn.startswith(("MOVS", "STOS", "LODS", "SCAS", "CMPS")) and "XMM" not in CODE_NAMES[code]:
                        continue
                    has_mem = any(ins.op_kind(i) == OpKind.MEMORY for i in range(ins.op_count))
                    uses_esp = any(ins.op_kind(i) == OpKind.REGISTER and ins.op_register(i) in (Register.ESP, Register.SP)
                                   for i in range(ins.op_count))
                    if uses_esp:
                        continue
                    if any(ins.op_kind(i) == OpKind.REGISTER and RegisterExt.is_segment_register(ins.op_register(i))
                           for i in range(ins.op_count)):
                        continue
                    if has_mem and ins.memory_index != Register.NONE:
                        continue
                    prev = best.get(code)
                    if prev is None or (has_mem_of(prev) and not has_mem):
                        best[code] = ins
    return best


def has_mem_of(ins):
    return any(ins.op_kind(i) == OpKind.MEMORY for i in range(ins.op_count))


def rewrite(ins):
    """Return (bytes32, bytes64, ins32) with memory operands pointing at the scratch area."""
    i32 = Instruction.copy(ins) if hasattr(Instruction, "copy") else ins.copy()
    i64 = ins.copy()
    if has_mem_of(ins):
        i32.memory_base = Register.EBX
        i32.memory_displacement = 16
        i64.memory_base = Register.RBX
        i64.memory_displacement = 16
        # The x86 harness keeps the scratch pointer in rbx; avoid instructions that write ebx.
    e32 = Encoder(32)
    e32.encode(i32, 0x401000)
    b32 = e32.take_buffer()
    e64 = Encoder(64)
    e64.encode(i64, 0x401000)
    b64 = e64.take_buffer()
    i32d = Decoder(32, b32, ip=0x401000).decode()
    return b32, b64, i32d


def writes_reg(ins, reg_full):
    for i in range(ins.op_count):
        if ins.op_kind(i) == OpKind.REGISTER:
            r = ins.op_register(i)
            if r in (Register.EBX, Register.BX, Register.BL, Register.BH) and reg_full == Register.EBX:
                return True
    return False


def fpu_depth_needed(ins):
    mn = MN[ins.mnemonic]
    if not mn.startswith("F"):
        return 0
    if mn in FPU_LOAD:
        return 2
    return 4


def gen_inputs(n, rng):
    special32 = [0, 1, 2, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x80000001, 0x7F, 0x80, 0xFF, 0x100, 0xFFFF, 0x8000,
                 0x10000, 31, 32, 33, 0x12345678, 0xDEADBEEF]
    fspecial = [0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, -2.5, 3.75, 1e10, -1e10, 1e-40, float("inf"), float("-inf"),
                float("nan"), 2147483647.5, -2147483648.5, 4294967296.0, 0.3333333, 100.0, 65535.5]
    out = []
    for _ in range(n):
        regs = []
        for k in range(8):
            if k == 4:
                regs.append(0)
                continue
            v = rng.choice(special32) if rng.random() < 0.4 else rng.getrandbits(32)
            if rng.random() < 0.2:
                v = rng.getrandbits(8)
            regs.append(v)
        flags = 0x202
        for bit in (0x1, 0x4, 0x10, 0x40, 0x80, 0x800):
            if rng.random() < 0.5:
                flags |= bit
        st = []
        for _ in range(8):
            st.append(rng.choice(fspecial) if rng.random() < 0.4 else rng.uniform(-1000, 1000))
        xmm = b""
        for _ in range(8):
            lanes = []
            for _ in range(4):
                r = rng.random()
                if r < 0.3:
                    lanes.append(struct.pack("<f", rng.choice(fspecial)))
                elif r < 0.6:
                    lanes.append(struct.pack("<f", rng.uniform(-100, 100)))
                else:
                    lanes.append(struct.pack("<I", rng.getrandbits(32)))
            xmm += b"".join(lanes)
        mem = bytes(rng.getrandbits(8) for _ in range(64))
        if rng.random() < 0.5:
            mem = struct.pack("<d", rng.choice(fspecial) if rng.random() < 0.5 else rng.uniform(-1e4, 1e4)) * 8
        out.append((regs, flags, st, xmm, mem))
    return out


def pack_state(regs, flags, st, xmm, mem, fcount):
    b = struct.pack("<8I", *regs)
    b += struct.pack("<Q", flags)
    b += struct.pack("<II", fcount, 0)
    b += struct.pack("<8d", *st)
    b += xmm
    b += mem
    b += bytes(16)  # pad
    b += xmm[:64]   # mm0..mm7 initial values
    b += bytes(STATE_SIZE - len(b))
    return b


def emit_cpp(idx, ins32, b32=None):
    """C++ for one test using the real generator's instruction emitter."""
    an = Analyzer.__new__(Analyzer)
    gen = Generator.__new__(Generator)
    gen.an = an
    gen.binding = Binding()
    gen.unsupported = {}
    gen.producer_kind = {}
    gen.functions = {}
    fg = FuncGen(gen, None)
    info = fl.FlagInfo()
    insns = [ins32]
    if b32 is not None and len(b32) > ins32.len:
        dec = Decoder(32, b32, ip=0x401000)
        insns = [dec.decode(), dec.decode()]
        prod, cons = insns
        if gen.can_fuse(prod):
            info.fused[cons.ip] = prod.ip
            info.capture.add(prod.ip)
        else:
            info.materialize[prod.ip] = fl.flags_written(prod)
    else:
        info.materialize[ins32.ip] = fl.flags_written(ins32)
    fg.finfo = info
    for ins in insns:
        fg.emit_insn(ins)
    decls = "".join(f"uint32_t ca_{p:x}, cb_{p:x}, cr_{p:x}, cc_{p:x}; " for p in sorted(fg.captures))
    body = decls + "\n    ".join(fg.lines)
    return body, gen.unsupported


def main():
    bin_dir = sys.argv[1]
    flt = sys.argv[sys.argv.index("--filter") + 1] if "--filter" in sys.argv else None
    ncases = int(sys.argv[sys.argv.index("--cases") + 1]) if "--cases" in sys.argv else 64
    os.makedirs(OUT, exist_ok=True)
    forms = harvest(bin_dir)
    rng = random.Random(1234)
    tests = []
    for code, ins in sorted(forms.items()):
        name = CODE_NAMES[code]
        if flt and flt not in name:
            continue
        try:
            b32, b64, i32 = rewrite(ins)
        except Exception:
            continue
        if has_mem_of(ins) and writes_reg(i32, Register.EBX):
            continue
        tests.append((name, b32, b64, i32))
    if "--pairs" in sys.argv:
        pairs = []
        producers = [(n, b32, b64, i) for (n, b32, b64, i) in tests
                     if MN[i.mnemonic] in ("ADD", "SUB", "CMP", "AND", "OR", "XOR", "TEST", "INC", "DEC", "NEG",
                                           "ADC", "SBB") and not has_mem_of(i)
                     and not any(i.op_kind(k) == OpKind.REGISTER and i.op_register(k) in
                                 (Register.ECX, Register.CX, Register.CL, Register.CH) for k in range(i.op_count))]
        for (n, b32, b64, i) in producers:
            for cc in range(16):
                setcc = bytes([0x0F, 0x90 + cc, 0xC5])  # setcc ch
                pairs.append((f"{n}+SETcc{cc:x}", bytes(b32) + setcc, bytes(b64) + setcc, i))
        tests = pairs
    print(f"{len(tests)} instruction forms")

    # x86-64 reference harness
    asm = [".intel_syntax noprefix", ".text"]
    for t, (name, b32, b64, i32) in enumerate(tests):
        depth = fpu_depth_needed(i32)
        asm += [f".globl _x86_test_{t}", f"_x86_test_{t}:  # {name}",
                "  push rbx", "  push rbp", "  push r12", "  push r13", "  push r14", "  push r15",
                "  mov r15, rdi", "  fninit", "  sub rsp, 8", "  mov word ptr [rsp], 0x27F", "  fldcw [rsp]", "  add rsp, 8"]
        for k in reversed(range(depth)):
            asm.append(f"  fld qword ptr [r15 + {48 + 8 * k}]")
        for k in range(8):
            asm.append(f"  movups xmm{k}, [r15 + {112 + 16 * k}]")
        if depth == 0:
            for k in range(8):
                asm.append(f"  movq mm{k}, [r15 + {320 + 8 * k}]")
        asm += ["  push qword ptr [r15 + 32]", "  popfq",
                "  mov eax, [r15 + 0]", "  mov ecx, [r15 + 4]", "  mov edx, [r15 + 8]",
                "  mov ebp, [r15 + 20]", "  mov esi, [r15 + 24]", "  mov edi, [r15 + 28]"]
        if has_mem_of(i32):
            asm.append("  lea rbx, [r15 + 240 - 16]")
        else:
            asm.append("  mov ebx, [r15 + 12]")
        asm.append("  .byte " + ",".join(f"0x{x:02x}" for x in b64))
        asm += ["  pushfq", "  pop qword ptr [r15 + 32]",
                "  mov [r15 + 0], eax", "  mov [r15 + 4], ecx", "  mov [r15 + 8], edx",
                "  mov [r15 + 20], ebp", "  mov [r15 + 24], esi", "  mov [r15 + 28], edi"]
        if not has_mem_of(i32):
            asm.append("  mov [r15 + 12], ebx")
        for k in range(8):
            asm.append(f"  movups [r15 + {112 + 16 * k}], xmm{k}")
        if depth == 0:
            for k in range(8):
                asm.append(f"  movq [r15 + {320 + 8 * k}], mm{k}")
            asm.append("  emms")
        # x87: status word and remaining stack (depth after the instruction)
        asm += ["  fnstsw ax", "  mov [r15 + 44], ax"]
        for k in range(8):
            asm.append(f"  fstp qword ptr [r15 + {48 + 8 * k}]")
        asm += ["  pop r15", "  pop r14", "  pop r13", "  pop r12", "  pop rbp", "  pop rbx", "  ret"]
    asm.append(".data")
    asm.append(".globl _x86_tests")
    asm.append("_x86_tests:")
    for t in range(len(tests)):
        asm.append(f"  .quad _x86_test_{t}")
    asm.append(f".globl _x86_count\n_x86_count: .long {len(tests)}")
    open(os.path.join(OUT, "x86_tests.s"), "w").write("\n".join(asm) + "\n")
    main_c = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef void (*fn)(void*);
extern fn x86_tests[];
extern int x86_count;
int main(int argc, char** argv) {
    FILE* in = fopen(argv[1], "rb"); FILE* out = fopen(argv[2], "wb");
    int ncases = atoi(argv[3]);
    unsigned char st[384] __attribute__((aligned(16)));
    for (int t = 0; t < x86_count; t++)
        for (int k = 0; k < ncases; k++) {
            fread(st, 1, 384, in);
            x86_tests[t](st);
            fwrite(st, 1, 384, out);
        }
    fclose(out);
    return 0;
}
'''
    open(os.path.join(OUT, "x86_main.c"), "w").write(main_c)

    # arm64 side through our generator
    cpp = ['#include "recomp.h"', "#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>",
           "uint8_t* g_mem;",
           'extern "C" void rt_call_indirect(Ctx*, uint32_t) { abort(); }',
           'extern "C" void rt_trap(Ctx*, uint32_t, const char* w) { fprintf(stderr, "trap %s\\n", w); exit(2); }',
           'extern "C" void rt_bad_switch(Ctx*, uint32_t, uint32_t) { abort(); }',
           'extern "C" void rt_cpuid(Ctx*) {}', 'extern "C" uint64_t rt_rdtsc(void) { return 0; }',
           'extern "C" void rt_int(Ctx*, uint32_t, uint32_t) {}',
           'extern "C" double rt_ld80(uint8_t*, uint32_t) { return 0; }',
           'extern "C" void rt_st80(uint8_t*, uint32_t, double) {}',
           'extern "C" void rt_fnstenv(Ctx*, uint32_t) {}', 'extern "C" void rt_fldenv(Ctx*, uint32_t) {}',
           'extern "C" void rt_fnsave(Ctx*, uint32_t) {}', 'extern "C" void rt_frstor(Ctx*, uint32_t) {}',
           "struct alignas(16) S { uint32_t r[8]; uint64_t flags; uint32_t fcount, fsw; double st[8]; uint8_t xmm[8][16]; uint8_t mem[64]; uint8_t pad[16]; uint64_t mm[8]; };",
           "static_assert(sizeof(S) == 384, \"layout\");"]
    unsupported_total = {}
    for t, (name, b32, b64, i32) in enumerate(tests):
        body, uns = emit_cpp(t, i32, b32 if "--pairs" in sys.argv else None)
        for k, v in uns.items():
            unsupported_total[k] = unsupported_total.get(k, 0) + v
        depth = fpu_depth_needed(i32)
        mem_ea = "0x1000u" if has_mem_of(i32) else "s->r[3]"
        cpp.append(f"// {name}")
        cpp.append(f"static void arm_test_{t}(S* s) {{")
        cpp.append("  Ctx cx; memset(&cx, 0, sizeof cx); Ctx* __restrict c = &cx; uint8_t* const M = g_mem;")
        cpp.append("  memcpy(M + 0x1010, s->mem, 64);")
        cpp.append("  uint32_t eax = s->r[0], ecx = s->r[1], edx = s->r[2], esp = 0x8000, ebp = s->r[5], esi = s->r[6], edi = s->r[7];")
        cpp.append(f"  uint32_t ebx = {mem_ea};")
        cpp.append("  bool CF = s->flags & 1, PF = (s->flags >> 2) & 1, AF = (s->flags >> 4) & 1, ZF = (s->flags >> 6) & 1, SF = (s->flags >> 7) & 1, OF = (s->flags >> 11) & 1;")
        cpp.append("  memcpy(cx.xmm, s->xmm, 128); memcpy(cx.mm, s->mm, 64); cx.fcw = 0x27F; cx.mxcsr = 0x1F80; cx.ftop = 0;")
        cpp.append(f"  for (int k = {depth} - 1; k >= 0; k--) fpush(c, s->st[k]);")
        cpp.append(f"  int depth_in = {depth};")
        cpp.append("  {")
        cpp.append("    " + body)
        cpp.append("  }")
        cpp.append("  s->r[0] = eax; s->r[1] = ecx; s->r[2] = edx; s->r[5] = ebp; s->r[6] = esi; s->r[7] = edi;")
        if not has_mem_of(i32):
            cpp.append("  s->r[3] = ebx;")
        cpp.append("  s->flags = (s->flags & ~0x8D5ull) | (CF ? 1 : 0) | (PF ? 4 : 0) | (AF ? 16 : 0) | (ZF ? 64 : 0) | (SF ? 128 : 0) | (OF ? 2048 : 0);")
        cpp.append("  memcpy(s->xmm, cx.xmm, 128); memcpy(s->mem, M + 0x1010, 64); memcpy(s->mm, cx.mm, 64);")
        cpp.append("  s->fsw = (cx.fsw & ~0x3800) | ((cx.ftop & 7) << 11);")
        cpp.append("  int live = (int)((8 - cx.ftop) & 7); if (cx.ftop == 0 && depth_in > 0 && live == 0) live = 0; s->fcount = live;")
        cpp.append("  for (int k = 0; k < 8; k++) s->st[k] = k < live ? FST(k) : 0.0;")
        cpp.append("}")
    cpp.append("typedef void (*tfn)(S*);")
    cpp.append("static tfn tests[] = {" + ", ".join(f"arm_test_{t}" for t in range(len(tests))) + "};")
    cpp.append(r'''
#include <sys/mman.h>
int main(int argc, char** argv) {
    g_mem = (uint8_t*)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    FILE* in = fopen(argv[1], "rb"); FILE* out = fopen(argv[2], "wb");
    int ncases = atoi(argv[3]);
    S s;
    for (size_t t = 0; t < sizeof tests / sizeof tests[0]; t++)
        for (int k = 0; k < ncases; k++) {
            fread(&s, 1, sizeof s, in);
            tests[t](&s);
            fwrite(&s, 1, sizeof s, out);
        }
    fclose(out);
    return 0;
}
''')
    open(os.path.join(OUT, "arm_tests.cpp"), "w").write("\n".join(cpp) + "\n")
    if unsupported_total:
        print("generator unsupported:", unsupported_total)

    # inputs
    with open(os.path.join(OUT, "inputs.bin"), "wb") as f:
        for name, b32, b64, i32 in tests:
            depth = fpu_depth_needed(i32)
            for regs, flags, st, xmm, mem in gen_inputs(ncases, rng):
                mn = MN[i32.mnemonic]
                if mn == "F2XM1":
                    st = [max(-1.0, min(1.0, v)) if v == v else 0.5 for v in st]
                if mn in ("FPTAN", "FSIN", "FCOS", "FSINCOS", "FPREM", "FPREM1"):
                    st = [v if (v == v and abs(v) < 1e9) else 1.25 for v in st]
                if mn in ("DIV", "IDIV"):
                    # avoid #DE: non-zero divisors, dividend that fits (edx:eax small and positive)
                    for r in range(8):
                        if r != 4:
                            regs[r] |= 0x01010101
                    regs[0] &= 0x7F  # al/ax/eax small positive
                    regs[2] = 0
                    mem = bytes(b | 1 for b in mem)
                f.write(pack_state(regs, flags, st, xmm, mem, depth))

    # build + run
    def run(cmd, **kw):
        r = subprocess.run(cmd, capture_output=True, text=True, **kw)
        if r.returncode != 0:
            print(" ".join(cmd), "\n", r.stdout[-3000:], r.stderr[-3000:])
            sys.exit(1)

    run(["clang", "-arch", "x86_64", "-O1", os.path.join(OUT, "x86_main.c"), os.path.join(OUT, "x86_tests.s"),
         "-o", os.path.join(OUT, "x86_ref")])
    run(["clang++", "-std=c++20", "-O1", "-w", "-fwrapv", "-I", os.path.join(ROOT, "runtime", "include"),
         os.path.join(OUT, "arm_tests.cpp"), "-o", os.path.join(OUT, "arm_gen")])
    run(["arch", "-x86_64", os.path.join(OUT, "x86_ref"), os.path.join(OUT, "inputs.bin"),
         os.path.join(OUT, "x86_out.bin"), str(ncases)])
    run([os.path.join(OUT, "arm_gen"), os.path.join(OUT, "inputs.bin"), os.path.join(OUT, "arm_out.bin"), str(ncases)])

    ref = open(os.path.join(OUT, "x86_out.bin"), "rb").read()
    got = open(os.path.join(OUT, "arm_out.bin"), "rb").read()
    inp = open(os.path.join(OUT, "inputs.bin"), "rb").read()
    fails = 0
    report = []
    for t, (name, b32, b64, i32) in enumerate(tests):
        undefined = eflags_bits(i32.rflags_undefined)
        bad = 0
        example = None
        for k in range(ncases):
            o = (t * ncases + k) * STATE_SIZE
            a, b, x = ref[o:o + STATE_SIZE], got[o:o + STATE_SIZE], inp[o:o + STATE_SIZE]
            diffs = compare(a, b, i32, undefined)
            if diffs:
                bad += 1
                if example is None:
                    example = (diffs, x)
        if bad:
            fails += 1
            diffs, x = example
            regs_in = struct.unpack("<8I", x[:32])
            fl_in = struct.unpack("<Q", x[32:40])[0]
            report.append(f"FAIL {name:40s} {bad}/{ncases}  [{bytes(b32).hex()}] {i32}\n      in: regs={[hex(r) for r in regs_in]} fl={fl_in:#x}\n      {diffs}")
    print("\n".join(report))
    print(f"{len(tests) - fails}/{len(tests)} forms match")


def eflags_bits(iced_bits):
    m = 0
    for ib, eb in ((RflagsBits.OF, 0x800), (RflagsBits.SF, 0x80), (RflagsBits.ZF, 0x40), (RflagsBits.AF, 0x10),
                   (RflagsBits.CF, 0x1), (RflagsBits.PF, 0x4)):
        if iced_bits & ib:
            m |= eb
    return m


def compare(a, b, ins, undefined):
    diffs = []
    ra = struct.unpack("<8I", a[:32])
    rb = struct.unpack("<8I", b[:32])
    for i, nm in enumerate(["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]):
        if i == 4 or (i == 3 and has_mem_of(ins)):
            continue
        if ra[i] != rb[i]:
            diffs.append(f"{nm} {ra[i]:#x} != {rb[i]:#x}")
    fa = struct.unpack("<Q", a[32:40])[0] & 0x8D5 & ~undefined
    fb = struct.unpack("<Q", b[32:40])[0] & 0x8D5 & ~undefined
    if fa != fb and "--pairs" not in sys.argv:
        diffs.append(f"flags {fa:#x} != {fb:#x} (undefined mask {undefined:#x})")
    for k in range(8):
        xa = a[112 + 16 * k:128 + 16 * k]
        xb = b[112 + 16 * k:128 + 16 * k]
        if xa != xb:
            # tolerate approximation differences for rcp/rsqrt
            mn = MN[ins.mnemonic]
            if mn in ("RCPSS", "RCPPS", "RSQRTSS", "RSQRTPS") and close_floats(xa, xb, 1e-3):
                continue
            if both_nan_lanes(xa, xb):
                continue
            diffs.append(f"xmm{k} {xa.hex()} != {xb.hex()}")
    if a[240:304] != b[240:304]:
        diffs.append("mem differs")
    if a[320:384] != b[320:384] and not MN[ins.mnemonic].startswith("F"):
        diffs.append(f"mm regs {a[320:384].hex()} != {b[320:384].hex()}")
    mn = MN[ins.mnemonic]
    if mn.startswith("F"):
        swa = struct.unpack("<H", a[44:46])[0] & 0x4700
        swb = struct.unpack("<H", b[44:46])[0] & 0x4700
        topa = (struct.unpack("<H", a[44:46])[0] >> 11) & 7
        topb = (struct.unpack("<H", b[44:46])[0] >> 11) & 7
        if topa != topb:
            diffs.append(f"x87 TOP {topa} != {topb}")
        if mn in ("FCOM", "FCOMP", "FCOMPP", "FUCOM", "FUCOMP", "FUCOMPP", "FTST", "FXAM", "FICOM", "FICOMP") and swa != swb:
            diffs.append(f"fsw C-bits {swa:#x} != {swb:#x}")
        sta = struct.unpack("<8d", a[48:112])
        stb = struct.unpack("<8d", b[48:112])
        live = struct.unpack("<I", b[40:44])[0]
        for k in range(min(live, 8)):
            x, y = sta[k], stb[k]
            if x != y and not (x != x and y != y):
                if abs(x - y) <= 1e-12 * max(abs(x), abs(y)):
                    continue
                if mn in ("FSIN", "FCOS", "FPTAN", "FPATAN", "FYL2X", "F2XM1", "FSINCOS", "FSCALE") and abs(x - y) <= 1e-9 * max(1, abs(x)):
                    continue
                diffs.append(f"st{k} {x!r} != {y!r}")
    return diffs


def close_floats(a, b, tol):
    fa = struct.unpack("<4f", a)
    fb = struct.unpack("<4f", b)
    return all((x == y) or (x != x and y != y) or abs(x - y) <= tol * max(1.0, abs(x)) for x, y in zip(fa, fb))


def both_nan_lanes(a, b):
    fa = struct.unpack("<4I", a)
    fb = struct.unpack("<4I", b)
    for x, y in zip(fa, fb):
        if x == y:
            continue
        xn = (x & 0x7F800000) == 0x7F800000 and (x & 0x7FFFFF)
        yn = (y & 0x7F800000) == 0x7F800000 and (y & 0x7FFFFF)
        if not (xn and yn):
            return False
    return True


if __name__ == "__main__":
    main()
