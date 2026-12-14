"""Find MSVC x86 functions and transfer sites that can resume after an unwind."""
from __future__ import annotations

from functools import lru_cache
import struct

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs


def immediate(operand):
    try:
        return int(operand, 0) & 0xFFFFFFFF
    except ValueError:
        return None


def collect_eh(image, pe):
    base = pe.OPTIONAL_HEADER.ImageBase
    ranges = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
              for s in pe.sections if s.Characteristics & 0x20000000]
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    functions = {fn["ea"]: fn for fn in image["functions"]}
    names = {ea: fn["name"].lstrip("_").split("@", 1)[0] for ea, fn in functions.items()}

    def code(address):
        return any(lo <= address < hi for lo, hi in ranges)

    def read(address, size):
        if address >= base:
            try:
                return pe.get_data(address - base, size)
            except pefile.PEFormatError:
                pass
        return b""

    @lru_cache(maxsize=None)
    def cxx_try_blocks(stub):
        if stub is None or not code(stub):
            return 0
        # Hotpatch NOPs can be a separate IDA function. Decode the actual bytes
        # up to the stub's tail jump, including any GS cookie check before it.
        func_info = None
        for _, _, op, operands in md.disasm_lite(read(stub, 48), stub):
            if op == "mov" and operands.startswith("eax, "):
                func_info = immediate(operands[5:])
            if op == "jmp":
                if func_info is not None and immediate(operands) is not None:
                    data = read(func_info, 16)
                    if len(data) == 16:
                        magic, _, _, count = struct.unpack("<4I", data)
                        if 0x19930520 <= magic & 0x1FFFFFFF <= 0x19930522:
                            return count
                break
            if op.startswith("ret"):
                break
        return 0

    frames = {}
    scopes = []
    resumes = set()
    for ea, fn in functions.items():
        name = fn["name"]
        # A DLL may only contain a JMP through the MSVCRT import table.
        if names[ea] == 'except_handler3' and read(ea, 2) == b'\xff\x25':
            continue
        if ("_JumpToContinuation@@" in name or "EH4_TransferToHandler@" in name
                or names[ea] in {"TranslatorGuardHandler", "except_handler3"}):
            # The thunk that calls a filter/cleanup uses a different symbol.
            # In SEH3, only the final indirect call enters the chosen handler.
            opcode = "call" if names[ea] == "except_handler3" else "jmp"
            transfers = [address for chunk in fn["chunks"]
                         for address, _, op, operands in
                         md.disasm_lite(read(chunk["start"], chunk["end"] - chunk["start"]),
                                         chunk["start"])
                         if op == opcode and immediate(operands) is None]
            if len(transfers) != (2 if opcode == "call" else 1):
                raise ValueError(f"{name} at {ea:#x}: unexpected exception transfers {transfers}")
            resumes.add(transfers[-1])
        if "_CallSETranslator@@" in name:
            frames[ea] = 0

        first = next((c for c in fn["chunks"] if c["start"] == ea), None)
        if first is None:
            continue
        last_push = eax = None
        for _, _, op, operands in md.disasm_lite(read(ea, min(first["end"] - ea, 48)), ea):
            if op == "push":
                value = immediate(operands)
                handler = names.get(value)
                if handler in {"except_handler3", "except_handler4"} and last_push:
                    scopes.append((last_push, handler.endswith("4"), ea))
                if handler == "TranslatorGuardHandler" or cxx_try_blocks(value):
                    frames[ea] = 0
                if value is not None:
                    last_push = value
            elif op == "mov" and operands.startswith("eax, "):
                eax = immediate(operands[5:])
            elif op == "call":
                helper = names.get(immediate(operands), "")
                if helper.startswith("EH_prolog") and cxx_try_blocks(eax):
                    # __EH_prolog2 aligns the frame after saving ECX; the
                    # alignment is the immediate pushed before calling it.
                    frames[ea] = last_push if helper.startswith("EH_prolog2") else 0
                elif helper.startswith("SEH_prolog") and last_push:
                    scopes.append((last_push, helper.startswith("SEH_prolog4"), ea))
                break
            elif op.startswith(("j", "ret")):
                break

    scope_addresses = sorted({addr for addr, _, _ in scopes})
    scope_ends = dict(zip(scope_addresses, scope_addresses[1:]))
    for address, eh4, ea in scopes:
        cursor = address + (16 if eh4 else 0)
        limit = scope_ends.get(address, cursor + 12 * 256)
        for level in range((limit - cursor) // 12):
            data = read(cursor + 12 * level, 12)
            if len(data) != 12:
                break
            enclosing, filter_address, handler = struct.unpack("<iII", data)
            if not -2 <= enclosing < level or not code(handler):
                break
            if filter_address and code(filter_address):
                frames[ea] = 0
                break
    return frames, resumes
