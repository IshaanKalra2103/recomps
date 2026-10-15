"""Recompile guest modules to C++.

usage: uv run python -I tools/recompile.py <Binaries dir> <out dir> [prefix ...]

Writes, per module, generated/<prefix>/fn_NNNN.cpp (functions), table.cpp (guest address ->
host function table + import bindings) and report.txt. Files are only rewritten when their
content changes so incremental builds stay incremental.
"""
import os
import sys
import time
from collections import Counter

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from dprecomp import pe  # noqa: E402
from dprecomp.analyze import Analyzer  # noqa: E402
from dprecomp.codegen import Binding, Generator  # noqa: E402
from dprecomp.project import DATA_RANGES, MODULES, NORETURN, hle_symbol  # noqa: E402

BUCKET = 0x8000  # guest code bytes per generated translation unit
BIG_LINES = 20000  # functions larger than this get their own file
HUGE_LINES = 100000


def write_if_changed(path: str, text: str) -> bool:
    if os.path.exists(path):
        with open(path) as f:
            if f.read() == text:
                return False
    with open(path, "w") as f:
        f.write(text)
    return True


def module_exports(bin_dir: str) -> dict[str, dict[str, int]]:
    out = {}
    for m in MODULES:
        img = pe.load(os.path.join(bin_dir, m.file), m.base)
        out[m.file.lower()] = img.exports
    return out


def recompile(bin_dir: str, out_root: str, cfg, exports) -> None:
    t0 = time.time()
    path = os.path.join(bin_dir, cfg.file)
    img = pe.load(path, cfg.base)
    an = Analyzer(img, NORETURN, DATA_RANGES.get(img.name, []))
    an.run()

    binding = Binding()
    import_rows = []
    for imp in img.imports:
        if imp.delay:
            continue  # leave delay-load slots to the module's own __delayLoadHelper2
        target_mod = exports.get(imp.dll)
        if target_mod is not None and imp.name in target_mod:
            va = target_mod[imp.name]
            sym = f"f_{va:08x}"
            binding.iat[imp.iat_va] = sym
            import_rows.append((imp, va, None))
        else:
            sym = hle_symbol(imp.dll, imp.name)
            binding.iat[imp.iat_va] = sym
            import_rows.append((imp, None, sym))

    gen = Generator(an, binding)
    # Debug probes: DPR_PROBES="addr,addr" (guest addresses at this module's load base).
    for tok in os.environ.get("DPR_PROBES", "").split(","):
        if tok.strip():
            a = int(tok, 16)
            if img.contains(a):
                gen.probes.add(a)
    out_dir = os.path.join(out_root, cfg.prefix)
    os.makedirs(out_dir, exist_ok=True)

    header = '#include "recomp.h"\n#include "hle_decls.h"\n'
    # Stable translation units: functions are bucketed by guest address so a change only
    # rewrites its own bucket. Very large functions get their own file and a lower
    # optimisation level (see CMakeLists: big_* -O1, huge_* -O0).
    buckets: dict[str, list[str]] = {}
    callees_of: dict[str, set[str]] = {}
    defined: set[str] = set()
    for entry in sorted(an.functions):
        code, callees = gen.gen_function(an.functions[entry])
        n = code.count("\n") + 1
        if n > BIG_LINES:
            key = f"{'huge' if n > HUGE_LINES else 'big'}_{entry:08x}"
        else:
            key = f"fn_{(entry - img.base) // BUCKET:04x}"
        buckets.setdefault(key, []).append(code)
        callees_of.setdefault(key, set()).update(callees)
        defined.add(f"f_{entry:08x}")

    written = 0
    for key, codes in buckets.items():
        decls = sorted(c for c in callees_of[key] if c.startswith("f_"))
        text = header + "".join(f'extern "C" void {d}(Ctx*);\n' for d in decls) + "\n" + "\n\n".join(codes) + "\n"
        written += write_if_changed(os.path.join(out_dir, f"{key}.cpp"), text)
    # Remove files from a previous run that no longer correspond to a bucket.
    for name in os.listdir(out_dir):
        if name.endswith(".cpp") and name != "table.cpp" and name[:-4] not in buckets:
            os.remove(os.path.join(out_dir, name))
    chunks = buckets
    hle_syms = {sym: (imp.dll, imp.name) for imp, _, sym in import_rows if sym}

    # Function table + import table.
    t = ['#include "recomp.h"', '#include "hle_decls.h"', '#include "module_table.h"']
    t += [f'extern "C" void {d}(Ctx*);' for d in sorted(defined)]
    t.append(f"static const FnEntry fns[] = {{")
    t += [f"  {{0x{e:08x}u, f_{e:08x}}}," for e in sorted(an.functions)]
    t.append("};")
    t.append("static const ImportEntry imports[] = {")
    for imp, va, sym in import_rows:
        fn = sym if sym else "nullptr"
        t.append(f'  {{0x{imp.iat_va:08x}u, "{imp.dll}", "{imp.name}", {fn}, 0x{(va or 0):08x}u}},')
    t.append("};")
    t.append(f'extern "C" const ModuleTable mod_{cfg.prefix} = {{"{cfg.file}", 0x{cfg.base:08x}u, '
             f"0x{img.entry:08x}u, fns, {len(an.functions)}, imports, {len(import_rows)}}};")
    write_if_changed(os.path.join(out_dir, "table.cpp"), "\n".join(t) + "\n")

    rep = [f"{cfg.file}: {len(an.functions)} functions in {len(chunks)} TUs, "
           f"{len(hle_syms)} HLE imports, {time.time() - t0:.0f}s"]
    rep.append(f"unsupported: {sorted(gen.unsupported.items(), key=lambda x: -x[1])}")
    rep.append(f"analysis problems: {len(an.problems)}")
    rep += ["  " + p for p in an.problems[:50]]
    write_if_changed(os.path.join(out_dir, "report.txt"), "\n".join(rep) + "\n")
    print(rep[0], f"({written} TUs changed)")
    print(rep[1])
    return hle_syms


def main() -> None:
    bin_dir, out_root = sys.argv[1], sys.argv[2]
    only = set(sys.argv[3:])
    exports = module_exports(bin_dir)
    import json
    db_path = os.path.join(out_root, "hle_symbols.json")
    all_hle: dict[str, list[str]] = json.load(open(db_path)) if os.path.exists(db_path) else {}
    for cfg in MODULES:
        if only and cfg.prefix not in only:
            continue
        for sym, (dll, name) in recompile(bin_dir, out_root, cfg, exports).items():
            all_hle[sym] = [dll, name]
    write_if_changed(db_path, json.dumps(all_hle, indent=0, sort_keys=True))
    syms = sorted(all_hle)
    # Declarations for every HLE symbol any generated module references...
    text = "#pragma once\n#include \"recomp.h\"\n" + "".join(f'extern "C" void {s}(Ctx*);\n' for s in syms)
    write_if_changed(os.path.join(out_root, "hle_decls.h"), text)
    # ...and weak fallbacks so unimplemented imports fail loudly at run time, not at link time.
    stubs = ['#include "recomp.h"', 'extern "C" void rt_unimplemented(Ctx* c, const char* dll, const char* name);']
    for s_ in syms:
        dll, name = all_hle[s_]
        stubs.append(f'extern "C" __attribute__((weak)) void {s_}(Ctx* c) {{ rt_unimplemented(c, "{dll}", "{name}"); }}')
    write_if_changed(os.path.join(out_root, "hle_stubs.cpp"), "\n".join(stubs) + "\n")


if __name__ == "__main__":
    main()
