"""x87 state, comparison, transcendental and 80-bit instructions.

The basic x87 load/store/arithmetic forms live in emit_sse.py. This mixin adds
the rest of what the image uses: environment save and restore (the CRT's
floating-point setup runs these at startup), condition-code comparisons,
classification, constants, transcendental functions and 80-bit memory
operands. It sits ahead of SseMixin in the MRO and defers to it for every
form it does not handle itself.
"""
from __future__ import annotations

from capstone import CS_OP_MEM, CS_OP_REG

from lift import Unsupported

POP = "cpu->st_top = (cpu->st_top + 1) & 7;"
PUSH = "cpu->st_top = (cpu->st_top - 1) & 7;"
CLEAR_C2 = "cpu->fpu_status &= (uint16_t)~0x0400u;"

CONSTANTS = {
    "fldpi": "3.141592653589793",
    "fldl2e": "1.4426950408889634",
    "fldl2t": "3.321928094887362",
    "fldlg2": "0.3010299956639812",
    "fldln2": "0.6931471805599453",
}


class X87Mixin:
    # -- operands -----------------------------------------------------------
    def _x87_source(self, insn, op) -> str:
        """An x87 source operand: st(i) or a 4/8/10-byte memory value."""
        if op.type == CS_OP_REG:
            return self._st(self._st_index(insn, op))
        if op.type != CS_OP_MEM:
            raise Unsupported(f"{insn.mnemonic} operand")
        addr = self.mem_address(insn, op)
        reader = {4: "(double)recomp_read_f32", 8: "recomp_read_f64",
                  10: "recomp_read_f80"}.get(op.size)
        if reader is None:
            raise Unsupported(f"{insn.mnemonic} of {op.size} bytes")
        return f"{reader}({addr})"

    def _x87_other(self, insn, ops) -> str:
        """The operand compared against ST(0): explicit, or ST(1) by default."""
        explicit = [op for op in ops
                    if not (op.type == CS_OP_REG and self._st_index(insn, op) == 0)]
        return self._x87_source(insn, explicit[-1]) if explicit else self._st(1)

    # -- 80-bit loads and stores ------------------------------------------------
    def _op_fld(self, insn, ops):
        op = ops[0]
        if op.type == CS_OP_MEM and op.size == 10:
            t = self.tmp()
            return [f"double {t} = recomp_read_f80({self.mem_address(insn, op)});",
                    PUSH, f"{self._st(0)} = {t};"]
        if op.type == CS_OP_REG:
            # Read the source before the push renumbers the stack: fld st(i)
            # names a register relative to the old top.
            t = self.tmp()
            return [f"double {t} = {self._st(self._st_index(insn, op))};",
                    PUSH, f"{self._st(0)} = {t};"]
        return super()._op_fld(insn, ops)

    def _op_fstp(self, insn, ops):
        op = ops[0]
        if op.type == CS_OP_MEM and op.size == 10:
            return [f"recomp_write_f80({self.mem_address(insn, op)}, {self._st(0)});",
                    POP]
        return super()._op_fstp(insn, ops)

    def _op_fisttp(self, insn, ops):
        # SSE3 store-integer: always truncates, ignoring the control word.
        op = ops[0]
        if op.type != CS_OP_MEM:
            raise Unsupported("fisttp operand")
        writer = {2: ("recomp_write16", "int16_t"), 4: ("recomp_write32", "int32_t"),
                  8: ("recomp_write64", "int64_t")}.get(op.size)
        if writer is None:
            raise Unsupported(f"fisttp of {op.size} bytes")
        fn, ctype = writer
        return [f"{fn}({self.mem_address(insn, op)}, "
                f"(uint{op.size * 8}_t)({ctype}){self._st(0)});", POP]

    # -- environment --------------------------------------------------------
    def _op_fnstenv(self, insn, ops):
        return [f"recomp_x87_store_env(cpu, {self.mem_address(insn, ops[0])});"]

    def _op_fldenv(self, insn, ops):
        return [f"recomp_x87_load_env(cpu, {self.mem_address(insn, ops[0])});"]

    def _op_fnsave(self, insn, ops):
        return [f"recomp_x87_save(cpu, {self.mem_address(insn, ops[0])});"]

    def _op_frstor(self, insn, ops):
        return [f"recomp_x87_restore(cpu, {self.mem_address(insn, ops[0])});"]

    def _op_fninit(self, insn, ops):
        return ["recomp_x87_init(cpu);"]

    # -- integer-operand arithmetic ------------------------------------------
    def _x87_int_arith(self, insn, ops):
        op = ops[0]
        ctype = {2: ("recomp_read16", "int16_t"), 4: ("recomp_read32", "int32_t")}.get(op.size)
        if op.type != CS_OP_MEM or ctype is None:
            raise Unsupported(f"{insn.mnemonic} operand")
        value = f"(double)({ctype[1]}){ctype[0]}({self.mem_address(insn, op)})"
        st = self._st(0)
        kind = insn.mnemonic[2:]
        if kind == "subr":
            return [f"{st} = {value} - {st};"]
        if kind == "divr":
            return [f"{st} = {value} / {st};"]
        sign = {"add": "+", "sub": "-", "mul": "*", "div": "/"}[kind]
        return [f"{st} = {st} {sign} {value};"]

    _op_fiadd = _op_fisub = _op_fisubr = _x87_int_arith
    _op_fimul = _op_fidiv = _op_fidivr = _x87_int_arith

    # -- comparison ---------------------------------------------------------
    def _x87_compare(self, insn, ops, pops: int):
        lines = [f"recomp_x87_compare(cpu, {self._st(0)}, {self._x87_other(insn, ops)});"]
        return lines + [POP] * pops

    def _op_fcom(self, insn, ops):
        return self._x87_compare(insn, ops, 0)

    def _op_fcomp(self, insn, ops):
        return self._x87_compare(insn, ops, 1)

    def _op_fcompp(self, insn, ops):
        return self._x87_compare(insn, ops, 2)

    _op_fucom = _op_fcom
    _op_fucomp = _op_fcomp
    _op_fucompp = _op_fcompp

    def _x87_compare_eflags(self, insn, ops, pops: int):
        lines = [f"recomp_x87_compare_eflags(cpu, {self._st(0)}, "
                 f"{self._x87_other(insn, ops)});"]
        return lines + [POP] * pops

    def _op_fcomi(self, insn, ops):
        return self._x87_compare_eflags(insn, ops, 0)

    def _op_fcomip(self, insn, ops):
        return self._x87_compare_eflags(insn, ops, 1)

    _op_fucomi = _op_fcomi
    _op_fucomip = _op_fcomip
    # Capstone spells the popping forms both ways.
    _op_fcompi = _op_fcomip
    _op_fucompi = _op_fucomip

    def _op_ftst(self, insn, ops):
        return [f"recomp_x87_compare(cpu, {self._st(0)}, 0.0);"]

    def _op_fxam(self, insn, ops):
        return ["recomp_x87_examine(cpu);"]

    # -- constants ----------------------------------------------------------
    def _x87_constant(self, insn, ops):
        return [PUSH, f"{self._st(0)} = {CONSTANTS[insn.mnemonic]};"]

    _op_fldpi = _x87_constant
    _op_fldl2e = _x87_constant
    _op_fldl2t = _x87_constant
    _op_fldlg2 = _x87_constant
    _op_fldln2 = _x87_constant

    # -- rounding and scaling -----------------------------------------------
    def _op_frndint(self, insn, ops):
        return [f"{self._st(0)} = recomp_x87_round(cpu, {self._st(0)});"]

    def _op_fscale(self, insn, ops):
        return [f"{self._st(0)} = __builtin_ldexp({self._st(0)}, "
                f"(int)__builtin_trunc({self._st(1)}));"]

    def _op_fprem(self, insn, ops):
        # Truncating remainder. C2 clear reports the reduction as complete,
        # which it always is for a double-precision fmod.
        return [f"{self._st(0)} = __builtin_fmod({self._st(0)}, {self._st(1)});",
                CLEAR_C2]

    def _op_fprem1(self, insn, ops):
        return [f"{self._st(0)} = __builtin_remainder({self._st(0)}, {self._st(1)});",
                CLEAR_C2]

    # -- transcendental -----------------------------------------------------
    def _op_fsin(self, insn, ops):
        return [f"{self._st(0)} = __builtin_sin({self._st(0)});", CLEAR_C2]

    def _op_fcos(self, insn, ops):
        return [f"{self._st(0)} = __builtin_cos({self._st(0)});", CLEAR_C2]

    def _op_fsincos(self, insn, ops):
        t = self.tmp()
        return [f"double {t} = {self._st(0)};",
                f"{self._st(0)} = __builtin_sin({t});",
                PUSH, f"{self._st(0)} = __builtin_cos({t});", CLEAR_C2]

    def _op_fptan(self, insn, ops):
        return [f"{self._st(0)} = __builtin_tan({self._st(0)});",
                PUSH, f"{self._st(0)} = 1.0;", CLEAR_C2]

    def _op_fpatan(self, insn, ops):
        return [f"{self._st(1)} = __builtin_atan2({self._st(1)}, {self._st(0)});", POP]

    def _op_fyl2x(self, insn, ops):
        return [f"{self._st(1)} = {self._st(1)} * __builtin_log2({self._st(0)});", POP]

    def _op_f2xm1(self, insn, ops):
        return [f"{self._st(0)} = __builtin_exp2({self._st(0)}) - 1.0;"]
