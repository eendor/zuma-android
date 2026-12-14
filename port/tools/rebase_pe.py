"""Write a copy of a PE32 image relocated to a new image base.

A lifted module is translated as if it were loaded at the base it will really
occupy in the guest address space, so every absolute address the lifted code
embeds (globals, vtables, jump tables, string literals) is already final. The
device loader maps the original file at the same base and applies the same
base relocations, which yields byte-identical memory.

Usage: python tools/rebase_pe.py IN.dll OUT.dll 0x51000000
"""
import struct
import sys

import pefile


def rebase(source: str, target: str, new_base: int) -> int:
    pe = pefile.PE(source, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    if pe.FILE_HEADER.Machine != 0x14C or pe.OPTIONAL_HEADER.Magic != 0x10B:
        raise SystemExit(f"{source}: not a PE32 i386 image")
    old = pe.OPTIONAL_HEADER.ImageBase
    delta = (new_base - old) & 0xFFFFFFFF
    data = bytearray(pe.__data__)
    count = 0
    for block in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for entry in block.entries:
            if entry.type == 0:          # IMAGE_REL_BASED_ABSOLUTE: padding
                continue
            if entry.type != 3:          # IMAGE_REL_BASED_HIGHLOW
                raise SystemExit(f"unsupported relocation type {entry.type} at {entry.rva:#x}")
            section = pe.get_section_by_rva(entry.rva)
            if section is None or entry.rva + 4 > section.VirtualAddress + section.SizeOfRawData:
                raise SystemExit(f"relocation at {entry.rva:#x} is outside the file's raw data")
            offset = pe.get_offset_from_rva(entry.rva)
            value = struct.unpack_from("<I", data, offset)[0]
            struct.pack_into("<I", data, offset, (value + delta) & 0xFFFFFFFF)
            count += 1
    struct.pack_into("<I", data, pe.OPTIONAL_HEADER.get_file_offset() + 28, new_base)
    with open(target, "wb") as f:
        f.write(data)
    return count


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    n = rebase(sys.argv[1], sys.argv[2], int(sys.argv[3], 0))
    print(f"rebased {sys.argv[1]} -> {sys.argv[2]} at {int(sys.argv[3], 0):#x} ({n:,} relocations)")
