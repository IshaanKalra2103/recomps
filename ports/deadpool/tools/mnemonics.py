"""Mnemonic-level census across one or more PE images (what the code generator must cover).

usage: uv run python -I tools/mnemonics.py <file>...
"""
import os
import sys
from collections import Counter

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from iced_x86 import Mnemonic  # noqa: E402

from dprecomp import pe  # noqa: E402
from dprecomp.analyze import Analyzer  # noqa: E402

MN = {v: k for k, v in Mnemonic.__dict__.items() if not k.startswith("_")}


def main() -> None:
    total = Counter()
    for path in sys.argv[1:]:
        img = pe.load(path)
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
                    name = MN[ins.mnemonic]
                    if ins.has_rep_prefix or ins.has_repe_prefix:
                        name = "rep " + name
                    if ins.has_repne_prefix:
                        name = "repne " + name
                    if ins.has_lock_prefix:
                        name = "lock " + name
                    total[name] += 1
                    a = ins.next_ip
    for name, n in sorted(total.items(), key=lambda x: -x[1]):
        print(f"{n} {name}")


if __name__ == "__main__":
    main()
