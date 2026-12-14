"""Lists stored code pointers that no translated function or entry covers.

Every address the program could jump to through a table should be listed as
translated; anything printed here is a likely crash. Run after lift.ps1.
"""
import pathlib
import re
import struct
import sys

import pefile

work = pathlib.Path(__file__).parent / "work" / (sys.argv[1] if len(sys.argv) > 1 else "zd")
pe = pefile.PE(str(work / "Zuma.exe"))
base = pe.OPTIONAL_HEADER.ImageBase
code = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
        for s in pe.sections if s.Characteristics & 0x20000000]

known = set()
for path in (work / "src").glob("*.c"):
    text = path.read_text()
    known.update(int(a, 16) for a in re.findall(r"case 0x([0-9a-f]{8})u", text))
    known.update(int(a, 16) for a in re.findall(r"\bfn_([0-9a-f]{8})\b", text))

missing = []
for section in pe.sections:
    if section.Characteristics & 0x20000000:
        continue
    blob = section.get_data()
    for offset in range(0, len(blob) - 3, 4):
        value = struct.unpack_from("<I", blob, offset)[0]
        if value in known or not any(a <= value < b for a, b in code):
            continue
        before = pe.get_data(value - base - 5, 5)
        # Only addresses where a routine or handler could plausibly begin.
        if before[4] in (0xC3, 0xCC, 0x90) or before[3] == 0xEB or before[0] == 0xE9:
            missing.append((value, base + section.VirtualAddress + offset))

print(f"{len(missing)} stored pointers without translated code")
for target, where in sorted(missing):
    print(f"  {target:#010x} (stored at {where:#010x})")
