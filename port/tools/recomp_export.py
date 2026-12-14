"""Export static-recompilation ground truth from a local IDA database.

Static recompilation needs facts that heuristic disassembly cannot supply:
exact function boundaries, switch/jump tables, every import thunk, and the
set of code addresses that are taken as data (vtables, callbacks), because
those become entries in the indirect-call dispatch table.

Analysis does not turn every reachable piece of code into a function: an
exception-handling funclet is reached only through a pointer in its unwind
map, and the small cleanup routine the funclet jumps to is reached only from
there. With --pe, the export first closes the function set: every relocated
pointer into an executable section and, repeatedly, every direct jump or call
target that lies outside all functions becomes a function. The database is
not saved, so this is recomputed on every export and never depends on an
earlier run.

Usage:
    python tools/recomp_export.py docs/re/game.i64 build/recomp/game.json \
        --pe ../Battle_Realms_F.exe
"""
import argparse
import json
import struct
from pathlib import Path

import idapro  # Initialize the IDA kernel before importing IDAPython.

import ida_auto
import ida_bytes
import ida_funcs
import ida_gdl
import ida_ida
import ida_nalt
import ida_name
import ida_segment
import ida_ua
import ida_xref
import idautils
import idc


def segments():
    out = []
    for ea in idautils.Segments():
        seg = ida_segment.getseg(ea)
        out.append({
            "name": ida_segment.get_segm_name(seg),
            "start": seg.start_ea,
            "end": seg.end_ea,
            "perm": seg.perm,
            "is_code": seg.perm & ida_segment.SEGPERM_EXEC != 0,
        })
    return out


def imports():
    """Every imported symbol, keyed by the IAT slot the code calls through."""
    out = []

    def collect(module):
        def visit(ea, name, ordinal):
            # IDA names an ordinal import's slot `__imp_X` when a thunk already
            # took the plain name. The import itself is X.
            if name and name.startswith("__imp_"):
                name = name[len("__imp_"):]
            out.append({
                "module": module,
                "name": name or f"ordinal_{ordinal}",
                "ordinal": ordinal,
                "slot": ea,
            })
            return True
        return visit

    for index in range(ida_nalt.get_import_module_qty()):
        module = ida_nalt.get_import_module_name(index) or f"module_{index}"
        ida_nalt.enum_import_names(index, collect(module))
    return out


def functions():
    out = []
    for ea in idautils.Functions():
        fn = ida_funcs.get_func(ea)
        if fn is None:
            continue
        # IDA 9.5 yields (start_ea, end_ea) tuples.
        # Jump tables inside a chunk are data: decoding them linearly would
        # misalign the instructions that follow.
        chunks = []
        spans = [(int(c[0]), int(c[1])) for c in idautils.Chunks(ea)]
        low = min(s for s, _ in spans)
        high = max(e for _, e in spans)
        for start, end in spans:
            # Aligned words pointing back into the function are table entries,
            # including the ones IDA left looking like code.
            table = set()
            for word in range((start + 3) & ~3, end - 3, 4):
                value = ida_bytes.get_wide_dword(word)
                if low <= value < high + 0x40 and abs(value - word) < 0x300:
                    table.update(range(word, word + 4))
            at = start
            while at < end:
                after = ida_bytes.get_item_end(at)
                if ida_bytes.is_data(ida_bytes.get_flags(at)) or at in table:
                    if at > start:
                        chunks.append({"start": start, "end": at})
                    if at in table:
                        after = at + 1
                        while after in table:
                            after += 1
                    start = after
                at = after
            if end > start:
                chunks.append({"start": start, "end": end})
        flags = fn.flags
        out.append({
            "ea": fn.start_ea,
            "end": fn.end_ea,
            "name": ida_funcs.get_func_name(fn.start_ea),
            "demangled": ida_name.demangle_name(
                ida_funcs.get_func_name(fn.start_ea), 0) or None,
            "chunks": chunks,
            "size": sum(c["end"] - c["start"] for c in chunks),
            "noreturn": bool(flags & ida_funcs.FUNC_NORET),
            "thunk": bool(flags & ida_funcs.FUNC_THUNK),
            "library": bool(flags & ida_funcs.FUNC_LIB),
            "frame_size": idc.get_frame_size(fn.start_ea),
            "purged": fn.argsize,
        })
    return out


def switch_tables():
    """Resolved jump-table targets for every indirect jmp IDA understands."""
    out = []
    insn = ida_ua.insn_t()
    for fn_ea in idautils.Functions():
        for head in idautils.Heads(*_func_range(fn_ea)):
            if not ida_bytes.is_code(ida_bytes.get_flags(head)):
                continue
            if ida_ua.decode_insn(insn, head) == 0:
                continue
            if insn.itype not in _JUMP_ITYPES:
                continue
            si = _get_switch_info(head)
            if si is None:
                continue
            targets = sorted({t for t in idautils.CodeRefsFrom(head, False)})
            if not targets:
                continue
            out.append({
                "ea": head,
                "function": fn_ea,
                "targets": targets,
                "jump_table": _switch_field(si, "jumps", default=0),
                "elements": _switch_field(si, "get_jtable_size", "ncases", default=0),
                "lowcase": _switch_field(si, "lowcase", default=0),
            })
    return out


def _get_switch_info(ea):
    """Switch metadata across IDA API moves (idc -> ida_nalt)."""
    for module, attr in ((ida_nalt, "get_switch_info"), (idc, "get_switch_info")):
        getter = getattr(module, attr, None)
        if getter is None:
            continue
        try:
            si = getter(ea)
        except TypeError:
            continue
        if si is not None:
            return si
    return None


def _switch_field(si, *names, default=None):
    for name in names:
        if hasattr(si, name):
            value = getattr(si, name)
            return value() if callable(value) else value
    return default


def _func_range(ea):
    fn = ida_funcs.get_func(ea)
    return fn.start_ea, fn.end_ea


def code_pointers():
    """Code addresses referenced from data: vtable slots and callbacks.

    These are the only legal targets of an indirect call, so they define the
    dispatch table the recompiled image needs.
    """
    out = []
    for fn_ea in idautils.Functions():
        for ref in idautils.XrefsTo(fn_ea):
            if ref.type in (ida_xref.dr_O, ida_xref.dr_R, ida_xref.dr_W):
                out.append({"target": fn_ea, "from": ref.frm})
    return out


def indirect_calls():
    out = []
    insn = ida_ua.insn_t()
    for fn_ea in idautils.Functions():
        for head in idautils.Heads(*_func_range(fn_ea)):
            if not ida_bytes.is_code(ida_bytes.get_flags(head)):
                continue
            if ida_ua.decode_insn(insn, head) == 0:
                continue
            if insn.itype not in _CALL_ITYPES:
                continue
            op = insn.ops[0]
            if op.type in (ida_ua.o_reg, ida_ua.o_phrase, ida_ua.o_displ, ida_ua.o_mem):
                out.append({"ea": head, "function": fn_ea, "op_type": op.type})
    return out


def relocated_code_pointers(pe_path: Path) -> set:
    """Every absolute address the loader relocates that lands in executable
    code: the complete set of code addresses the image stores as data."""
    import pefile

    pe = pefile.PE(str(pe_path), fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    if base != ida_nalt.get_imagebase():
        raise RuntimeError(f"{pe_path} has image base {base:#x}, the database "
                           f"{ida_nalt.get_imagebase():#x}")
    ranges = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
              for s in pe.sections if s.Characteristics & 0x20000000]  # MEM_EXECUTE
    data = pe.__data__
    out = set()
    if not getattr(pe, "DIRECTORY_ENTRY_BASERELOC", None):
        return scanned_code_pointers(pe, base, ranges)
    for block in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for item in block.entries:
            if item.type != 3:  # HIGHLOW
                continue
            value = struct.unpack_from("<I", data, pe.get_offset_from_rva(item.rva))[0]
            if any(start <= value < end for start, end in ranges):
                out.add(value)
    return out


def scanned_code_pointers(pe, base, ranges) -> set:
    """Fallback for images without relocations: any dword, in any section, that
    holds the address of something shaped like a function start."""
    out = set()
    for section in pe.sections:
        blob = section.get_data()
        step = 1 if section.Characteristics & 0x20000000 else 4
        for offset in range(0, len(blob) - 3, step):
            value = struct.unpack_from("<I", blob, offset)[0]
            if not any(start <= value < end for start, end in ranges):
                continue
            rva = value - base
            before = pe.get_data(rva - 3, 3)
            boundary = (before[-1] in (0xCC, 0x90, 0xC3) or before[-3] == 0xC2
                        or (value % 16 == 0 and before[-1] == 0x00))
            if boundary or ida_funcs.get_func(value) is not None and \
                    ida_funcs.get_func(value).start_ea == value:
                out.add(value)
    return out


def loose_fragments(pe_path: Path, extra: set, known: list) -> list:
    """Code that stored pointers reach but IDA will not make a function of (the
    CRT's math handlers run into one another). Each becomes a pseudo-function
    running to its first return."""
    import pefile
    import ida_ua

    pe = pefile.PE(str(pe_path), fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    ranges = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
              for s in pe.sections if s.Characteristics & 0x20000000]
    targets = set(extra)
    for section in pe.sections:
        if section.Characteristics & 0x20000000:
            continue
        blob = section.get_data()
        for offset in range(0, len(blob) - 3, 4):
            targets.add(struct.unpack_from("<I", blob, offset)[0])

    covered = [(c["start"], c["end"]) for f in known for c in f["chunks"]]
    out = []
    for ea in sorted(targets):
        if not any(a <= ea < b for a, b in ranges) or any(a <= ea < b for a, b in covered):
            continue
        before = pe.get_data(ea - base - 5, 5)
        boundary = before[4] in (0xC3, 0xCC, 0x90) or before[3] == 0xEB or before[0] == 0xE9
        if not boundary or not ida_bytes.is_code(ida_bytes.get_flags(ea)):
            continue
        at, end = ea, None
        insn = ida_ua.insn_t()
        while at < ea + 0x200 and ida_ua.decode_insn(insn, at):
            at += insn.size
            if ida_bytes.get_byte(at - insn.size) in (0xC3, 0xC2):
                end = at
                break
        if end is None:
            continue
        out.append({"ea": ea, "end": end, "name": f"fragment_{ea:x}", "demangled": None,
                    "chunks": [{"start": ea, "end": end}], "size": end - ea,
                    "noreturn": False, "thunk": False, "library": True,
                    "frame_size": 0, "purged": 0})
    return out


def pe_exports(pe_path: Path) -> list:
    """The PE export directory: what importers and GetProcAddress bind to.

    Export addresses are RVAs, not relocated pointers, so they are invisible to
    the closure's pointer scan and are seeded into it separately."""
    import pefile

    pe = pefile.PE(str(pe_path), fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    directory = getattr(pe, "DIRECTORY_ENTRY_EXPORT", None)
    if directory is None:
        return []
    executable = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
                  for s in pe.sections if s.Characteristics & 0x20000000]
    out = []
    for symbol in directory.symbols:
        ea = base + symbol.address if symbol.address else 0
        out.append({
            "name": symbol.name.decode("ascii") if symbol.name else None,
            "ordinal": symbol.ordinal,
            "ea": ea,
            "forwarder": symbol.forwarder.decode("ascii") if symbol.forwarder else None,
            "code": bool(ea) and symbol.forwarder is None and
                    any(start <= ea < end for start, end in executable),
        })
    return out


def _branch_targets_outside_functions(function_starts) -> set:
    """Targets of direct jumps and calls in the given functions that no
    function contains."""
    out = set()
    for fn_ea in function_starts:
        for start, end in idautils.Chunks(fn_ea):
            for head in idautils.Heads(start, end):
                for target in idautils.CodeRefsFrom(head, False):
                    if ida_funcs.get_func(target) is None:
                        out.add(target)
    return out


def close_function_set(pe_path: Path, extra: set) -> dict:
    """Makes a function of every code address reachable from a stored pointer
    or a direct branch. Returns statistics and the stored pointers that are
    data inside code (switch jump and index tables)."""
    stored = relocated_code_pointers(pe_path)

    # Classify before trying add_func: a failed attempt can undefine the data
    # item it was pointed at. Pointers into a non-executable segment (the IAT,
    # which the PE keeps in its code section) and tables an instruction reads
    # (switch jump and index tables: `jmp ds:table[eax*4]`, `movzx ...`) are
    # never executed. Being a data item is not evidence: analysis leaves many
    # funclets that are only taken as an `offset` as undefined bytes.
    def inline(ea):
        seg = ida_segment.getseg(ea)
        if seg is None or not seg.perm & ida_segment.SEGPERM_EXEC:
            return True
        return any(r.type == ida_xref.dr_R and
                   ida_bytes.is_code(ida_bytes.get_full_flags(r.frm))
                   for r in idautils.XrefsTo(ea))
    # A pointer to an aligned address right after int3 padding is a routine
    # (static destructors, for one), even where analysis left it as data.
    import ida_ua
    for ea in sorted(stored | extra):
        if ea % 16 == 0 and ida_funcs.get_func(ea) is None \
                and ida_bytes.get_byte(ea - 1) == 0xCC \
                and ida_segment.getseg(ea).perm & ida_segment.SEGPERM_EXEC \
                and not ida_bytes.is_code(ida_bytes.get_flags(ea)):
            ida_bytes.del_items(ea, ida_bytes.DELIT_EXPAND, 16)
            if ida_ua.create_insn(ea):
                ida_auto.auto_wait()
                ida_funcs.add_func(ea)

    inline_data = sorted(ea for ea in stored if ida_funcs.get_func(ea) is None and inline(ea))
    data = set(inline_data)

    pending = {ea for ea in (stored | extra) - data if ida_funcs.get_func(ea) is None}
    refused = set()
    created = []        # functions added per round; round 0 is stored pointers
    known = set()       # functions whose branches were already scanned
    previous = set(idautils.Functions())
    while True:
        for ea in sorted(pending):
            if ida_funcs.get_func(ea) is None and not ida_funcs.add_func(ea):
                refused.add(ea)
        ida_auto.auto_wait()
        # Scan every function not scanned yet: on the first round that is all
        # of them; afterwards, the functions just created, including any that
        # analysis created by itself while following the new code.
        current = set(idautils.Functions())
        created.append(len(current - previous))
        previous = current
        fresh = current - known
        known = current
        pending = _branch_targets_outside_functions(sorted(fresh)) - refused
        if not pending:
            break

    return {
        "rounds": len(created),
        "stored_code_pointers": len(stored),
        "created_per_round": created,
        "inline_data": inline_data,
        "refused": sorted(ea for ea in refused if ea not in data),
    }


# ida_allins constants, imported lazily so the module docstring stays importable.
def _itypes():
    import ida_allins
    return {ida_allins.NN_jmp, ida_allins.NN_jmpni, ida_allins.NN_jmpfi}, \
           {ida_allins.NN_call, ida_allins.NN_callni, ida_allins.NN_callfi}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("database", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pe", type=Path,
                        help="the original PE; closes the function set over its "
                             "relocated code pointers and direct branches")
    parser.add_argument("--add-functions", type=Path,
                        help="entrypoints.json whose 'orphans' and branch "
                             "orphan targets are also made functions")
    args = parser.parse_args()

    if idapro.open_database(str(args.database.resolve()), True):
        raise RuntimeError(f"failed to open {args.database}")
    try:
        extra = set()
        if args.add_functions:
            payload = json.loads(args.add_functions.read_text(encoding="utf-8"))
            extra |= {int(a, 16) for a in payload.get("orphans", [])}
            extra |= {int(t, 16) for _s, t in payload.get("branch_orphans", [])}
        closure = None
        exported = pe_exports(args.pe) if args.pe else []
        extra |= {e["ea"] for e in exported if e["code"]}
        if args.pe:
            closure = close_function_set(args.pe, extra)
            print(f"function closure: {closure['rounds']} rounds, created "
                  f"{closure['created_per_round']} (round 0 from stored pointers), "
                  f"{len(closure['inline_data'])} stored pointers are inline data, "
                  f"{len(closure['refused'])} refused")
            for ea in closure["refused"][:20]:
                print(f"  refused {ea:#x}")
        elif extra:
            made = sum(1 for ea in sorted(extra)
                       if ida_funcs.get_func(ea) is None and ida_funcs.add_func(ea))
            print(f"forced functions: {made} created of {len(extra)} requested")
        global _JUMP_ITYPES, _CALL_ITYPES
        _JUMP_ITYPES, _CALL_ITYPES = _itypes()

        image = {
            "image_base": ida_ida.inf_get_min_ea(),
            "pe_image_base": ida_nalt.get_imagebase(),
            "exports": exported,
            "min_ea": ida_ida.inf_get_min_ea(),
            "max_ea": ida_ida.inf_get_max_ea(),
            "entry": ida_ida.inf_get_start_ea(),
            "segments": segments(),
            "imports": imports(),
            "functions": functions(),
            "switches": switch_tables(),
            "code_pointers": code_pointers(),
            "indirect_calls": indirect_calls(),
        }
        if closure is not None:
            fragments = loose_fragments(args.pe, extra, image["functions"])
            image["functions"] += fragments
            print(f"loose fragments: {len(fragments)}")
            image["function_closure"] = closure
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(image), encoding="utf-8")

        print(f"entry          : {image['entry']:#x}")
        print(f"segments       : {len(image['segments'])}")
        print(f"imports        : {len(image['imports'])}")
        print(f"exports        : {len(image['exports'])}")
        print(f"functions      : {len(image['functions'])}")
        print(f"switch tables  : {len(image['switches'])}")
        print(f"code pointers  : {len(image['code_pointers'])}")
        print(f"indirect calls : {len(image['indirect_calls'])}")
        print(f"code bytes     : {sum(f['size'] for f in image['functions']):,}")
        print(f"wrote {args.output}")
    finally:
        idapro.close_database(False)


if __name__ == "__main__":
    main()
