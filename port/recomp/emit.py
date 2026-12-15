"""Instruction-level x86 -> C translation, built on the operand model in lift.py."""
from __future__ import annotations

from capstone import CS_OP_IMM, CS_OP_MEM, CS_OP_REG

from emit_misc import MiscMixin
from emit_simd import SimdMixin
from emit_x87 import X87Mixin
from emit_sse import SseMixin
from lift import MASK, Lifter, Operand, Unsupported

# Mnemonics with no architectural effect we need to model.
IGNORED = {"nop", "hint_nop", "pause", "prefetch", "prefetchnta", "prefetcht0",
           "prefetcht1", "prefetcht2", "endbr32"}
FENCES = {"sfence": "RELEASE", "lfence": "ACQUIRE", "mfence": "SEQ_CST"}

# Binary ALU ops: mnemonic -> (C operator, FlagOp)
ALU = {
    "add": ("+", "FLAGS_ADD"),
    "sub": ("-", "FLAGS_SUB"),
    "and": ("&", "FLAGS_LOGIC"),
    "or":  ("|", "FLAGS_LOGIC"),
    "xor": ("^", "FLAGS_LOGIC"),
}
LOCKED_ALU = {"+": "ADD", "-": "SUB", "&": "AND", "|": "OR", "^": "XOR"}

SSE_SCALAR = {
    "addss": ("f32", 0, "+"), "subss": ("f32", 0, "-"),
    "mulss": ("f32", 0, "*"), "divss": ("f32", 0, "/"),
    "addsd": ("f64", 0, "+"), "subsd": ("f64", 0, "-"),
    "mulsd": ("f64", 0, "*"), "divsd": ("f64", 0, "/"),
}

SSE_PACKED = {
    "addps": ("f32", 4, "+"), "subps": ("f32", 4, "-"),
    "mulps": ("f32", 4, "*"), "divps": ("f32", 4, "/"),
    "addpd": ("f64", 2, "+"), "subpd": ("f64", 2, "-"),
    "mulpd": ("f64", 2, "*"), "divpd": ("f64", 2, "/"),
}

# The selectors a 32-bit process observes under WOW64. Guest code only stores
# them (the CRT's failure reporting fills a CONTEXT record with them); loading
# a segment register is not modelled.
SEGMENT_SELECTORS = {"cs": 0x23, "ds": 0x2B, "es": 0x2B, "ss": 0x2B, "fs": 0x53, "gs": 0x2B}


class Emitter(X87Mixin, MiscMixin, SimdMixin, SseMixin, Lifter):
    """Adds per-instruction translation to the operand/flag model."""

    def tmp(self) -> str:
        self._tmp_counter += 1
        return f"t{self._tmp_counter}"

    def begin_function(self) -> None:
        self._tmp_counter = 0

    # -- stack --------------------------------------------------------------
    @staticmethod
    def push32(value: str) -> list[str]:
        return ["cpu->esp -= 4;", f"recomp_write32(cpu->esp, {value});"]

    def pop32(self, into: str) -> list[str]:
        return [f"uint32_t {into} = recomp_read32(cpu->esp);", "cpu->esp += 4;"]

    # -- dispatch -----------------------------------------------------------
    def translate(self, insn, fn_ea: int) -> list[str]:
        """C statements implementing one instruction, or raise Unsupported."""
        m = insn.mnemonic
        ops = insn.operands
        self.stats[m] = self.stats.get(m, 0) + 1
        if m == 'emms':
            return ['cpu->st_top = 0;']
        if any(op.type == CS_OP_REG and insn.reg_name(op.reg).startswith('mm') for op in ops):
            return self._mmx(insn, ops)

        # Capstone folds repeat and lock prefixes into the mnemonic. Strip them
        # for dispatch; the handlers re-read insn.mnemonic when the prefix
        # changes the semantics (the string ops) rather than just the timing.
        for prefix in ("rep ", "repe ", "repz ", "repne ", "repnz ", "lock "):
            if m.startswith(prefix):
                m = m[len(prefix):]
                if prefix == "lock " and m not in ALU and m not in {
                    "inc", "dec", "xadd", "cmpxchg", "cmpxchg8b", "xchg",
                }:
                    raise Unsupported(insn.mnemonic)
                break

        if m in IGNORED:
            return []
        if m in FENCES:
            return [f"__atomic_thread_fence(__ATOMIC_{FENCES[m]});"]

        handler = getattr(self, f"_op_{m}", None)
        if handler is not None:
            return handler(insn, ops)

        if m in ALU:
            return self._alu(insn, ops, *ALU[m])
        if m in SSE_SCALAR:
            return self._sse_scalar(insn, ops, *SSE_SCALAR[m])
        if m in SSE_PACKED:
            return self._sse_packed(insn, ops, *SSE_PACKED[m])
        if m.startswith("j") and insn.group(__import__("capstone").CS_GRP_JUMP):
            return self._jcc(insn, ops)
        if m.startswith("set"):
            return self._setcc(insn, ops)
        if m.startswith("cmov"):
            return self._cmovcc(insn, ops)
        # SSE compares spelled with their predicate: cmpnlepd, cmpeqsd, ...
        if m.startswith("cmp") and m[-2:] in ("ss", "sd", "ps", "pd"):
            predicate = m[3:-2]
            if predicate in self.SSE_PREDICATES:
                return self._sse_compare(insn, ops, predicate, m[-2:])

        raise Unsupported(m)

    # -- data movement ------------------------------------------------------
    def _mmx(self, insn, ops):
        # MMX uses the physical x87 registers. Snapshot both inputs before packing.
        def reg(op):
            name = insn.reg_name(op.reg) if op.type == CS_OP_REG else ''
            return f'cpu->mm[{int(name[2:])}]' if name.startswith('mm') else None

        m = insn.mnemonic
        dst = reg(ops[0])
        src = reg(ops[1]) or self.operand(insn, ops[1]).read
        if m in ('movq', 'movd'):
            if m == 'movd':
                src = f'(uint32_t)({src})'
            if dst:
                return [f'{dst} = {src};']
            return self.assign(self.operand(insn, ops[0]), src)
        if not dst:
            raise Unsupported(m)
        lines = ['{', f'Xmm a = {{.u64 = {{{dst}}}}}, b = {{.u64 = {{{src}}}}}, r = {{0}};']
        if m in ('pxor', 'por'):
            op = '^' if m == 'pxor' else '|'
            lines.append(f'r.u64[0] = a.u64[0] {op} b.u64[0];')
        elif m in ('paddw', 'paddd', 'psraw', 'psrad', 'punpcklwd', 'punpckldq'):
            bits = 16 if m.endswith(('w','wd')) else 32
            for i in range(64 // bits):
                if m.startswith('padd'):
                    value = f'a.u{bits}[{i}] + b.u{bits}[{i}]'
                elif m.startswith('psra'):
                    value = f'a.i{bits}[{i}] >> (b.u64[0] < {bits} ? b.u64[0] : {bits-1})'
                else:
                    value = f'{"ab"[i%2]}.u{bits}[{i//2}]'
                lines.append(f'r.u{bits}[{i}] = {value};')
        elif m == 'pmaddwd':
            for i in (0, 2):
                lines.append(f'r.u32[{i//2}] = (uint32_t)(a.i16[{i}] * b.i16[{i}]) + a.i16[{i+1}] * b.i16[{i+1}];')
        elif m in ('packuswb', 'packssdw'):
            bits, field, lo, hi = (16, 'u8', 0, 255) if m == 'packuswb' else (32, 'i16', -32768, 32767)
            count = 64 // bits
            for i in range(2 * count):
                x = f'{"ab"[i//count]}.i{bits}[{i%count}]'
                lines.append(f'r.{field}[{i}] = {x} < {lo} ? {lo} : {x} > {hi} ? {hi} : {x};')
        else:
            raise Unsupported(m)
        return lines + [f'{dst} = r.u64[0];', '}']

    def _op_mov(self, insn, ops):
        dst = self.operand(insn, ops[0])
        if ops[1].type == CS_OP_REG:
            segment = insn.reg_name(ops[1].reg).lower()
            if segment in SEGMENT_SELECTORS:
                # A register destination receives the zero-extended selector.
                return self.assign(dst, f"{SEGMENT_SELECTORS[segment]:#x}u")
        src = self.operand(insn, ops[1])
        if dst.kind == "xmm" or src.kind == "xmm":
            raise Unsupported("mov with xmm operand")
        return self.assign(dst, src.read)

    def _op_movzx(self, insn, ops):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        return self.assign(dst, f"(({src.read}) & {MASK[src.size]})")

    def _op_movsx(self, insn, ops):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        signed = {1: "int8_t", 2: "int16_t", 4: "int32_t"}[src.size]
        return self.assign(dst, f"(uint32_t)(int32_t)({signed})({src.read})")

    def _op_lea(self, insn, ops):
        dst = self.operand(insn, ops[0])
        # LEA computes the address without the segment base or any access.
        addr = self.mem_address(insn, ops[1])
        return self.assign(dst, addr)

    def _op_xchg(self, insn, ops):
        a = self.operand(insn, ops[0])
        b = self.operand(insn, ops[1])
        t = self.tmp()
        if a.kind == "mem" or b.kind == "mem":
            mem, reg = (a, b) if a.kind == "mem" else (b, a)
            return [self._atomic_rmw(t, mem, "EXCHANGE", reg.read)] + self.assign(reg, t)
        return ([f"uint32_t {t} = {a.read};"]
                + self.assign(a, b.read)
                + self.assign(b, t))

    def _op_push(self, insn, ops):
        src = self.operand(insn, ops[0])
        # x86 evaluates the source, including any esp-relative address and
        # `push esp` itself, before decrementing esp. Reading it after the
        # decrement pushes the neighbouring stack slot instead, which MSVC's
        # frequent `push dword ptr [esp+N]` turns into silent corruption.
        t = self.tmp()
        if src.size == 4:
            return [f"uint32_t {t} = {src.read};"] + self.push32(t)
        if src.size == 2:
            return [f"uint32_t {t} = {src.read};", "cpu->esp -= 2;",
                    f"recomp_write16(cpu->esp, (uint16_t){t});"]
        raise Unsupported(f"push of {src.size} bytes")

    def _op_pop(self, insn, ops):
        dst = self.operand(insn, ops[0])
        t = self.tmp()
        if dst.size == 2:
            return ([f"uint32_t {t} = recomp_read16(cpu->esp);", "cpu->esp += 2;"]
                    + self.assign(dst, t))
        if dst.size != 4:
            raise Unsupported(f"pop of {dst.size} bytes")
        # Read before adjusting esp: `pop esp` must load the stacked value.
        return ([f"uint32_t {t} = recomp_read32(cpu->esp);", "cpu->esp += 4;"]
                + self.assign(dst, t))

    def _op_leave(self, insn, ops):
        return ["cpu->esp = cpu->ebp;",
                "cpu->ebp = recomp_read32(cpu->esp);",
                "cpu->esp += 4;"]

    def _op_pushfd(self, insn, ops):
        return self.push32("recomp_flags_read(cpu)")

    def _op_popfd(self, insn, ops):
        t = self.tmp()
        return ([f"uint32_t {t} = recomp_read32(cpu->esp);", "cpu->esp += 4;",
                 f"recomp_flags_write(cpu, {t});"])

    def _op_cdq(self, insn, ops):
        return ["cpu->edx = (uint32_t)((int32_t)cpu->eax >> 31);"]

    def _op_cwde(self, insn, ops):
        return ["cpu->eax = (uint32_t)(int32_t)(int16_t)(cpu->eax & 0xFFFFu);"]

    def _op_cld(self, insn, ops):
        return ["cpu->flags_eager &= ~FLAG_DF;"]

    def _op_std(self, insn, ops):
        return ["cpu->flags_eager |= FLAG_DF;"]

    # -- arithmetic ---------------------------------------------------------
    def _alu(self, insn, ops, operator: str, flag_op: str):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = dst.size
        a, b, res = self.tmp(), self.tmp(), self.tmp()
        locked = insn.mnemonic.startswith("lock ")
        if locked:
            lines = [f"uint32_t {b} = {src.read};",
                     self._atomic_rmw(a, dst, LOCKED_ALU[operator], b)]
        else:
            lines = [f"uint32_t {a} = {dst.read};", f"uint32_t {b} = {src.read};"]
        lines.append(f"uint32_t {res} = ({a} {operator} {b}) & {MASK[size]};")
        if not locked:
            lines += self.assign(dst, res)
        lines += self.record_flags(flag_op, size, a, b, res)
        return lines

    def _op_cmp(self, insn, ops):
        a_op = self.operand(insn, ops[0])
        b_op = self.operand(insn, ops[1])
        size = a_op.size
        a, b, res = self.tmp(), self.tmp(), self.tmp()
        return ([f"uint32_t {a} = {a_op.read};",
                 f"uint32_t {b} = {b_op.read};",
                 f"uint32_t {res} = ({a} - {b}) & {MASK[size]};"]
                + self.record_flags("FLAGS_SUB", size, a, b, res))

    def _op_test(self, insn, ops):
        a_op = self.operand(insn, ops[0])
        b_op = self.operand(insn, ops[1])
        size = a_op.size
        a, b, res = self.tmp(), self.tmp(), self.tmp()
        return ([f"uint32_t {a} = {a_op.read};",
                 f"uint32_t {b} = {b_op.read};",
                 f"uint32_t {res} = ({a} & {b}) & {MASK[size]};"]
                + self.record_flags("FLAGS_LOGIC", size, a, b, res))

    def _op_adc(self, insn, ops):
        return self._carry_alu(insn, ops, "+", "FLAGS_ADC")

    def _op_sbb(self, insn, ops):
        return self._carry_alu(insn, ops, "-", "FLAGS_SBB")

    def _carry_alu(self, insn, ops, operator: str, flag_op: str):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = dst.size
        a, b, c, res = self.tmp(), self.tmp(), self.tmp(), self.tmp()
        lines = [
            f"uint32_t {c} = recomp_flag_cf(cpu) ? 1u : 0u;",
            f"uint32_t {a} = {dst.read};",
            f"uint32_t {b} = {src.read};",
            f"uint32_t {res} = ({a} {operator} {b} {operator} {c}) & {MASK[size]};",
        ]
        lines += self.assign(dst, res)
        lines += self.record_flags(flag_op, size, a, b, res, aux=c)
        return lines

    def _op_inc(self, insn, ops):
        return self._inc_dec(insn, ops, "+", "FLAGS_INC")

    def _op_dec(self, insn, ops):
        return self._inc_dec(insn, ops, "-", "FLAGS_DEC")

    def _inc_dec(self, insn, ops, operator: str, flag_op: str):
        dst = self.operand(insn, ops[0])
        size = dst.size
        a, res = self.tmp(), self.tmp()
        # INC/DEC preserve CF, so snapshot it before overwriting the flag state.
        cf = self.tmp()
        locked = insn.mnemonic.startswith("lock ")
        lines = [
            f"uint32_t {cf} = recomp_flag_cf(cpu) ? FLAG_CF : 0u;",
            self._atomic_rmw(a, dst, LOCKED_ALU[operator], "1u") if locked
            else f"uint32_t {a} = {dst.read};",
            f"uint32_t {res} = ({a} {operator} 1u) & {MASK[size]};",
        ]
        if not locked:
            lines += self.assign(dst, res)
        lines += self.record_flags(flag_op, size, a, "1u", res)
        lines.append(f"cpu->flags_eager = (cpu->flags_eager & ~FLAG_CF) | {cf};")
        return lines

    def _op_neg(self, insn, ops):
        dst = self.operand(insn, ops[0])
        size = dst.size
        a, res = self.tmp(), self.tmp()
        lines = [f"uint32_t {a} = {dst.read};",
                 f"uint32_t {res} = (0u - {a}) & {MASK[size]};"]
        lines += self.assign(dst, res)
        lines += self.record_flags("FLAGS_NEG", size, a, "0u", res)
        return lines

    def _op_not(self, insn, ops):
        dst = self.operand(insn, ops[0])
        # NOT affects no flags.
        return self.assign(dst, f"(~({dst.read})) & {MASK[dst.size]}")

    def _op_imul(self, insn, ops):
        if len(ops) == 1:
            src = self.operand(insn, ops[0])
            if src.size == 1:
                p = self.tmp()
                return ([f"int32_t {p} = (int32_t)(int8_t)cpu->eax * (int32_t)(int8_t)({src.read});",
                         f"cpu->eax = (cpu->eax & 0xFFFF0000u) | (uint16_t){p};"]
                        + self.record_flags("FLAGS_MUL", 4, "0u", "0u", "cpu->eax",
                                            aux=f"({p} != (int8_t){p}) ? 1u : 0u"))
            if src.size != 4:
                raise Unsupported(f"one-operand imul of {src.size} bytes")
            p = self.tmp()
            return ([f"int64_t {p} = (int64_t)(int32_t)cpu->eax * "
                     f"(int64_t)(int32_t)({src.read});",
                     f"cpu->eax = (uint32_t){p};",
                     f"cpu->edx = (uint32_t)((uint64_t){p} >> 32);"]
                    + self.record_flags("FLAGS_MUL", 4, "cpu->eax", "0u", "cpu->eax",
                                        aux=f"(({p} >> 31) != ({p} >> 63)) ? 1u : 0u"))
        dst = self.operand(insn, ops[0])
        lhs = self.operand(insn, ops[1]) if len(ops) >= 2 else dst
        rhs = self.operand(insn, ops[2]) if len(ops) == 3 else lhs
        if len(ops) == 2:
            lhs, rhs = dst, self.operand(insn, ops[1])
        if dst.size == 2:
            p = self.tmp()
            return ([f"int32_t {p} = (int32_t)(int16_t)({lhs.read}) * (int32_t)(int16_t)({rhs.read});"]
                    + self.assign(dst, f"(uint16_t){p}")
                    + self.record_flags("FLAGS_MUL", 4, "0u", "0u", f"(uint32_t){p}",
                                        aux=f"({p} != (int16_t){p}) ? 1u : 0u"))
        if dst.size != 4:
            raise Unsupported(f"imul into {dst.size} bytes")
        p = self.tmp()
        lines = [f"int64_t {p} = (int64_t)(int32_t)({lhs.read}) * "
                 f"(int64_t)(int32_t)({rhs.read});"]
        lines += self.assign(dst, f"(uint32_t){p}")
        lines += self.record_flags("FLAGS_MUL", 4, "0u", "0u", f"(uint32_t){p}",
                                   aux=f"(({p} >> 31) != ({p} >> 63)) ? 1u : 0u")
        return lines

    def _op_mul(self, insn, ops):
        src = self.operand(insn, ops[0])
        if src.size != 4:
            raise Unsupported(f"mul of {src.size} bytes")
        p = self.tmp()
        return ([f"uint64_t {p} = (uint64_t)cpu->eax * (uint64_t)({src.read});",
                 f"cpu->eax = (uint32_t){p};",
                 f"cpu->edx = (uint32_t)({p} >> 32);"]
                + self.record_flags("FLAGS_MUL", 4, "0u", "0u", "cpu->eax",
                                    aux=f"(({p} >> 32) != 0) ? 1u : 0u"))

    def _op_div(self, insn, ops):
        src = self.operand(insn, ops[0])
        if src.size != 4:
            raise Unsupported(f"div of {src.size} bytes")
        d, n = self.tmp(), self.tmp()
        return [f"uint32_t {d} = {src.read};",
                f"if ({d} == 0) recomp_divide_error(cpu);",
                f"uint64_t {n} = ((uint64_t)cpu->edx << 32) | cpu->eax;",
                f"cpu->eax = (uint32_t)({n} / {d});",
                f"cpu->edx = (uint32_t)({n} % {d});"]

    def _op_idiv(self, insn, ops):
        src = self.operand(insn, ops[0])
        if src.size != 4:
            raise Unsupported(f"idiv of {src.size} bytes")
        d, n = self.tmp(), self.tmp()
        return [f"int32_t {d} = (int32_t)({src.read});",
                f"if ({d} == 0) recomp_divide_error(cpu);",
                f"int64_t {n} = (int64_t)(((uint64_t)cpu->edx << 32) | cpu->eax);",
                f"cpu->eax = (uint32_t)(int32_t)({n} / {d});",
                f"cpu->edx = (uint32_t)(int32_t)({n} % {d});"]

    # -- shifts -------------------------------------------------------------
    def _shift(self, insn, ops, flag_op: str):
        dst = self.operand(insn, ops[0])
        amount = self.operand(insn, ops[1]) if len(ops) > 1 else Operand("imm", 1, "1u")
        size = dst.size
        a, c, res, last = self.tmp(), self.tmp(), self.tmp(), self.tmp()
        bits = size * 8
        lines = [
            f"uint32_t {a} = {dst.read};",
            f"uint32_t {c} = ({amount.read}) & 31u;",
            f"uint32_t {res} = {a};",
            f"uint32_t {last} = 0u;",
            f"if ({c} != 0) {{",
        ]
        if flag_op == "FLAGS_SHL":
            lines += [f"  {last} = ({c} <= {bits}) ? (({a} >> ({bits} - {c})) & 1u) : 0u;",
                      f"  {res} = ({a} << {c}) & {MASK[size]};"]
        elif flag_op == "FLAGS_SHR":
            lines += [f"  {last} = (({a} & {MASK[size]}) >> ({c} - 1u)) & 1u;",
                      f"  {res} = (({a} & {MASK[size]}) >> {c}) & {MASK[size]};"]
        else:  # SAR
            signed = {1: "int8_t", 2: "int16_t", 4: "int32_t"}[size]
            lines += [f"  {last} = (({a} & {MASK[size]}) >> ({c} - 1u)) & 1u;",
                      f"  {res} = (uint32_t)(({signed})({a}) >> {c}) & {MASK[size]};"]
        lines.append("}")
        lines += self.assign(dst, res)
        # A zero shift count leaves every flag untouched.
        lines.append(f"if ({c} != 0) {{")
        lines += [f"  {s}" for s in self.record_flags(flag_op, size, a, c, res, aux=last)]
        lines.append("}")
        return lines

    def _op_shl(self, insn, ops):
        return self._shift(insn, ops, "FLAGS_SHL")

    _op_sal = _op_shl

    def _op_shr(self, insn, ops):
        return self._shift(insn, ops, "FLAGS_SHR")

    def _op_sar(self, insn, ops):
        return self._shift(insn, ops, "FLAGS_SAR")

    def _rotate(self, insn, ops, left: bool):
        dst = self.operand(insn, ops[0])
        amount = self.operand(insn, ops[1]) if len(ops) > 1 else Operand("imm", 1, "1u")
        size = dst.size
        bits = size * 8
        a, c, res, masked = self.tmp(), self.tmp(), self.tmp(), self.tmp()
        if left:
            expr = f"(({a} << {c}) | ({a} >> ({bits} - {c})))"
        else:
            expr = f"(({a} >> {c}) | ({a} << ({bits} - {c})))"
        return [f"uint32_t {a} = {dst.read} & {MASK[size]};",
                f"uint32_t {masked} = ({amount.read}) & 31u;",
                f"uint32_t {c} = {masked} & {bits - 1}u;",
                f"uint32_t {res} = {c} ? ({expr} & {MASK[size]}) : {a};"] \
            + self.assign(dst, res) + self._rotate_flags(res, masked, bits, left)

    def _rotate_flags(self, res, count, bits, left):
        f = self.tmp()
        cf = f"({res} & 1u)" if left else f"(({res} >> {bits - 1}) & 1u)"
        of = (f"(({res} >> {bits - 1}) ^ {cf}) & 1u" if left else
              f"(({res} >> {bits - 1}) ^ ({res} >> {bits - 2})) & 1u")
        return [f"if ({count}) {{", f"  uint32_t {f} = recomp_flags_read(cpu);",
                f"  {f} = ({f} & ~FLAG_CF) | ({cf} ? FLAG_CF : 0u);",
                f"  if ({count} == 1u) {f} = ({f} & ~FLAG_OF) | (({of}) ? FLAG_OF : 0u);",
                f"  recomp_flags_write(cpu, {f});", "}"]

    def _op_rol(self, insn, ops):
        return self._rotate(insn, ops, True)

    def _op_ror(self, insn, ops):
        return self._rotate(insn, ops, False)

    # -- conditionals -------------------------------------------------------
    def _setcc(self, insn, ops):
        dst = self.operand(insn, ops[0])
        cond = self.condition(insn.mnemonic[3:])
        return self.assign(dst, f"({cond} ? 1u : 0u)")

    def _cmovcc(self, insn, ops):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        cond = self.condition(insn.mnemonic[4:])
        return [f"if ({cond}) {{"] + [f"  {s}" for s in self.assign(dst, src.read)] + ["}"]
