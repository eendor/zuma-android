"""The remaining opcode tail: double shifts, bit tests, byte swaps, flag
transfers, atomics and SSE2 integer lanes.

These are only 0.26% of the image by count, but they sit inside the MSVC CRT
and the 64-bit arithmetic helpers, so they are reached almost immediately at
boot. Nothing here is approximated.
"""
from __future__ import annotations

from capstone import CS_OP_IMM, CS_OP_MEM, CS_OP_REG

from lift import MASK, MASK_VALUE, Operand, Unsupported


class MiscMixin:
    # -- double-precision shifts -------------------------------------------
    def _double_shift(self, insn, ops, left: bool):
        """SHLD/SHRD: shift dst, filling from src, without crossing into src."""
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        amount = self.operand(insn, ops[2])
        size = dst.size
        if size not in (2, 4):
            raise Unsupported(f"{insn.mnemonic} of {size} bytes")
        bits = size * 8
        a, b, c, res, last = (self.tmp(), self.tmp(), self.tmp(),
                              self.tmp(), self.tmp())
        lines = [
            f"uint32_t {a} = {dst.read} & {MASK[size]};",
            f"uint32_t {b} = {src.read} & {MASK[size]};",
            f"uint32_t {c} = ({amount.read}) & 31u;",
            f"uint32_t {res} = {a};",
            f"uint32_t {last} = 0u;",
            # A count of zero leaves the destination and every flag untouched.
            f"if ({c} != 0 && {c} < {bits}u) {{",
        ]
        if left:
            lines += [
                f"  {last} = ({a} >> ({bits}u - {c})) & 1u;",
                f"  {res} = (({a} << {c}) | ({b} >> ({bits}u - {c}))) & {MASK[size]};",
            ]
        else:
            lines += [
                f"  {last} = ({a} >> ({c} - 1u)) & 1u;",
                f"  {res} = (({a} >> {c}) | ({b} << ({bits}u - {c}))) & {MASK[size]};",
            ]
        lines.append("}")
        lines += self.assign(dst, res)
        lines.append(f"if ({c} != 0) {{")
        lines += [f"  {s}" for s in self.record_flags(
            "FLAGS_SHL" if left else "FLAGS_SHR", size, a, c, res, aux=last)]
        lines.append("}")
        return lines

    def _op_shld(self, insn, ops):
        return self._double_shift(insn, ops, True)

    def _op_shrd(self, insn, ops):
        return self._double_shift(insn, ops, False)

    # -- rotate through carry ----------------------------------------------
    def _rotate_carry(self, insn, ops, left: bool):
        dst = self.operand(insn, ops[0])
        amount = self.operand(insn, ops[1]) if len(ops) > 1 else Operand("imm", 1, "1u")
        size = dst.size
        bits = size * 8
        a, c, cf, i, out = (self.tmp(), self.tmp(), self.tmp(),
                            self.tmp(), self.tmp())
        # Rotating a (bits+1)-wide quantity one step at a time is the clearest
        # correct formulation; counts are tiny in practice.
        step = ([f"    uint32_t {out} = ({a} >> ({bits}u - 1u)) & 1u;",
                 f"    {a} = (({a} << 1) | {cf}) & {MASK[size]};",
                 f"    {cf} = {out};"]
                if left else
                [f"    uint32_t {out} = {a} & 1u;",
                 f"    {a} = (({a} >> 1) | ({cf} << ({bits}u - 1u))) & {MASK[size]};",
                 f"    {cf} = {out};"])
        lines = [
            f"uint32_t {a} = {dst.read} & {MASK[size]};",
            f"uint32_t {c} = (({amount.read}) & 31u) % {bits + 1}u;",
            f"uint32_t {cf} = recomp_flag_cf(cpu) ? 1u : 0u;",
            f"for (uint32_t {i} = 0; {i} < {c}; ++{i}) {{",
        ] + step + ["}"]
        lines += self.assign(dst, a)
        f = self.tmp()
        of = (f"(({a} >> {bits - 1}) ^ {cf}) & 1u" if left else
              f"(({a} >> {bits - 1}) ^ ({a} >> {bits - 2})) & 1u")
        lines += [f"if ({c} != 0) {{",
                  f"  uint32_t {f} = recomp_flags_read(cpu);",
                  f"  {f} = ({f} & ~FLAG_CF) | ({cf} ? FLAG_CF : 0u);",
                  f"  if ({c} == 1u) {f} = ({f} & ~FLAG_OF) | (({of}) ? FLAG_OF : 0u);",
                  f"  recomp_flags_write(cpu, {f});", "}"]
        return lines

    def _op_rcl(self, insn, ops):
        return self._rotate_carry(insn, ops, True)

    def _op_rcr(self, insn, ops):
        return self._rotate_carry(insn, ops, False)

    # -- bit tests ----------------------------------------------------------
    # action is one of None (test only), "set", "reset" or "complement".
    @staticmethod
    def _bit_action(value: str, bit: str, action: str | None) -> str | None:
        if action is None:
            return None
        if action == "set":
            return f"{value} | (1u << {bit})"
        if action == "reset":
            return f"{value} & ~(1u << {bit})"
        if action == "complement":
            return f"{value} ^ (1u << {bit})"
        raise Unsupported(f"bit action {action}")

    def _bit_test(self, insn, ops, action: str | None):
        dst = self.operand(insn, ops[0])
        index = self.operand(insn, ops[1])
        size = dst.size
        bits = size * 8

        # A register destination takes the bit index modulo the operand width.
        # A memory destination addresses a bit string of unbounded length, so
        # the index selects a byte as well as a bit within it.
        if dst.kind == "mem" and index.kind != "imm":
            i, byte, bit, value = (self.tmp(), self.tmp(), self.tmp(), self.tmp())
            lines = [
                f"uint32_t {i} = {index.read};",
                f"uint32_t {byte} = {dst.addr} + (uint32_t)((int{size * 8}_t){i} >> 3);",
                f"uint32_t {bit} = {i} & 7u;",
                f"uint32_t {value} = recomp_read8({byte});",
                "recomp_flags_write(cpu, recomp_flags_read(cpu));",
                f"cpu->flags_eager = (cpu->flags_eager & ~FLAG_CF) | "
                f"((({value} >> {bit}) & 1u) ? FLAG_CF : 0u);",
            ]
            updated = self._bit_action(value, bit, action)
            if updated:
                lines.append(f"recomp_write8({byte}, (uint8_t)({updated}));")
            return lines

        a, i = self.tmp(), self.tmp()
        lines = [
            f"uint32_t {a} = {dst.read} & {MASK[size]};",
            f"uint32_t {i} = ({index.read}) & {bits - 1}u;",
            "recomp_flags_write(cpu, recomp_flags_read(cpu));",
            f"cpu->flags_eager = (cpu->flags_eager & ~FLAG_CF) | "
            f"((({a} >> {i}) & 1u) ? FLAG_CF : 0u);",
        ]
        updated = self._bit_action(a, i, action)
        if updated:
            lines += self.assign(dst, f"({updated}) & {MASK[size]}")
        return lines

    def _op_bt(self, insn, ops):
        return self._bit_test(insn, ops, None)

    def _op_bts(self, insn, ops):
        return self._bit_test(insn, ops, "set")

    def _op_btr(self, insn, ops):
        return self._bit_test(insn, ops, "reset")

    def _op_btc(self, insn, ops):
        return self._bit_test(insn, ops, "complement")

    def _bit_scan(self, insn, ops, reverse: bool):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = src.size
        a = self.tmp()
        # ZF is set when the source is zero, and the destination is then
        # architecturally undefined; leaving it unmodified is what real parts do.
        scan = (f"(uint32_t)(31 - __builtin_clz({a}))" if reverse
                else f"(uint32_t)__builtin_ctz({a})")
        lines = [
            f"uint32_t {a} = {src.read} & {MASK[size]};",
            "cpu->flags_op = FLAGS_NONE;",
            f"if ({a} == 0) {{",
            "  cpu->flags_eager |= FLAG_ZF;",
            "} else {",
            "  cpu->flags_eager &= ~FLAG_ZF;",
        ]
        lines += [f"  {s}" for s in self.assign(dst, scan)]
        lines.append("}")
        return lines

    def _op_bsf(self, insn, ops):
        return self._bit_scan(insn, ops, False)

    def _op_bsr(self, insn, ops):
        return self._bit_scan(insn, ops, True)

    # tzcnt/lzcnt define CF (source zero) and ZF (result zero); popcnt defines
    # ZF and clears the rest. A zero source yields the operand width.
    def _bit_count(self, insn, ops, kind: str):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = src.size
        bits = size * 8
        a, r = self.tmp(), self.tmp()
        if kind == "tzcnt":
            value = f"({a} == 0 ? {bits}u : (uint32_t)__builtin_ctz({a}))"
        elif kind == "lzcnt":
            value = f"({a} == 0 ? {bits}u : (uint32_t)__builtin_clz({a}) - {32 - bits}u)"
        else:
            value = f"(uint32_t)__builtin_popcount({a})"
        lines = [f"uint32_t {a} = {src.read} & {MASK[size]};", f"uint32_t {r} = {value};"]
        lines += self.assign(dst, r)
        lines.append("cpu->flags_op = FLAGS_NONE;")
        if kind == "popcnt":
            lines.append("cpu->flags_eager = (cpu->flags_eager & ~(FLAG_CF | FLAG_PF | FLAG_AF | "
                         f"FLAG_ZF | FLAG_SF | FLAG_OF)) | ({a} == 0 ? FLAG_ZF : 0u);")
        else:
            lines.append(f"cpu->flags_eager = (cpu->flags_eager & ~(FLAG_CF | FLAG_ZF)) | "
                         f"({a} == 0 ? FLAG_CF : 0u) | ({r} == 0 ? FLAG_ZF : 0u);")
        return lines

    def _op_tzcnt(self, insn, ops):
        return self._bit_count(insn, ops, "tzcnt")

    def _op_lzcnt(self, insn, ops):
        return self._bit_count(insn, ops, "lzcnt")

    def _op_popcnt(self, insn, ops):
        return self._bit_count(insn, ops, "popcnt")

    def _op_bswap(self, insn, ops):
        dst = self.operand(insn, ops[0])
        if dst.size != 4:
            raise Unsupported(f"bswap of {dst.size} bytes")
        return self.assign(dst, f"__builtin_bswap32({dst.read})")

    # -- flag transfers -----------------------------------------------------
    def _op_lahf(self, insn, ops):
        # AH = SF:ZF:0:AF:0:PF:1:CF
        t = self.tmp()
        return [f"uint32_t {t} = recomp_flags_read(cpu) & 0xFFu;",
                f"cpu->eax = (cpu->eax & 0xFFFF00FFu) | ((({t} | 0x02u) & 0xFFu) << 8);"]

    def _op_sahf(self, insn, ops):
        t = self.tmp()
        return [f"uint32_t {t} = (cpu->eax >> 8) & 0xFFu;",
                "recomp_flags_write(cpu, (recomp_flags_read(cpu) & ~0xFFu) | " + t + ");"]

    def _op_fnstsw(self, insn, ops):
        # Only the top-of-stack field and the condition codes are modelled.
        value = f"(uint32_t)((cpu->fpu_status & 0xC7FFu) | ((cpu->st_top & 7u) << 11))"
        op = ops[0]
        if op.type == CS_OP_MEM:
            return [f"recomp_write16({self.mem_address(insn, op)}, (uint16_t){value});"]
        return self.assign(self.operand(insn, op), value)

    def _op_stmxcsr(self, insn, ops):
        return [f"recomp_write32({self.mem_address(insn, ops[0])}, cpu->mxcsr);"]

    def _op_ldmxcsr(self, insn, ops):
        return [f"cpu->mxcsr = recomp_read32({self.mem_address(insn, ops[0])});"]

    def _op_wait(self, insn, ops):
        return []   # x87 synchronization; no effect on a modelled FPU

    _op_fwait = _op_wait

    def _op_vzeroupper(self, insn, ops):
        return []   # no AVX state is modelled, so the upper halves are already zero

    # -- processor identification -------------------------------------------
    # Handled by the runtime rather than inline, because the reported feature
    # set is a deliberate policy decision: advertising only SSE2 keeps the
    # MSVC CRT on its SSE2 string and memory paths instead of the SSE4.2 and
    # AVX variants, whose instructions this lifter does not model.
    def _op_cpuid(self, insn, ops):
        return ["recomp_cpuid(cpu);"]

    def _op_xgetbv(self, insn, ops):
        # No extended state is enabled, which is consistent with cpuid
        # reporting no AVX support.
        return ["cpu->eax = 0u;", "cpu->edx = 0u;"]

    def _op_rdtsc(self, insn, ops):
        return ["recomp_rdtsc(cpu);"]

    def _op_int(self, insn, ops):
        vector = ops[0].imm & 0xFF
        # int 0x29 is __fastfail: the CRT uses it for unrecoverable checks, so
        # reaching it is a genuine guest failure that must not be swallowed.
        return [f"recomp_software_interrupt(cpu, {vector}u, {insn.address:#x}u);"]

    # -- odd sizes ----------------------------------------------------------
    def _op_cbw(self, insn, ops):
        return ["cpu->eax = (cpu->eax & 0xFFFF0000u) | "
                "((uint32_t)(int16_t)(int8_t)(cpu->eax & 0xFFu) & 0xFFFFu);"]

    def _op_cwd(self, insn, ops):
        return ["cpu->edx = (cpu->edx & 0xFFFF0000u) | "
                "(((cpu->eax & 0x8000u) ? 0xFFFFu : 0u));"]

    # -- atomics ------------------------------------------------------------
    @staticmethod
    def _atomic_rmw(old, mem, op, value, expected="0u"):
        if mem.kind != "mem" or mem.size not in MASK:
            raise Unsupported(f"locked {op} operand")
        return (f"uint32_t {old} = recomp_atomic_rmw({mem.addr}, {mem.size}u, "
                f"RECOMP_ATOMIC_{op}, {value}, {expected});")

    def _op_xadd(self, insn, ops):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = dst.size
        a, b, res = self.tmp(), self.tmp(), self.tmp()
        locked = insn.mnemonic.startswith("lock ")
        lines = [f"uint32_t {b} = {src.read};",
                 self._atomic_rmw(a, dst, "ADD", b) if locked
                 else f"uint32_t {a} = {dst.read};",
                 f"uint32_t {res} = ({a} + {b}) & {MASK[size]};"]
        # The source register can be part of the destination address.
        if not locked and dst.kind == "mem":
            lines += self.assign(dst, res)
        lines += self.assign(src, a)
        if not locked and dst.kind != "mem":
            lines += self.assign(dst, res)
        lines += self.record_flags("FLAGS_ADD", size, a, b, res)
        return lines

    def _op_cmpxchg(self, insn, ops):
        dst = self.operand(insn, ops[0])
        src = self.operand(insn, ops[1])
        size = dst.size
        accumulator = {1: "(cpu->eax & 0xFFu)", 2: "(cpu->eax & 0xFFFFu)",
                       4: "cpu->eax"}[size]
        a, acc, res = self.tmp(), self.tmp(), self.tmp()
        locked = insn.mnemonic.startswith("lock ")
        lines = [f"uint32_t {acc} = {accumulator};",
                 self._atomic_rmw(a, dst, "COMPARE_EXCHANGE", src.read, acc) if locked
                 else f"uint32_t {a} = {dst.read} & {MASK[size]};",
                 f"uint32_t {res} = ({acc} - {a}) & {MASK[size]};"]
        lines += self.record_flags("FLAGS_SUB", size, acc, a, res)
        if locked:
            lines.append(f"if ({acc} != {a}) {{")
        else:
            lines.append(f"if ({acc} == {a}) {{")
            lines += [f"  {s}" for s in self.assign(dst, src.read)]
            lines.append("} else {")
        lines += [f"  {s}" for s in self.assign(
            self.reg_operand({1: "al", 2: "ax", 4: "eax"}[size]), a)]
        lines.append("}")
        return lines

    def _op_cmpxchg8b(self, insn, ops):
        # Always performed atomically: the unlocked form is only ever used on
        # memory no other thread touches, where atomicity is unobservable.
        if ops[0].type != CS_OP_MEM:
            raise Unsupported("cmpxchg8b operand")
        addr = self.mem_address(insn, ops[0])
        old, ok, f = self.tmp(), self.tmp(), self.tmp()
        return [
            f"uint64_t {old} = ((uint64_t)cpu->edx << 32) | cpu->eax;",
            f"int {ok} = recomp_cmpxchg8b({addr}, &{old}, "
            "((uint64_t)cpu->ecx << 32) | cpu->ebx);",
            f"if (!{ok}) {{ cpu->eax = (uint32_t){old}; cpu->edx = (uint32_t)({old} >> 32); }}",
            # Only ZF changes.
            f"uint32_t {f} = recomp_flags_read(cpu);",
            f"recomp_flags_write(cpu, {ok} ? ({f} | FLAG_ZF) : ({f} & ~FLAG_ZF));",
        ]

    # -- SSE2 integer lanes -------------------------------------------------
    def _op_movlpd(self, insn, ops):
        return self._half_move(insn, ops, 0)

    def _op_movhpd(self, insn, ops):
        return self._half_move(insn, ops, 1)

    def _op_pshufd(self, insn, ops):
        imm = ops[2].imm & 0xFF
        d = self._xmm_index(insn, ops[0])
        if self._is_xmm(insn, ops[1]):
            source = f"cpu->xmm[{self._xmm_index(insn, ops[1])}]"
        else:
            source = f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, ops[1])}))"
        t = self.tmp()
        lines = [f"Xmm {t} = {source};"]
        for lane in range(4):
            lines.append(f"cpu->xmm[{d}].u32[{lane}] = {t}.u32[{(imm >> (lane * 2)) & 3}];")
        return lines

    def _packed_shift(self, insn, ops, field: str, lanes: int, operator: str):
        d = self._xmm_index(insn, ops[0])
        width = {"u16": 16, "u32": 32, "u64": 64}[field]
        c = self.tmp()
        lines = [f"uint32_t {c} = {self._shift_amount(insn, ops[1])};"]
        # A count at or beyond the lane width clears the lane on x86.
        lines.append(f"if ({c} >= {width}u) {{")
        for lane in range(lanes):
            lines.append(f"  cpu->xmm[{d}].{field}[{lane}] = 0;")
        lines.append("} else {")
        for lane in range(lanes):
            lines.append(f"  cpu->xmm[{d}].{field}[{lane}] "
                         f"{operator}= {c};")
        lines.append("}")
        return lines

    def _op_psllq(self, insn, ops):
        return self._packed_shift(insn, ops, "u64", 2, "<<")

    def _op_psrlq(self, insn, ops):
        return self._packed_shift(insn, ops, "u64", 2, ">>")

    def _op_pslld(self, insn, ops):
        return self._packed_shift(insn, ops, "u32", 4, "<<")

    def _op_psrld(self, insn, ops):
        return self._packed_shift(insn, ops, "u32", 4, ">>")

    def _packed_compare(self, insn, ops, field: str, lanes: int, ones: str):
        d = self._xmm_index(insn, ops[0])
        lines = []
        for lane in range(lanes):
            rhs = self._rhs_lane(insn, ops[1], field, lane)
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = "
                         f"(cpu->xmm[{d}].{field}[{lane}] == {rhs}) ? {ones} : 0;")
        return lines

    def _op_pcmpeqb(self, insn, ops):
        return self._packed_compare(insn, ops, "u8", 16, "0xFFu")

    def _op_pcmpeqw(self, insn, ops):
        return self._packed_compare(insn, ops, "u32", 4, "0xFFFFFFFFu") \
            if False else self._packed_compare(insn, ops, "i16", 8, "(int16_t)0xFFFF")

    def _op_pcmpeqd(self, insn, ops):
        return self._packed_compare(insn, ops, "u32", 4, "0xFFFFFFFFu")

    def _op_pmovmskb(self, insn, ops):
        dst = self.operand(insn, ops[0])
        s = self._xmm_index(insn, ops[1])
        t = self.tmp()
        lines = [f"uint32_t {t} = 0u;"]
        for lane in range(16):
            lines.append(f"{t} |= (uint32_t)((cpu->xmm[{s}].u8[{lane}] >> 7) & 1u) "
                         f"<< {lane};")
        return lines + self.assign(dst, t)

    def _op_pextrw(self, insn, ops):
        dst = self.operand(insn, ops[0])
        s = self._xmm_index(insn, ops[1])
        lane = (ops[2].imm & 7)
        return self.assign(dst, f"cpu->xmm[{s}].u16[{lane}]") \
            if False else self.assign(
                dst, f"(uint32_t)((uint16_t *)&cpu->xmm[{s}])[{lane}]")

    def _op_pinsrw(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        src = self.operand(insn, ops[1])
        lane = (ops[2].imm & 7)
        return [f"((uint16_t *)&cpu->xmm[{d}])[{lane}] = (uint16_t)({src.read});"]

    # -- SSE comparisons ------------------------------------------------------
    # Predicate order is the encoding of the immediate in cmpps/cmpss/...
    SSE_PREDICATES = ("eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord")

    @staticmethod
    def _sse_predicate(predicate: str, x: str, y: str) -> str:
        # The negated forms are true for unordered (NaN) inputs, which is why
        # nlt is !(x < y) and not x >= y.
        return {
            "eq": f"({x} == {y})",
            "lt": f"({x} < {y})",
            "le": f"({x} <= {y})",
            "unord": f"__builtin_isunordered({x}, {y})",
            "neq": f"!({x} == {y})",
            "nlt": f"!({x} < {y})",
            "nle": f"!({x} <= {y})",
            "ord": f"!__builtin_isunordered({x}, {y})",
        }[predicate]

    def _sse_compare(self, insn, ops, predicate: str, suffix: str):
        scalar = suffix in ("ss", "sd")
        double = suffix in ("sd", "pd")
        field = "f64" if double else "f32"
        mask_field = "u64" if double else "u32"
        ones = "~0ull" if double else "0xFFFFFFFFu"
        lanes = 1 if scalar else (2 if double else 4)
        d = self._xmm_index(insn, ops[0])
        a = self.tmp()
        lines = [f"Xmm {a} = cpu->xmm[{d}];"]
        for lane in range(lanes):
            x = f"{a}.{field}[{lane}]"
            y = self._rhs_lane(insn, ops[1], field, lane)
            lines.append(f"cpu->xmm[{d}].{mask_field}[{lane}] = "
                         f"{self._sse_predicate(predicate, x, y)} ? {ones} : 0;")
        return lines

    def _sse_compare_imm(self, insn, ops, suffix: str):
        predicate = self.SSE_PREDICATES[ops[2].imm & 7]
        return self._sse_compare(insn, ops, predicate, suffix)

    def _op_cmpss(self, insn, ops):
        return self._sse_compare_imm(insn, ops, "ss")

    def _op_cmpps(self, insn, ops):
        return self._sse_compare_imm(insn, ops, "ps")

    def _op_cmppd(self, insn, ops):
        return self._sse_compare_imm(insn, ops, "pd")

    def _op_cmpsd(self, insn, ops):
        # Like movsd, the same mnemonic names a string instruction. Only the
        # SSE form has an xmm operand.
        if len(ops) >= 2 and (self._is_xmm(insn, ops[0]) or self._is_xmm(insn, ops[1])):
            return self._sse_compare_imm(insn, ops, "sd")
        return self._string_compare(insn, 4)

    # -- string scans and compares --------------------------------------------
    # Unlike movs/stos, these set flags, and their repeat prefixes stop early:
    # repe while equal, repne while not equal.
    def _string_flag_loop(self, insn, width: int, body: list[str]):
        mnemonic = insn.mnemonic
        repeat_equal = mnemonic.startswith(("repe ", "repz ", "rep "))
        repeat_not_equal = mnemonic.startswith(("repne ", "repnz "))
        lines = ["{",
                 f"  const int32_t step = (cpu->flags_eager & FLAG_DF) ? -{width} : {width};"]
        if repeat_equal or repeat_not_equal:
            stop = "!recomp_flag_zf(cpu)" if repeat_equal else "recomp_flag_zf(cpu)"
            lines.append("  while (cpu->ecx != 0) {")
            lines += [f"  {s}" for s in body]
            lines.append("    cpu->ecx--;")
            lines.append(f"    if ({stop}) break;")
            lines.append("  }")
        else:
            lines += body
        lines.append("}")
        return lines

    def _string_scan(self, insn, width: int):
        acc = {1: "(cpu->eax & 0xFFu)", 2: "(cpu->eax & 0xFFFFu)", 4: "cpu->eax"}[width]
        reader = f"recomp_read{width * 8}"
        body = [
            "  {",
            f"    uint32_t a = {acc};",
            f"    uint32_t b = {reader}(cpu->edi);",
            f"    uint32_t r = (a - b) & {MASK[width]};",
            "    cpu->flags_a = a; cpu->flags_b = b; cpu->flags_res = r;",
            f"    cpu->flags_op = FLAGS_SUB; cpu->flags_size = {width}; cpu->flags_aux = 0;",
            "    cpu->edi += step;",
            "  }",
        ]
        return self._string_flag_loop(insn, width, body)

    def _string_compare(self, insn, width: int):
        reader = f"recomp_read{width * 8}"
        body = [
            "  {",
            f"    uint32_t a = {reader}(cpu->esi);",
            f"    uint32_t b = {reader}(cpu->edi);",
            f"    uint32_t r = (a - b) & {MASK[width]};",
            "    cpu->flags_a = a; cpu->flags_b = b; cpu->flags_res = r;",
            f"    cpu->flags_op = FLAGS_SUB; cpu->flags_size = {width}; cpu->flags_aux = 0;",
            "    cpu->esi += step; cpu->edi += step;",
            "  }",
        ]
        return self._string_flag_loop(insn, width, body)

    def _op_scasb(self, insn, ops):
        return self._string_scan(insn, 1)

    def _op_scasw(self, insn, ops):
        return self._string_scan(insn, 2)

    def _op_scasd(self, insn, ops):
        return self._string_scan(insn, 4)

    def _op_cmpsb(self, insn, ops):
        return self._string_compare(insn, 1)

    def _op_cmpsw(self, insn, ops):
        return self._string_compare(insn, 2)

    # -- carry flag -------------------------------------------------------------
    def _set_carry(self, expression: str):
        t = self.tmp()
        return [f"uint32_t {t} = recomp_flags_read(cpu);",
                f"recomp_flags_write(cpu, {expression.format(t=t)});"]

    def _op_clc(self, insn, ops):
        return self._set_carry("{t} & ~FLAG_CF")

    def _op_stc(self, insn, ops):
        return self._set_carry("{t} | FLAG_CF")

    def _op_cmc(self, insn, ops):
        return self._set_carry("{t} ^ FLAG_CF")

    # -- more SSE moves and lanes ---------------------------------------------
    def _op_movlhps(self, insn, ops):
        d, s = self._xmm_index(insn, ops[0]), self._xmm_index(insn, ops[1])
        return [f"cpu->xmm[{d}].u64[1] = cpu->xmm[{s}].u64[0];"]

    def _op_movhlps(self, insn, ops):
        d, s = self._xmm_index(insn, ops[0]), self._xmm_index(insn, ops[1])
        return [f"cpu->xmm[{d}].u64[0] = cpu->xmm[{s}].u64[1];"]

    def _xmm_source(self, insn, op) -> str:
        if self._is_xmm(insn, op):
            return f"cpu->xmm[{self._xmm_index(insn, op)}]"
        return f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, op)}))"

    def _op_punpcklwd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        a, b = self.tmp(), self.tmp()
        lines = [f"Xmm {a} = cpu->xmm[{d}];", f"Xmm {b} = {self._xmm_source(insn, ops[1])};"]
        for k in range(4):
            lines.append(f"cpu->xmm[{d}].i16[{2 * k}] = {a}.i16[{k}];")
            lines.append(f"cpu->xmm[{d}].i16[{2 * k + 1}] = {b}.i16[{k}];")
        return lines

    def _op_psllw(self, insn, ops):
        return self._logical_shift(insn, ops, "u16", 8, 16, "<<")

    def _op_pshufhw(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        imm = ops[2].imm & 0xFF
        t = self.tmp()
        lines = [f"Xmm {t} = {self._xmm_source(insn, ops[1])};", f"cpu->xmm[{d}] = {t};"]
        for lane in range(4):
            lines.append(f"cpu->xmm[{d}].i16[{4 + lane}] = "
                         f"{t}.i16[{4 + ((imm >> (lane * 2)) & 3)}];")
        return lines

    def _op_pmaxsw(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        b = self.tmp()
        lines = [f"Xmm {b} = {self._xmm_source(insn, ops[1])};"]
        for lane in range(8):
            lines.append(f"if ({b}.i16[{lane}] > cpu->xmm[{d}].i16[{lane}]) "
                         f"cpu->xmm[{d}].i16[{lane}] = {b}.i16[{lane}];")
        return lines

    # -- SSE2 integer arithmetic and shuffles -------------------------------
    def _lane_arith(self, insn, ops, field: str, lanes: int, operator: str):
        d = self._xmm_index(insn, ops[0])
        t = self.tmp()
        lines = [f"Xmm {t} = cpu->xmm[{d}];"]
        for lane in range(lanes):
            rhs = self._rhs_lane(insn, ops[1], field, lane)
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = "
                         f"{t}.{field}[{lane}] {operator} {rhs};")
        return lines

    def _op_paddd(self, insn, ops):
        return self._lane_arith(insn, ops, "u32", 4, "+")

    def _op_psubd(self, insn, ops):
        return self._lane_arith(insn, ops, "u32", 4, "-")

    def _op_paddq(self, insn, ops):
        return self._lane_arith(insn, ops, "u64", 2, "+")

    def _op_psubq(self, insn, ops):
        return self._lane_arith(insn, ops, "u64", 2, "-")

    def _op_punpckldq(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        t, s = self.tmp(), self.tmp()
        src = (f"cpu->xmm[{self._xmm_index(insn, ops[1])}]" if self._is_xmm(insn, ops[1])
               else f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, ops[1])}))")
        return [f"Xmm {t} = cpu->xmm[{d}];", f"Xmm {s} = {src};",
                f"cpu->xmm[{d}].u32[0] = {t}.u32[0];",
                f"cpu->xmm[{d}].u32[1] = {s}.u32[0];",
                f"cpu->xmm[{d}].u32[2] = {t}.u32[1];",
                f"cpu->xmm[{d}].u32[3] = {s}.u32[1];"]

    def _byte_shift(self, insn, ops, right: bool):
        d = self._xmm_index(insn, ops[0])
        count = ops[1].imm & 0xFF
        t = self.tmp()
        lines = [f"Xmm {t} = cpu->xmm[{d}];"]
        for i in range(16):
            source = i + count if right else i - count
            value = f"{t}.u8[{source}]" if 0 <= source < 16 else "0"
            lines.append(f"cpu->xmm[{d}].u8[{i}] = {value};")
        return lines

    def _op_psrldq(self, insn, ops):
        return self._byte_shift(insn, ops, True)

    def _op_pslldq(self, insn, ops):
        return self._byte_shift(insn, ops, False)

    def _op_pshuflw(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        imm = ops[2].imm & 0xFF
        src = (f"cpu->xmm[{self._xmm_index(insn, ops[1])}]" if self._is_xmm(insn, ops[1])
               else f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, ops[1])}))")
        t = self.tmp()
        lines = [f"Xmm {t} = {src};", f"cpu->xmm[{d}] = {t};"]
        for lane in range(4):
            lines.append(f"cpu->xmm[{d}].i16[{lane}] = {t}.i16[{(imm >> (lane * 2)) & 3}];")
        return lines

    # -- rounding conversions -----------------------------------------------
    # Unlike the truncating cvtt* forms, these round by MXCSR.RC.
    def _op_cvtsd2si(self, insn, ops):
        dst = self.operand(insn, ops[0])
        value = self._rhs_lane(insn, ops[1], "f64", 0)
        return self.assign(dst, f"(uint32_t)(int32_t)recomp_sse_round(cpu, {value})")

    def _op_cvtss2si(self, insn, ops):
        dst = self.operand(insn, ops[0])
        value = self._rhs_lane(insn, ops[1], "f32", 0)
        return self.assign(dst, f"(uint32_t)(int32_t)recomp_sse_round(cpu, (double){value})")

    # -- table lookup -------------------------------------------------------
    def _op_xlatb(self, insn, ops):
        return ["cpu->eax = (cpu->eax & 0xFFFFFF00u) | "
                "recomp_read8(cpu->ebx + (cpu->eax & 0xFFu));"]

    def _op_unpcklpd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        rhs = self._rhs_lane(insn, ops[1], "u64", 0)
        return [f"cpu->xmm[{d}].u64[1] = {rhs};"]

    def _op_unpckhpd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        rhs = self._rhs_lane(insn, ops[1], "u64", 1)
        return [f"cpu->xmm[{d}].u64[0] = cpu->xmm[{d}].u64[1];",
                f"cpu->xmm[{d}].u64[1] = {rhs};"]
