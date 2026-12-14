"""Create and save an analysed IDA database for a binary (idalib).

Usage: python -I tools/ida_make_db.py path/to/image.dll
Writes path/to/image.dll.i64 (IDA's default name beside the input).
"""
import sys
import time
from pathlib import Path

import idapro  # Initialize the IDA kernel before importing IDAPython.

import ida_auto
import ida_funcs
import idautils


def main():
    binary = Path(sys.argv[1]).resolve()
    start = time.time()
    if idapro.open_database(str(binary), True):
        raise SystemExit(f"failed to open {binary}")
    try:
        ida_auto.auto_wait()
        count = sum(1 for _ in idautils.Functions())
        print(f"analysed {binary.name}: {count:,} functions in {time.time() - start:.0f} s")
    finally:
        idapro.close_database(True)


if __name__ == "__main__":
    main()
