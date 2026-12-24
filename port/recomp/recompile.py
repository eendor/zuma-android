"""Drive the x86 -> C recompilation of a whole PE image and report coverage.

Control flow model, per guest function:
  * every branch target inside the function becomes a C label `L_<ea>`
  * direct conditional/unconditional jumps become `goto`
  * computed jumps dispatch on the real computed address through a `switch`
    over the targets IDA resolved, so a stale table entry fails loudly
  * `call` writes the return address to the guest stack and then calls the
    callee's C function; `ret` pops it and returns. That keeps cdecl, stdcall
    and thiscall working with no calling-convention knowledge in the lifter.
  * a jump out of the function is a tail call, routed through the dispatcher.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import pefile
from capstone import CS_GRP_JUMP, CS_OP_IMM, CS_OP_MEM, CS_OP_REG

from emit import Emitter
from lift import Unsupported, has_fallthrough


# The desktop game represents supported display modes as integer IDs. These
# four platform-specific entry points agree on one virtual mobile mode.
MOBILE_VIDEO_HOOKS = {
    0x678173: "recomp_mobile_mode_encode(cpu)",
    0x6783D5: "recomp_mobile_mode_decode(cpu, false)",
    0x67E7D9: "recomp_mobile_mode_apply(cpu)",
    0x67EAC5: "recomp_mobile_mode_decode(cpu, true)",
}

# Original normal camera: cache the new terrain, request its first interactive
# view, and constrain the target before look-at and picking share the matrix.
MOBILE_CAMERA_HOOKS = {
    0x514D27: "recomp_camera_level()",
    0x5151C1: "recomp_camera_refresh()",
    0x513FAA: "recomp_camera_clamp(cpu->ebp - 0x24u)",
}

# Pure library routines replaced by exact native bodies (see game_native.c),
# chosen from on-device profiles of the boot path.
NATIVE_HOOKS = {
    0x60693A: "recomp_native_fnv1a(cpu)",
}

# The 1.60.1 texture uploader reports failed D3D calls but keeps going, even
# when LockRect left its pitch and pixel pointer unwritten. Check the HRESULT
# immediately after each call, before the guest can use its output.
TEXTURE_UPLOAD = 0x6814AE
TEXTURE_UPLOAD_EPILOGUE = 0x6817A0
CALLBACK_TEXTURE_LOADER = 0x68116B
CALLBACK_UPLOAD_FAILED = 0x6812B4
TEXTURE_UPLOAD_RESULTS = {
    # Return address: (operation, have initialized the surface out-params).
    0x68169B: ("CreateTexture (destination)", False),
    0x6816C4: ("CreateTexture (staging)", False),
    0x6816DD: ("LockRect", False),
    0x68172B: ("UnlockRect", False),
    0x681741: ("GetSurfaceLevel (destination)", True),
    0x681758: ("GetSurfaceLevel (staging)", True),
    0x681772: ("UpdateSurface", True),
}

# Observational marks only; the original calls and instructions still execute.
BOOT_PROFILE_HOOKS = {
    0x543793: 'recomp_boot_mark("winmain")',
    0x5436B4: 'recomp_boot_mark("engine-init-start")',
    0x5436B9: 'recomp_boot_mark("engine-init-return")',
    0x4C134C: 'recomp_boot_mark("workbook-start"); if (recomp_workbook_load_or_run(cpu)) goto L_004c1351',
    0x4C1351: 'recomp_boot_mark("workbook-return")',
    0x4C166A: 'recomp_boot_mark("init-splash")',
    0x4C1689: 'recomp_boot_mark("init-520f63")',
    0x4C1760: 'recomp_boot_mark("init-631961")',
    0x4C1772: 'recomp_boot_mark("init-4c18fa")',
    0x4C1782: 'recomp_boot_mark("init-4fb01f")',
    0x4C17D8: 'recomp_boot_mark("init-4ce6e6")',
    0x4C17DD: 'recomp_boot_mark("init-4c3286")',
    0x4C17F4: 'recomp_boot_mark("init-steam")',
    0x4C180C: 'recomp_boot_mark("init-50fab0")',
    0x4C1811: 'recomp_boot_mark("init-4fc959")',
    0x4C1816: 'recomp_boot_mark("init-4c19a7")',
    0x4C1847: 'recomp_boot_mark("init-56a36a")',
    0x4C1859: 'recomp_boot_mark("init-691e12")',
    0x4C186B: 'recomp_boot_mark("init-649748")',
    0x4C1876: 'recomp_boot_mark("init-5bf055"); if (recomp_scriptcmd_load_or_run(cpu)) goto L_004c187b',
    0x543731: 'recomp_boot_main_loop()',
    0x516E73: 'recomp_boot_level_begin()',
}


# Zuma Deluxe: with zuma_save_only set, the routine that leaves a level
# (0x512150) only writes the saved game and returns, closing nothing.
ZUMA_SAVE_HOOKS = {
    0x512185: "if (zuma_save_only) goto L_0051219b",
    0x5121A1: "if (zuma_save_only && !cpu->ecx) goto L_005123df",
    0x5121A9: "if (zuma_save_only) goto L_005121be",
    0x512303: "if (zuma_save_only) goto L_005123df",
}

# Deluxe leaves the game loop here, including when FPS logging is skipped.
ZUMA_QUIT_HOOKS = {
    (0x44C240, 0x44C400): "zuma_quit_started()",
    (0x507980, 0x5079D1): "zuma_quit_finished(cpu)",
}
# These addresses belong to Deluxe's image only.
ZUMA_DELUXE_ENTRY = 0x11A671

LAZY_FLAG_FIELDS = ("a", "b", "res", "op", "size", "aux")
_LAZY_FLAG_STORE = re.compile(r"cpu->flags_(a|b|res|op|size|aux) = ([^;]*);")
# Anything that can leave the straight-line run or observe the flags.
_FLAG_BARRIERS = ("goto ", "return", "fn_", "imp_", "recomp_dispatch", "recomp_call",
                  "recomp_lookup", "recomp_not_lifted", "recomp_unresolved",
                  "recomp_breakpoint", "longjmp", "switch")
# Helpers that take the Cpu but cannot read or write flag state. Any other
# `helper(cpu...)` may materialize flags internally, so it ends the run.
_CPU_CALL = re.compile(r"\b(\w+)\(cpu\b")
_FLAG_FREE_HELPERS = {"recomp_read8", "recomp_read16", "recomp_read32",
                      "recomp_write8", "recomp_write16", "recomp_write32"}


def _lazy_flag_stores(stmts: list[str]) -> dict[str, int]:
    """Field -> statement index for pure stores to the lazily evaluated flags."""
    stores = {}
    for i, s in enumerate(stmts):
        m = _LAZY_FLAG_STORE.fullmatch(s.strip())
        if m and "flag" not in m.group(2) and "(cpu" not in m.group(2):
            stores[m.group(1)] = i
    return stores


def _flag_effect(stmts: list[str] | None) -> str:
    """Classify one lifted instruction: 'kill' overwrites every lazy flag field
    without reading any flag state; 'none' neither reads nor writes flags and
    cannot leave the run; anything else is a 'barrier'."""
    if stmts is None:
        return "barrier"
    # Conditional flag stores are not a guaranteed overwrite. In particular,
    # x86 shifts with a masked count of zero leave all incoming flags intact.
    # Do not delete an earlier producer across a conditional or loop body.
    if any(s.lstrip().startswith(("if (", "else", "for (", "while (", "do {")) for s in stmts):
        return "barrier"
    if any(b in s for s in stmts for b in _FLAG_BARRIERS):
        return "barrier"
    if any(m.group(1) not in _FLAG_FREE_HELPERS for s in stmts for m in _CPU_CALL.finditer(s)):
        return "barrier"
    stores = _lazy_flag_stores(stmts)
    other = [s for i, s in enumerate(stmts) if i not in stores.values()]
    # "flag" also catches readers: recomp_flag_cf(), recomp_flags_read(), ...
    if any("flag" in s for s in other):
        return "barrier"
    if not stores:
        return "none"
    op = stmts[stores["op"]] if "op" in stores else ""
    if set(stores) == set(LAZY_FLAG_FIELDS) and "FLAGS_NONE" not in op:
        return "kill"
    return "barrier"


def drop_dead_flag_stores(decoded: list, window: int = 48) -> int:
    """Remove lazy-flag stores that a later instruction in the same fallthrough
    run overwrites before anything can read them.

    The flag fields live in the Cpu struct, and guest memory is accessed through
    a byte pointer under -fno-strict-aliasing, so the C compiler must keep every
    such store. Only the lifter knows which instructions observe flags.
    """
    removed = 0
    for i, (addr, insn, stmts, _) in enumerate(decoded):
        if stmts is None or not has_fallthrough(insn.mnemonic):
            continue
        stores = _lazy_flag_stores(stmts)
        if not stores or _flag_effect(stmts) != "kill":
            continue  # also skips producers that read flags (adc, sbb, inc, ...)
        prev_end, prev_mnemonic = addr + insn.size, insn.mnemonic
        for j in range(i + 1, min(len(decoded), i + 1 + window)):
            next_addr, next_insn, next_stmts, _ = decoded[j]
            if next_addr != prev_end or not has_fallthrough(prev_mnemonic):
                break
            effect = _flag_effect(next_stmts)
            if effect == "kill":
                drop = set(stores.values())
                decoded[i] = (addr, insn, [s for k, s in enumerate(stmts) if k not in drop],
                              decoded[i][3])
                removed += 1
                break
            if effect == "barrier":
                break
            prev_end, prev_mnemonic = next_addr + next_insn.size, next_insn.mnemonic
    return removed


class Recompiler(Emitter):
    def __init__(self, image, pe):
        super().__init__(image, pe)
        self.dead_flag_stores = 0
        self.eh_frames: dict[int, int] = {}
        self.eh_resume_sites: set[int] = set()
        self.deluxe = pe.OPTIONAL_HEADER.AddressOfEntryPoint == ZUMA_DELUXE_ENTRY
        self.revenge = pe.OPTIONAL_HEADER.AddressOfEntryPoint == 0x4D1883
        self.mobile_game = (pe.OPTIONAL_HEADER.ImageBase == 0x400000 and
                            getattr(pe.OPTIONAL_HEADER, "AddressOfEntryPoint", None) == 0x33050E)

    # -- control flow -------------------------------------------------------
    def _target_in_function(self, ea: int) -> bool:
        # A label exists only where an instruction was actually decoded. Being
        # inside the function's address range is not sufficient: a chunk can
        # contain embedded data or an instruction boundary the linear decode
        # did not land on, and a goto to a non-existent label will not compile.
        return ea in self._decoded

    def _branch_to(self, ea: int, indent: str = "") -> list[str]:
        if self._target_in_function(ea):
            self._targets.add(ea)
            return [f"{indent}goto L_{ea:08x};"]
        # Tail call into another function: the guest stack already holds the
        # correct return address, so transferring control is enough.
        if ea in self.functions:
            return [f"{indent}fn_{ea:08x}(cpu);", f"{indent}return;"]
        return [f"{indent}recomp_lookup({ea:#x}u)(cpu);", f"{indent}return;"]

    def _jcc(self, insn, ops):
        cond = self.condition(insn.mnemonic[1:])
        if ops[0].type != CS_OP_IMM:
            raise Unsupported(f"indirect {insn.mnemonic}")
        target = ops[0].imm
        # These two branches skip only the software cursor compositor.
        # Leave script-visible cursor state and its other uses intact.
        if self.mobile_game and (insn.address, target) in (
                (0x544542, 0x544553), (0x54490E, 0x54491F)):
            cond = f"recomp_touch_enabled() || ({cond})"
        body = self._branch_to(target, "  ")
        return [f"if ({cond}) {{"] + body + ["}"]

    def _op_jmp(self, insn, ops):
        op = ops[0]
        if insn.address in self.eh_resume_sites:
            return [f"recomp_resume(cpu, {self.operand(insn, op).read});"]
        if op.type == CS_OP_IMM:
            return self._branch_to(op.imm)
        # Computed jump. Prefer the switch targets IDA resolved for this site.
        info = self.switches.get(insn.address)
        targets = info["targets"] if info else self._code_pointer_targets()
        value = self.operand(insn, op)
        t = self.tmp()
        lines = [f"uint32_t {t} = {value.read};"]
        if targets:
            lines.append(f"switch ({t}) {{")
            for target in targets:
                lines.append(f"case {target:#x}u:")
                lines += self._branch_to(target, "  ")
            lines.append("default: break;")
            lines.append("}")
        # Anything not in the resolved target set is a tail jump to an address
        # only known at run time. The overwhelming case is an import thunk
        # compiled as `jmp [IAT slot]`, whose slot the loader fills with a host
        # thunk address. Reporting here instead of dispatching would reject
        # every such call, so the dispatcher decides, and it reports only if
        # the address really is unknown.
        lines.append(f"recomp_lookup({t})(cpu);")
        lines.append("return;")
        return lines

    def _code_pointer_targets(self) -> list[int]:
        # An unresolved computed jump is almost always a thunk table; fall
        # back to the dispatcher rather than guessing a target set.
        return []

    def _op_call(self, insn, ops):
        op = ops[0]
        ret_addr = insn.address + insn.size
        prologue = self.push32(f"{ret_addr:#x}u")
        if insn.address in self.eh_resume_sites:
            target = self.tmp()
            return ([f"uint32_t {target} = {self.operand(insn, op).read};"] + prologue +
                    [f"recomp_resume(cpu, {target});"])
        if op.type == CS_OP_IMM:
            target = op.imm
            if target in self.functions:
                call = prologue + [f"fn_{target:08x}(cpu);"]
                if self.mobile_game:
                    if (insn.address, target) == (0x543731, 0x543F0C):
                        return ["recomp_touch_frame(cpu);"] + call
                    if (insn.address, target) == (0x535387, 0x515A86):
                        # The touch layer owns the world point on mobile.
                        return ["if (!recomp_touch_enabled()) {"] + [
                            f"  {line}" for line in call] + ["}"]
                return call
            if self._target_in_function(target):
                # A relative call to a local subroutine (e.g. an MSVC cleanup
                # funclet) need not have a relocation or a stored code pointer.
                # Enter a fresh host call frame at its label: a goto would let
                # the funclet's ret return from the *caller* as well.
                self._local_calls.add(target)
                return prologue + [f"fn_{self._fn_ea:08x}_body(cpu, {target:#010x}u);"]
            return prologue + [f"recomp_lookup({target:#x}u)(cpu);"]
        # call [IAT slot] -> the Win32/D3D9 implementation for that import.
        if op.type == CS_OP_MEM and not op.mem.base and not op.mem.index:
            slot = op.mem.disp & 0xFFFFFFFF
            imported = self.import_slots.get(slot)
            if imported is not None:
                self.import_uses[(imported["module"], imported["name"])] += 1
                return prologue + [f"{self.import_symbol(imported)}(cpu);"]
        # The target is computed before the return address is pushed, so an
        # esp-relative operand such as `call [esp+8]` must be read first.
        value = self.operand(insn, op)
        t = self.tmp()
        return ([f"uint32_t {t} = {value.read};"] + prologue +
                [f"recomp_call_indirect(cpu, {t});"])

    @staticmethod
    def import_symbol(imported: dict) -> str:
        # Must match gen_imports.symbol and gen_modules.symbol.
        module = imported["module"].lower().replace(".dll", "").replace(".", "_")
        name = imported["name"]
        if name.startswith("__imp_"):      # IDA's name for some ordinal imports
            name = name[len("__imp_"):]
        name = "".join(c if c.isalnum() or c == "_" else "_" for c in name)
        return f"imp_{module}__{name}"

    def _op_ret(self, insn, ops):
        purge = ops[0].imm if ops else 0
        return [f"cpu->esp += {4 + purge}u;", "return;"]

    _op_retn = _op_ret

    def _op_int3(self, insn, ops):
        return [f"recomp_breakpoint(cpu, {insn.address:#x}u);"]

    def _op_ud2(self, insn, ops):
        return [f"recomp_unresolved({insn.address:#x}u, \"ud2\");"]

    # -- function emission --------------------------------------------------
    def _resync_targets(self, chunks: list[dict], instructions: list) -> list:
        """Decodes runs starting at branch targets the linear sweep missed.

        Data inside a chunk (a jump table placed before the code it indexes,
        as in the CRT memcpy tails) desynchronises a linear decode, so a
        target right after the data never becomes an instruction start. Each
        run stops where it rejoins decoded code; the caller appends the runs
        after the body, where fallthrough becomes an explicit goto.
        """
        decoded = {insn.address for insn in instructions}

        def chunk_end(ea: int) -> int | None:
            for c in chunks:
                if c["start"] <= ea < c["end"]:
                    return c["end"]
            return None

        def targets_of(insn) -> list[int]:
            name = insn.mnemonic
            if name == "jmp" or (name.startswith("j") and name != "jmp"):
                info = self.switches.get(insn.address)
                if info:
                    return list(info["targets"])
                op = insn.operands[0] if insn.operands else None
                if op is not None and op.type == CS_OP_IMM:
                    return [op.imm]
            return []

        extra: list = []
        pending = [t for insn in instructions for t in targets_of(insn)]
        while pending:
            target = pending.pop()
            end = chunk_end(target)
            if target in decoded or end is None:
                continue
            data = self.code_at(target, end - target)
            for insn in self.md.disasm(data, target):
                if insn.address in decoded:
                    break
                decoded.add(insn.address)
                extra.append(insn)
                pending.extend(targets_of(insn))
                if not has_fallthrough(insn.mnemonic):
                    break
        return extra

    def emit_function(self, fn: dict) -> tuple[str, int, int]:
        """Returns (C source, instructions lifted, instructions failed)."""
        self.begin_function()
        self._chunks = fn["chunks"]
        self._targets = set()
        self._decoded: set[int] = set()
        ea = self._fn_ea = fn["ea"]
        self._local_calls: set[int] = set()

        # Pass 1: decode every chunk so the set of label addresses is known
        # before any branch is translated.
        instructions = []
        for chunk in fn["chunks"]:
            data = self.code_at(chunk["start"], chunk["end"] - chunk["start"])
            instructions.extend(self.md.disasm(data, chunk["start"]))
        instructions += self._resync_targets(fn["chunks"], instructions)
        self._decoded = {insn.address for insn in instructions}
        guard_upload = self.mobile_game and ea == TEXTURE_UPLOAD
        if guard_upload:
            call_returns = {insn.address + insn.size for insn in instructions
                            if insn.mnemonic == "call"}
            if (not TEXTURE_UPLOAD_RESULTS.keys() <= (self._decoded & call_returns)
                    or TEXTURE_UPLOAD_EPILOGUE not in self._decoded
                    or self.code_at(TEXTURE_UPLOAD_EPILOGUE, 5) != bytes.fromhex("5f5e5bc9c3")):
                raise ValueError("unexpected layout of the 1.60.1 texture uploader")
        cleanup_callback = self.mobile_game and ea == CALLBACK_TEXTURE_LOADER
        if cleanup_callback and (CALLBACK_UPLOAD_FAILED not in self._decoded or
                                 # test eax,eax; jns to the publish path
                                 self.code_at(CALLBACK_UPLOAD_FAILED - 4, 4) != bytes.fromhex("85c07946")):
            raise ValueError("unexpected layout of the 1.60.1 callback texture loader")

        # Pass 2: translate.
        decoded: list[tuple[int, object, list[str] | None, str | None]] = []
        lifted = failed = 0
        for insn in instructions:
            try:
                stmts = self.translate(insn, ea)
                lifted += 1
            except Unsupported as exc:
                key = str(exc)
                self.unsupported[key] = self.unsupported.get(key, 0) + 1
                stmts = None
                failed += 1
            decoded.append((insn.address, insn, stmts,
                            f"{insn.mnemonic} {insn.op_str}".strip()))

        # Preserve every guest flag store in production. The local optimizer
        # cannot model exception recovery, alternate entries or injected hooks.
        # Correct x86 state is more important than this speculative speedup.

        body: list[str] = []
        for index, (addr, insn, stmts, text) in enumerate(decoded):
            body.append(f"L_{addr:08x}: /* {text} */ ;")
            if self.mobile_game and addr == ea and addr in MOBILE_VIDEO_HOOKS:
                body.append(f"  if ({MOBILE_VIDEO_HOOKS[addr]}) return;")
            if self.mobile_game and addr in MOBILE_CAMERA_HOOKS:
                body.append(f"  {MOBILE_CAMERA_HOOKS[addr]};")
            if self.mobile_game and addr == ea and addr in NATIVE_HOOKS:
                body.append(f"  if ({NATIVE_HOOKS[addr]}) return;")
            if self.revenge and addr == ea == 0x6DF840:
                body.append('  if (revenge_decode_png(cpu)) return;')
            if self.revenge and addr == ea == 0x8D6250:
                body.append('  if (revenge_ftol(cpu)) return;')
            if self.revenge and addr == ea == 0x420190:
                body.append('  revenge_check_stall(cpu);')
            if self.revenge and ea == 0x4F95D0 and addr == 0x4F9697:
                body.append('  revenge_clear_reached_zones(cpu);')
            if self.deluxe and ea == 0x512150 and addr in ZUMA_SAVE_HOOKS:
                body.append(f"  {ZUMA_SAVE_HOOKS[addr]};")
            if self.deluxe and (ea, addr) in ZUMA_QUIT_HOOKS:
                body.append(f"  {ZUMA_QUIT_HOOKS[ea, addr]};")
            if self.mobile_game and addr in BOOT_PROFILE_HOOKS:
                body.append(f"  {BOOT_PROFILE_HOOKS[addr]};")
            if guard_upload and addr in TEXTURE_UPLOAD_RESULTS:
                operation, have_surfaces = TEXTURE_UPLOAD_RESULTS[addr]
                body.extend([
                    "  if (cpu->eax & 0x80000000u) {",
                    f'    recomp_texture_upload_failed(cpu, "{operation}", '
                    f'{str(have_surfaces).lower()});',
                    *self._branch_to(TEXTURE_UPLOAD_EPILOGUE, "    "),
                    "  }",
                ])
            if cleanup_callback and addr == CALLBACK_UPLOAD_FAILED:
                body.append("  recomp_discard_unpublished_texture(cpu);")
            if stmts is None:
                body.append(f"  recomp_not_lifted(cpu, {addr:#x}u, \"{text}\");")
            else:
                body.extend(f"  {s}" for s in stmts)
                if has_fallthrough(insn.mnemonic):
                    next_address = addr + insn.size
                    if index + 1 == len(decoded) or next_address != decoded[index + 1][0]:
                        # IDA chunk order is unrelated to x86 fallthrough. For
                        # example, a shared tail may belong to another function
                        # while this function's cold exception block is next
                        # in the exported chunk list.
                        body.extend(f"  {s}" for s in self._branch_to(next_address))

        name = fn["name"]
        header = [f"/* {name}  {ea:#x}..{fn['end']:#x}  {fn['size']} bytes */"]

        # Addresses inside this function that the image stores as pointers,
        # which something will call indirectly. MSVC x86 exception handling
        # does exactly this with its filter and handler funclets. Such a call
        # has to enter the body partway through, so the body takes an entry
        # address and jumps to the matching label.
        requested = set(self.mid_entries.get(ea, ()))
        entries = sorted(requested & self._decoded)
        # A stored pointer that does not land on a decoded instruction boundary
        # gets no wrapper, because there is no label to enter at. Record it so
        # the dispatcher never references a wrapper that was not emitted.
        self.dropped_entries.extend(sorted(requested - self._decoded))
        for address in entries:
            self.emitted_entries[address] = f"fn_{ea:08x}__at_{address:08x}"

        # Direct local calls also need cases in the body, but unlike a
        # stored pointer they need no public wrapper or dispatch-table slot.
        body_entries = sorted(self._local_calls.union(entries))
        has_frame = ea in self.eh_frames
        if not body_entries and not has_frame:
            source = header + [f"void fn_{ea:08x}(Cpu *cpu) {{"] + body + ["}"]
            return "\n".join(source) + "\n", lifted, failed

        attribute = " __attribute__((noinline))" if has_frame else ""
        dispatch = [f"static{attribute} void fn_{ea:08x}_body(Cpu *cpu, uint32_t entry) {{",
                    "  switch (entry) {",
                    "  case 0u: break;"]
        for address in body_entries:
            dispatch.append(f"  case {address:#010x}u: goto L_{address:08x};")
        dispatch += [f'  default: recomp_unresolved(entry, "entry into '
                     f'fn_{ea:08x}");',
                     "  }"]

        source = header + dispatch + body + ["}", ""]
        if has_frame:
            source += [
                f"void fn_{ea:08x}(Cpu *cpu) {{",
                "  RecompFrame frame;",
                f"  recomp_frame_push(cpu, &frame, {ea:#x}u, {self.eh_frames[ea]}u);",
                f"  if (_setjmp(frame.jb) == 0) fn_{ea:08x}_body(cpu, 0u);",
                "  else recomp_lookup(cpu->eh_resume)(cpu);",
                "  recomp_frame_pop(cpu, &frame);",
                "}",
            ]
        else:
            source += [f"void fn_{ea:08x}(Cpu *cpu) {{ fn_{ea:08x}_body(cpu, 0u); }}"]
        for address in entries:
            source.append(
                f"void fn_{ea:08x}__at_{address:08x}(Cpu *cpu) "
                f"{{ fn_{ea:08x}_body(cpu, {address:#010x}u); }}")
        return "\n".join(source) + "\n", lifted, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="JSON from tools/recomp_export.py")
    parser.add_argument("pe", type=Path, help="the original PE")
    parser.add_argument("--out", type=Path, help="directory for generated C")
    parser.add_argument("--limit", type=int, default=0,
                        help="only process the first N functions")
    parser.add_argument("--report", type=Path, help="write a JSON coverage report")
    parser.add_argument("--entries", type=Path,
                        help="entrypoints.json from recomp/gen_entrypoints.py, "
                             "giving the mid-function addresses that need an "
                             "entry point of their own")
    parser.add_argument("--prefix", default="game",
                        help="shard file name prefix; each image lifted into the "
                             "same program needs its own, because objects are "
                             "named after their sources")
    args = parser.parse_args()

    image = json.loads(args.image.read_text(encoding="utf-8"))
    pe = pefile.PE(str(args.pe), fast_load=True)
    rc = Recompiler(image, pe)
    rc.import_uses = Counter()

    rc.mid_entries = {}
    rc.emitted_entries = {}
    rc.dropped_entries = []
    if args.entries:
        payload = json.loads(args.entries.read_text(encoding="utf-8"))
        rc.mid_entries = {int(owner, 16): [int(a, 16) for a in addresses]
                          for owner, addresses in payload["mid_function"].items()}
        rc.eh_frames = {int(ea, 16): align for ea, align in payload.get("eh_frames", {}).items()}
        rc.eh_resume_sites = {int(ea, 16) for ea in payload.get("eh_resume_sites", ())}
        print(f"mid-function entries: "
              f"{sum(len(v) for v in rc.mid_entries.values()):,} in "
              f"{len(rc.mid_entries):,} functions")

    functions = sorted(image["functions"], key=lambda f: f["ea"])
    if args.limit:
        functions = functions[:args.limit]

    total_lifted = total_failed = 0
    ok_functions = 0
    sources: list[str] = []
    for fn in functions:
        if fn["size"] == 0:
            continue
        try:
            source, lifted, failed = rc.emit_function(fn)
        except Unsupported as exc:
            rc.unsupported[f"function: {exc}"] = rc.unsupported.get(f"function: {exc}", 0) + 1
            continue
        total_lifted += lifted
        total_failed += failed
        if failed == 0:
            ok_functions += 1
        if args.out:
            sources.append(source)

    if args.out:
        args.out.mkdir(parents=True, exist_ok=True)
        # Shard so no single translation unit is unreasonably large.
        shard_size = 500
        for index in range(0, len(sources), shard_size):
            shard = sources[index:index + shard_size]
            path = args.out / f"{args.prefix}_{index // shard_size:04d}.c"
            body = "\n".join(shard)
            headers = '#include "recomp_runtime.h"\n'
            if rc.mobile_game and "recomp_touch_" in body:
                headers += '#include "game_touch.h"\n'
            if rc.mobile_game and "recomp_camera_" in body:
                headers += '#include "game_camera.h"\n'
            if rc.mobile_game and "recomp_mobile_mode_" in body:
                headers += '#include "game_video.h"\n'
            if rc.mobile_game and any(hook in body for hook in (
                    "recomp_native_", "recomp_texture_upload_failed", "recomp_discard_unpublished_texture")):
                headers += '#include "game_native.h"\n'
            if rc.mobile_game and "recomp_boot_" in body:
                headers += '#include "recomp_profile.h"\n'
            if rc.revenge and "revenge_check_stall(" in body:
                headers += 'void revenge_check_stall(Cpu *cpu);\n'
            if rc.revenge and "revenge_clear_reached_zones(" in body:
                headers += 'void revenge_clear_reached_zones(Cpu *cpu);\n'
            text = headers + "\n" + body
            # Leave identical shards alone so the ARM build only recompiles
            # functions affected by a change to the lifter.
            if not path.is_file() or path.read_text(encoding="utf-8") != text:
                path.write_text(text, encoding="utf-8")
        # The authoritative list of mid-function wrappers that exist in the
        # generated C. gen_dispatch.py builds its table from this, never from
        # the requested set, so the two cannot disagree.
        (args.out / "emitted_entries.json").write_text(json.dumps({
            "entries": {f"{a:#010x}": n for a, n in sorted(rc.emitted_entries.items())},
            "dropped": [f"{a:#010x}" for a in sorted(rc.dropped_entries)],
        }, indent=2), encoding="utf-8")
        print(f"mid-function wrappers emitted: {len(rc.emitted_entries):,}, "
              f"dropped (not on an instruction boundary): {len(rc.dropped_entries):,}")

    total = total_lifted + total_failed
    pct = 100.0 * total_lifted / total if total else 0.0
    print(f"functions processed : {len(functions):,}")
    print(f"fully lifted        : {ok_functions:,} "
          f"({100.0 * ok_functions / max(1, len(functions)):.1f}%)")
    print(f"instructions        : {total:,}")
    print(f"lifted              : {total_lifted:,} ({pct:.2f}%)")
    print(f"not lifted          : {total_failed:,}")
    print(f"dead flag stores    : {rc.dead_flag_stores:,} removed")
    print(f"imports referenced  : {len(rc.import_uses):,}")
    print("\ntop unsupported opcodes:")
    for key, count in sorted(rc.unsupported.items(), key=lambda kv: -kv[1])[:30]:
        print(f"  {count:>8,}  {key}")

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps({
            "functions": len(functions),
            "fully_lifted": ok_functions,
            "instructions": total,
            "lifted": total_lifted,
            "failed": total_failed,
            "unsupported": rc.unsupported,
            "mnemonics": rc.stats,
            "imports": {f"{m}!{n}": c for (m, n), c in rc.import_uses.items()},
        }, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
