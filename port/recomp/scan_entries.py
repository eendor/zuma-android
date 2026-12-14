"""Rebuild emitted_entries.json from the mid-function wrappers defined in
already-generated C, without regenerating it.

recompile.py writes this file itself when run with --out. This exists so that
a dispatcher change does not force regenerating and recompiling every shard:
the wrappers present in the C are, by definition, the ones that exist.

Usage:
    python recomp/scan_entries.py build/recomp/src
"""
from __future__ import annotations

import argparse
import json
import re
from pathlib import Path

DEFINITION = re.compile(r"^void (fn_[0-9a-f]{8}__at_([0-9a-f]{8}))\(Cpu \*cpu\) \{",
                        re.MULTILINE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("src", type=Path)
    args = parser.parse_args()

    entries = {}
    for shard in sorted(args.src.glob("game_*.c")):
        for match in DEFINITION.finditer(shard.read_text(encoding="utf-8")):
            entries[f"0x{match.group(2)}"] = match.group(1)

    out = args.src / "emitted_entries.json"
    out.write_text(json.dumps({"entries": dict(sorted(entries.items())),
                               "dropped": []}, indent=2), encoding="utf-8")
    print(f"mid-function wrappers defined: {len(entries):,}")
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
