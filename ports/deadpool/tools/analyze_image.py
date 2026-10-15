"""Run function discovery on a PE and print coverage + instruction statistics.

usage: uv run python -I tools/analyze_image.py <file> [--top N]
"""
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from dprecomp import pe  # noqa: E402
from dprecomp.analyze import Analyzer  # noqa: E402

NORETURN = {
    "kernel32.dll!ExitProcess", "kernel32.dll!ExitThread", "kernel32.dll!TerminateProcess",
    "kernel32.dll!RaiseException", "msvcr100.dll!_CxxThrowException", "msvcr100.dll!exit",
    "msvcr100.dll!_exit", "msvcr100.dll!_invoke_watson", "msvcr100.dll!?terminate@@YAXXZ",
    "msvcr100.dll!_amsg_exit", "msvcr90.dll!_CxxThrowException", "msvcr90.dll!exit",
    "msvcr90.dll!_exit", "msvcr90.dll!?terminate@@YAXXZ", "msvcr90.dll!_amsg_exit",
    "kernel32.dll!FatalAppExitA",
}


def main() -> None:
    path = sys.argv[1]
    top = int(sys.argv[sys.argv.index("--top") + 1]) if "--top" in sys.argv else 60
    t0 = time.time()
    img = pe.load(path)
    an = Analyzer(img, NORETURN)
    an.run()
    st = an.stats()
    text = sum(s.size for s in img.sections if s.executable)
    print(f"{img.name}: {st['functions']} functions, {st['instructions']} insns, "
          f"{st['code_bytes']}/{text} code bytes decoded ({100 * st['code_bytes'] / text:.1f}%), "
          f"{len(an.case_labels)} case labels, {len(an.data_in_code)} data-in-code regions, "
          f"{time.time() - t0:.0f}s")
    print("terminators:", dict(st["terms"]))
    unexplained = an.unexplained_code_relocs()
    print(f"unexplained reloc slots in code: {len(unexplained)}", [hex(x) for x in unexplained[:20]])
    print(f"problems: {len(an.problems)}")
    for p in an.problems[:20]:
        print("  ", p)
    print(f"distinct instruction forms: {len(st['codes'])}")
    for name, n in st["codes"].most_common(top):
        print(f"  {n:8d} {name}")
    rare = [n for n, c in st["codes"].items() if c < 5]
    print(f"rare forms (<5 uses): {len(rare)}")


if __name__ == "__main__":
    main()
