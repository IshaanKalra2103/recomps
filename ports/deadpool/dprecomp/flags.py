"""Per-function EFLAGS dataflow: liveness and reaching producers.

Assumptions (hold for compiler-generated code):
  * flags are undefined on function entry and dead at ret / tail calls / traps;
  * a call clobbers all arithmetic flags (callees never return results in flags).

Each consumer is then either *fused* (all flags it reads come from one producer, whose
operands are captured and turned into a direct comparison) or *materialized* (it reads
per-flag bool locals that every reaching producer must write).
"""
from __future__ import annotations

from typing import Callable

from iced_x86 import FlowControl, Instruction, RflagsBits

from .analyze import T_FALL, T_JCC, T_JMP, T_SWITCH, Function

OF, SF, ZF, AF, CF, PF = (RflagsBits.OF, RflagsBits.SF, RflagsBits.ZF, RflagsBits.AF,
                          RflagsBits.CF, RflagsBits.PF)
ARITH = OF | SF | ZF | AF | CF | PF
FLAG_LIST = [(CF, "CF"), (PF, "PF"), (AF, "AF"), (ZF, "ZF"), (SF, "SF"), (OF, "OF")]

ENTRY = -1  # pseudo producer: undefined flags at function entry
CLOBBER = -2  # pseudo producer: flags clobbered by a call


def flags_read(ins: Instruction) -> int:
    return ins.rflags_read & ARITH


def flags_written(ins: Instruction) -> int:
    if ins.flow_control in (FlowControl.CALL, FlowControl.INDIRECT_CALL):
        return ARITH
    return ins.rflags_modified & ARITH


class FlagInfo:
    """Results for one function."""

    def __init__(self) -> None:
        self.live_after: dict[int, int] = {}  # insn ip -> flags live after it
        self.fused: dict[int, int] = {}  # consumer ip -> producer ip
        self.capture: set[int] = set()  # producers whose operands must be captured
        self.materialize: dict[int, int] = {}  # producer ip -> flags to write to bools
        self.undefined_reads: list[int] = []  # consumers that may read entry/clobbered flags


def analyze(f: Function, block_insns: dict[int, list[Instruction]],
            can_fuse: Callable[[Instruction], bool]) -> FlagInfo:
    info = FlagInfo()
    blocks = f.blocks
    succs = {}
    for s, b in blocks.items():
        if b.term in (T_FALL, T_JMP, T_JCC, T_SWITCH):
            succs[s] = [t for t in b.succs if t in blocks]
        else:
            succs[s] = []
    preds: dict[int, list[int]] = {s: [] for s in blocks}
    for s, ss in succs.items():
        for t in ss:
            preds[t].append(s)

    # --- liveness (backward) ---
    rw = {s: [(flags_read(i), flags_written(i)) for i in block_insns[s]] for s in blocks}
    live_in = {s: 0 for s in blocks}
    work = list(blocks)
    while work:
        s = work.pop()
        live = 0
        for t in succs[s]:
            live |= live_in[t]
        for r, w in reversed(rw[s]):
            live = (live & ~w) | r
        if live != live_in[s]:
            live_in[s] = live
            work.extend(preds[s])
    for s in blocks:
        live = 0
        for t in succs[s]:
            live |= live_in[t]
        insns = block_insns[s]
        for (r, w), ins in zip(reversed(rw[s]), reversed(insns)):
            info.live_after[ins.ip] = live
            live = (live & ~w) | r

    # --- reaching producers (forward), only for flags that are ever read ---
    if not any(r for s in blocks for r, _ in rw[s]):
        return info
    empty = {bit: frozenset() for bit, _ in FLAG_LIST}
    state_in: dict[int, dict] = {s: None for s in blocks}
    state_in[f.entry] = {bit: frozenset([ENTRY]) for bit, _ in FLAG_LIST}
    order = sorted(blocks)
    changed = True
    out_cache: dict[int, dict] = {}
    while changed:
        changed = False
        for s in order:
            st = state_in[s]
            if st is None:
                continue
            cur = dict(st)
            for ins, (r, w) in zip(block_insns[s], rw[s]):
                if w:
                    pid = CLOBBER if ins.flow_control in (FlowControl.CALL, FlowControl.INDIRECT_CALL) else ins.ip
                    for bit, _ in FLAG_LIST:
                        if w & bit:
                            cur[bit] = frozenset([pid])
            out_cache[s] = cur
            for t in succs[s]:
                old = state_in[t]
                if old is None:
                    state_in[t] = dict(cur)
                    changed = True
                else:
                    merged = {bit: old[bit] | cur[bit] for bit, _ in FLAG_LIST}
                    if merged != old:
                        state_in[t] = merged
                        changed = True

    by_ip = {i.ip: i for s in order for i in block_insns[s]}
    for s in order:
        st = state_in[s]
        cur = dict(st) if st is not None else dict(empty)
        for ins, (r, w) in zip(block_insns[s], rw[s]):
            if r:
                producers = set()
                per_flag = []
                for bit, _ in FLAG_LIST:
                    if r & bit:
                        per_flag.append(cur[bit])
                        producers |= cur[bit]
                if ENTRY in producers or CLOBBER in producers:
                    info.undefined_reads.append(ins.ip)
                real = {p for p in producers if p >= 0}
                if len(producers) == 1 and len(real) == 1 and all(len(x) == 1 for x in per_flag) \
                        and can_fuse(by_ip[next(iter(real))]):
                    p = next(iter(real))
                    info.fused[ins.ip] = p
                    info.capture.add(p)
                else:
                    for bit, _ in FLAG_LIST:
                        if r & bit:
                            for p in cur[bit]:
                                if p >= 0:
                                    info.materialize[p] = info.materialize.get(p, 0) | bit
            if w:
                pid = CLOBBER if ins.flow_control in (FlowControl.CALL, FlowControl.INDIRECT_CALL) else ins.ip
                for bit, _ in FLAG_LIST:
                    if w & bit:
                        cur[bit] = frozenset([pid])
    return info
