"""Find code addresses the image stores as data that are not function entries.

MSVC x86 structured exception handling records handler and filter funclets at
addresses inside a function, and the unwinder calls them indirectly. Those
addresses are not function entry points, so the dispatcher cannot resolve them
and the recompiled function has no way in at that offset.

Every absolute address stored anywhere in a PE appears in the base relocation
table, because the loader has to fix it up if the image moves. So reading the
relocated dwords gives the complete set of stored pointers with no guessing:
any value landing inside an executable section is a code pointer, and any such
pointer that is not a known function entry needs a mid-function entry.

Direct branches and fallthroughs need the same treatment. MSVC shares code
between functions, and an IDA chunk can end in a jump, call or fallthrough to
the middle of another function, with no relocation. The lifter turns
such transfers into dispatcher lookups, so every target that
is neither decoded in the branching function nor a function entry gets an
entry in the function that contains it. The decode here must match the
lifter's (a linear decode of each chunk), or the two would disagree about which
targets are local.

Usage:
    python recomp/gen_entrypoints.py build/recomp/game.json \
        ../Battle_Realms_F.exe build/recomp/entrypoints.json
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
from collections import defaultdict
from pathlib import Path

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs

sys.path.insert(0, str(Path(__file__).resolve().parent))
from eh_frames import collect_eh
from lift import has_fallthrough

# Mnemonics whose immediate operand is a branch target. Conditional jumps all
# start with "j", as do jmp and jcxz/jecxz.
BRANCH_PREFIXES = ("j", "loop")


def immediate_target(mnemonic: str, op_str: str):
    if mnemonic != "call" and not mnemonic.startswith(BRANCH_PREFIXES):
        return None
    try:
        return int(op_str, 0)
    except ValueError:
        return None   # register or memory operand: a computed branch


def direct_branches(image: dict, pe: pefile.PE):
    """Yield (function ea, decoded addresses, branches, fallthroughs) per function,
    decoding each chunk linearly exactly as recompile.py does."""
    base = pe.OPTIONAL_HEADER.ImageBase
    sections = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize,
                 s.get_data()) for s in pe.sections]

    def code_at(ea: int, size: int) -> bytes:
        for start, end, data in sections:
            if start <= ea < end:
                return data[ea - start:ea - start + size]
        return b""

    md = Cs(CS_ARCH_X86, CS_MODE_32)
    for f in image["functions"]:
        if f["size"] <= 0:
            continue
        decoded = set()
        branches = []
        fallthroughs = []
        for c in f["chunks"]:
            data = code_at(c["start"], c["end"] - c["start"])
            last = None
            for address, size, mnemonic, op_str in md.disasm_lite(data, c["start"]):
                last = address, size, mnemonic
                decoded.add(address)
                target = immediate_target(mnemonic, op_str)
                if target is not None:
                    branches.append((address, target))
            if last is not None and has_fallthrough(last[2]):
                fallthroughs.append((last[0], last[0] + last[1]))
        yield f["ea"], decoded, branches, fallthroughs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="JSON from tools/recomp_export.py")
    parser.add_argument("pe", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    image = json.loads(args.image.read_text(encoding="utf-8"))
    pe = pefile.PE(str(args.pe), fast_load=True)
    pe.parse_data_directories()
    base = pe.OPTIONAL_HEADER.ImageBase

    # Executable ranges, and a map from address to the function containing it.
    code_ranges = []
    for section in pe.sections:
        # IMAGE_SCN_MEM_EXECUTE
        if section.Characteristics & 0x20000000:
            start = base + section.VirtualAddress
            code_ranges.append((start, start + section.Misc_VirtualSize))

    def in_code(address: int) -> bool:
        return any(start <= address < end for start, end in code_ranges)

    entries = {f["ea"] for f in image["functions"] if f["size"] > 0}
    # Interval list for containment queries, sorted for a bisect-free scan.
    chunks = []
    for f in image["functions"]:
        for c in f["chunks"]:
            chunks.append((c["start"], c["end"], f["ea"]))
    chunks.sort()

    def containing_function(address: int):
        low, high = 0, len(chunks)
        while low < high:
            mid = (low + high) // 2
            start, end, owner = chunks[mid]
            if address < start:
                high = mid
            elif address >= end:
                low = mid + 1
            else:
                return owner
        return None

    # Read every relocated dword.
    stored = set()
    relocations = getattr(pe, "DIRECTORY_ENTRY_BASERELOC", None)
    if not relocations:
        # No relocations: any dword that points into a function may be a stored
        # code pointer (the CRT's math tables point mid-function). One that
        # points outside every function counts only where code could begin:
        # after a return, a jump or padding.
        def could_begin(value: int) -> bool:
            before = pe.get_data(value - base - 5, 5)
            return (before[4] in (0xC3, 0xCC, 0x90) or before[2] == 0xC2
                    or before[3] == 0xEB or before[0] == 0xE9)

        starts = entries | {c[0] for c in chunks}
        for section in pe.sections:
            blob = section.get_data()
            for offset in range(0, len(blob) - 3, 4):
                value = struct.unpack_from("<I", blob, offset)[0]
                if not in_code(value):
                    continue
                if value in starts or containing_function(value) is not None \
                        or could_begin(value):
                    stored.add(value)
        # Jump tables sit in the code beside the function that reads them.
        # Values off an instruction boundary are dropped by recompile.py.
        for section in pe.sections:
            if not section.Characteristics & 0x20000000:
                continue
            blob = section.get_data()
            at = base + section.VirtualAddress
            for offset in range(0, len(blob) - 3, 4):
                value = struct.unpack_from("<I", blob, offset)[0]
                if in_code(value) and abs(value - (at + offset)) < 0x1000 \
                        and containing_function(value) is not None:
                    stored.add(value)

    data = pe.__data__
    for block in relocations or []:
        for item in block.entries:
            # Type 3 is HIGHLOW: a full 32-bit address.
            if item.type != 3:
                continue
            offset = pe.get_offset_from_rva(item.rva)
            value = struct.unpack_from("<I", data, offset)[0]
            if in_code(value):
                stored.add(value)

    # Switch jump and index tables live in .text and are relocated like code
    # pointers, but they are read, never executed. The export identifies them.
    inline_data = set(image.get("function_closure", {}).get("inline_data", ()))
    stored -= inline_data

    needed = defaultdict(list)
    orphans = []
    for address in sorted(stored - entries):
        owner = containing_function(address)
        if owner is None:
            orphans.append(address)
        else:
            needed[owner].append(address)

    # IDA sometimes folds a separate function into another as a tail chunk
    # (seen: a destructor at 0x63091d reached only through an encoded atexit
    # pointer, never stored in the image). Any chunk start can be a real
    # entry, so each gets one; a wrapper that is never called costs nothing.
    chunk_entries = 0
    for f in image["functions"]:
        for c in f["chunks"]:
            start = c["start"]
            if start != f["ea"] and start not in entries and start not in needed[f["ea"]]:
                needed[f["ea"]].append(start)
                chunk_entries += 1

    # Direct transfers into the middle of another function. Unclaimed padding
    # after e.g. a call that never returns is common; only consider fallthrough
    # targets that could have an entry.
    decoded_by_function = {}
    foreign_branches = []
    for owner, decoded, branches, fallthroughs in direct_branches(image, pe):
        decoded_by_function[owner] = decoded
        foreign_branches.extend((owner, source, target) for source, target in branches
                                if target not in decoded and target not in entries)
        foreign_branches.extend((owner, source, target) for source, target in fallthroughs
                                if target not in decoded and target not in entries
                                and containing_function(target) is not None)
    branch_entries = 0
    branch_orphans = []
    off_boundary = []
    branch_sites = defaultdict(list)
    for source_function, source, target in foreign_branches:
        owner = containing_function(target)
        if owner is None:
            branch_orphans.append((source, target))
            continue
        if target not in decoded_by_function.get(owner, ()):
            off_boundary.append((source, target, owner))
            continue
        branch_sites[target].append(source)
        if target not in needed[owner]:
            needed[owner].append(target)
            branch_entries += 1
    for addresses in needed.values():
        addresses.sort()

    eh_frames, eh_resume_sites = collect_eh(image, pe)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps({
        "stored_code_pointers": len(stored),
        "function_entries": len(stored & entries),
        "mid_function": {hex(k): [hex(a) for a in v] for k, v in needed.items() if v},
        "orphans": [hex(a) for a in orphans],
        "branch_targets": {hex(t): [hex(s) for s in sorted(v)]
                           for t, v in sorted(branch_sites.items())},
        "branch_orphans": [[hex(s), hex(t)] for s, t in sorted(branch_orphans)],
        "branch_off_boundary": [[hex(s), hex(t), hex(o)] for s, t, o in sorted(off_boundary)],
        "eh_frames": {hex(ea): align for ea, align in sorted(eh_frames.items())},
        "eh_resume_sites": [hex(ea) for ea in sorted(eh_resume_sites)],
    }, indent=2), encoding="utf-8")

    total_mid = sum(len(v) for v in needed.values())
    print(f"stored code pointers      : {len(stored):,} "
          f"(plus {len(inline_data):,} into inline jump/index tables)")
    print(f"  are function entries    : {len(stored & entries):,}")
    print(f"  mid-function addresses  : {total_mid:,} "
          f"in {sum(1 for v in needed.values() if v):,} functions")
    print(f"  (of which chunk starts  : {chunk_entries:,})")
    print(f"  (of which branch targets: {branch_entries:,}, "
          f"from {sum(len(v) for v in branch_sites.values()):,} branch sites)")
    print(f"  outside any function    : {len(orphans):,}")
    if orphans:
        print("    " + ", ".join(f"{a:#x}" for a in orphans[:10]))
    print(f"direct branches with no function at the target : {len(branch_orphans):,}")
    for source, target in branch_orphans[:10]:
        print(f"    {source:#x} -> {target:#x}")
    print(f"direct branches off an instruction boundary    : {len(off_boundary):,}")
    for source, target, owner in off_boundary[:10]:
        print(f"    {source:#x} -> {target:#x} (in {owner:#x})")
    print(f"exception frames: {len(eh_frames):,}, transfer sites: {len(eh_resume_sites):,}")
    print(f"wrote {args.output}")


if __name__ == "__main__":
    main()
