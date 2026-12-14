"""Translate x86-32 functions from a PE image into C targeting the recomp runtime.

Each guest function becomes `void fn_<ea>(Cpu *cpu)`. Guest registers and
memory are explicit, so the host compiler (NDK clang for arm64-v8a) is free to
keep hot values in ARM64 registers while the semantics stay bit-exact.

Design rules:
  * No instruction is ever emitted approximately. An opcode this module does
    not model raises Unsupported, and the driver reports coverage. Silently
    wrong arithmetic in 1.07M instructions is undebuggable.
  * Flags are recorded, not computed: an arithmetic op stores its operands and
    kind into the Cpu, and only a consumer materializes a bit.
  * Control flow inside a function becomes a local `switch` dispatch on the
    guest address, which keeps computed jumps and mid-function jump targets
    expressible without inventing structured control flow.

Input is the JSON produced by tools/recomp_export.py plus the original PE.
"""
from __future__ import annotations

import argparse
import json
from dataclasses import dataclass, field
from pathlib import Path

import pefile
from capstone import (
    CS_ARCH_X86,
    CS_GRP_JUMP,
    CS_MODE_32,
    CS_OP_IMM,
    CS_OP_MEM,
    CS_OP_REG,
    Cs,
)
from capstone.x86 import X86_REG_RIP


class Unsupported(Exception):
    """An opcode the lifter does not model. Never emit a guess."""


def has_fallthrough(mnemonic: str) -> bool:
    return mnemonic not in {
        "jmp", "ljmp", "ret", "retn", "retf", "iret", "iretd", "iretq",
        "int3", "ud2", "hlt",
    }


# ---------------------------------------------------------------------------
# Register model
# ---------------------------------------------------------------------------
GPR32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
GPR16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"]
GPR8L = ["al", "cl", "dl", "bl"]
GPR8H = ["ah", "ch", "dh", "bh"]

# reg name -> (field, byte width, bit shift within the 32-bit field)
REGS: dict[str, tuple[str, int, int]] = {}
for _i, _n in enumerate(GPR32):
    REGS[_n] = (_n, 4, 0)
for _i, _n in enumerate(GPR16):
    REGS[_n] = (GPR32[_i], 2, 0)
for _i, _n in enumerate(GPR8L):
    REGS[_n] = (GPR32[_i], 1, 0)
for _i, _n in enumerate(GPR8H):
    REGS[_n] = (GPR32[_i], 1, 8)
XMM = {f"xmm{i}": i for i in range(8)}

MASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}
MASK_VALUE = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF}


@dataclass
class Operand:
    """A lifted operand that can be read as a C expression and assigned to."""
    kind: str            # "reg" | "xmm" | "mem" | "imm"
    size: int
    read: str
    reg: str | None = None
    shift: int = 0
    addr: str | None = None   # C expression for the guest address, mem only
    index: int = 0            # xmm register number


class Lifter:
    def __init__(self, image: dict, pe: pefile.PE):
        self.image = image
        self.pe = pe
        self.md = Cs(CS_ARCH_X86, CS_MODE_32)
        self.md.detail = True
        self.functions = {f["ea"]: f for f in image["functions"]}
        self.import_slots = {i["slot"]: i for i in image["imports"]}
        self.switches = {s["ea"]: s for s in image["switches"]}
        self.stats: dict[str, int] = {}
        self.unsupported: dict[str, int] = {}
        # function ea -> addresses inside it that need an entry point of their
        # own, because the image stores a pointer to them.
        self.mid_entries: dict[int, list[int]] = {}

        self.sections = []
        base = pe.OPTIONAL_HEADER.ImageBase
        for s in pe.sections:
            self.sections.append((
                base + s.VirtualAddress,
                base + s.VirtualAddress + s.Misc_VirtualSize,
                s.get_data(),
            ))

    # -- image access -------------------------------------------------------
    def code_at(self, ea: int, size: int) -> bytes:
        for start, end, data in self.sections:
            if start <= ea < end:
                off = ea - start
                return data[off:off + size]
        raise Unsupported(f"address {ea:#x} outside the mapped image")

    # -- operand lifting ----------------------------------------------------
    def reg_operand(self, name: str) -> Operand:
        name = name.lower()
        if name in XMM:
            return Operand("xmm", 16, f"cpu->xmm[{XMM[name]}]", index=XMM[name])
        if name not in REGS:
            raise Unsupported(f"register {name}")
        field_name, size, shift = REGS[name]
        if size == 4:
            read = f"cpu->{field_name}"
        else:
            read = f"((cpu->{field_name} >> {shift}) & {MASK[size]})"
        return Operand("reg", size, read, reg=field_name, shift=shift)

    def mem_address(self, insn, op) -> str:
        m = op.mem
        parts: list[str] = []
        if m.base:
            name = insn.reg_name(m.base)
            if m.base == X86_REG_RIP:
                raise Unsupported("rip-relative addressing in 32-bit code")
            parts.append(self.reg_operand(name).read)
        if m.index:
            idx = self.reg_operand(insn.reg_name(m.index)).read
            parts.append(f"{idx} * {m.scale}" if m.scale != 1 else idx)
        if m.disp or not parts:
            parts.append(f"{m.disp & 0xFFFFFFFF:#x}u")
        expr = " + ".join(parts)
        segment = getattr(m, "segment", 0) or getattr(m, "segi", 0)
        if segment:
            seg = insn.reg_name(segment).lower()
            if seg == "fs":
                expr = f"cpu->fs_base + ({expr})"
            elif seg == "gs":
                expr = f"cpu->gs_base + ({expr})"
            elif seg not in ("ds", "es", "ss", "cs"):
                raise Unsupported(f"segment {seg}")
        return f"(uint32_t)({expr})"

    def operand(self, insn, op) -> Operand:
        if op.type == CS_OP_REG:
            return self.reg_operand(insn.reg_name(op.reg))
        if op.type == CS_OP_IMM:
            return Operand("imm", op.size, f"{op.imm & 0xFFFFFFFF:#x}u")
        if op.type == CS_OP_MEM:
            addr = self.mem_address(insn, op)
            size = op.size
            if size in (1, 2, 4, 8):
                read = f"recomp_read{size * 8}({addr})"
            elif size == 16:
                read = f"(*(const Xmm *)recomp_ptr({addr}))"
            else:
                raise Unsupported(f"{size}-byte memory operand")
            return Operand("mem", size, read, addr=addr)
        raise Unsupported(f"operand type {op.type}")

    def assign(self, dst: Operand, value: str) -> list[str]:
        """C statements writing `value` into `dst` with correct x86 width semantics."""
        if dst.kind == "reg":
            if dst.size == 4:
                return [f"cpu->{dst.reg} = {value};"]
            # Partial register writes preserve the untouched bits.
            keep = (~(MASK_VALUE[dst.size] << dst.shift)) & 0xFFFFFFFF
            return [
                f"cpu->{dst.reg} = (cpu->{dst.reg} & {keep:#010x}u) | "
                f"((({value}) & {MASK[dst.size]}) << {dst.shift});"
            ]
        if dst.kind == "mem":
            if dst.size == 16:
                return [f"*(Xmm *)recomp_ptr({dst.addr}) = {value};"]
            return [f"recomp_write{dst.size * 8}({dst.addr}, {value});"]
        if dst.kind == "xmm":
            return [f"cpu->xmm[{dst.index}] = {value};"]
        raise Unsupported(f"assignment to {dst.kind}")

    # -- flag helpers -------------------------------------------------------
    @staticmethod
    def record_flags(op: str, size: int, a: str, b: str, res: str,
                     aux: str = "0") -> list[str]:
        return [
            f"cpu->flags_a = {a};",
            f"cpu->flags_b = {b};",
            f"cpu->flags_res = {res};",
            f"cpu->flags_op = {op};",
            f"cpu->flags_size = {size};",
            f"cpu->flags_aux = {aux};",
        ]

    CONDITIONS = {
        "o": "recomp_flag_of(cpu)",
        "no": "!recomp_flag_of(cpu)",
        "b": "recomp_flag_cf(cpu)",
        "ae": "!recomp_flag_cf(cpu)",
        "e": "recomp_flag_zf(cpu)",
        "ne": "!recomp_flag_zf(cpu)",
        "be": "(recomp_flag_cf(cpu) || recomp_flag_zf(cpu))",
        "a": "(!recomp_flag_cf(cpu) && !recomp_flag_zf(cpu))",
        "s": "recomp_flag_sf(cpu)",
        "ns": "!recomp_flag_sf(cpu)",
        "p": "recomp_flag_pf(cpu)",
        "np": "!recomp_flag_pf(cpu)",
        "l": "(recomp_flag_sf(cpu) != recomp_flag_of(cpu))",
        "ge": "(recomp_flag_sf(cpu) == recomp_flag_of(cpu))",
        "le": "(recomp_flag_zf(cpu) || recomp_flag_sf(cpu) != recomp_flag_of(cpu))",
        "g": "(!recomp_flag_zf(cpu) && recomp_flag_sf(cpu) == recomp_flag_of(cpu))",
        # jecxz/jcxz test the count register, not the flags.
        "ecxz": "(cpu->ecx == 0)",
        "cxz": "((cpu->ecx & 0xFFFFu) == 0)",
    }
    # Capstone spells some conditions with alternate mnemonics.
    ALIASES = {"c": "b", "nae": "b", "nb": "ae", "nc": "ae", "z": "e", "nz": "ne",
               "na": "be", "nbe": "a", "pe": "p", "po": "np", "nge": "l",
               "nl": "ge", "ng": "le", "nle": "g"}

    def condition(self, suffix: str) -> str:
        suffix = self.ALIASES.get(suffix, suffix)
        if suffix not in self.CONDITIONS:
            raise Unsupported(f"condition {suffix}")
        return self.CONDITIONS[suffix]
