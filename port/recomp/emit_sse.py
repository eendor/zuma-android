"""SSE, x87 and string-instruction translation, mixed into the Emitter.

This build is MSVC /arch:SSE2 output: 37k of the 1.07M instructions are SSE
and only 1,388 are x87, so scalar float movement and arithmetic dominate.
"""
from __future__ import annotations

from capstone import CS_OP_IMM, CS_OP_MEM, CS_OP_REG

from lift import MASK, Operand, Unsupported


class SseMixin:
    # -- helpers ------------------------------------------------------------
    def _xmm_index(self, insn, op) -> int:
        o = self.operand(insn, op)
        if o.kind != "xmm":
            raise Unsupported("expected an xmm register operand")
        return o.index

    def _is_xmm(self, insn, op) -> bool:
        return op.type == CS_OP_REG and insn.reg_name(op.reg).lower().startswith("xmm")

    # -- scalar moves -------------------------------------------------------
    def _scalar_move(self, insn, ops, field: str, width: int):
        """movss/movsd: 32- or 64-bit scalar, zero-extending on a load."""
        dst, src = ops[0], ops[1]
        reader = f"recomp_read{width * 8}"
        writer = f"recomp_write{width * 8}"
        lane = "u32" if width == 4 else "u64"

        if self._is_xmm(insn, dst) and self._is_xmm(insn, src):
            d, s = self._xmm_index(insn, dst), self._xmm_index(insn, src)
            # Register form merges: only the low lane is written.
            return [f"cpu->xmm[{d}].{lane}[0] = cpu->xmm[{s}].{lane}[0];"]
        if self._is_xmm(insn, dst):
            d = self._xmm_index(insn, dst)
            addr = self.mem_address(insn, src)
            # Load form zeroes the rest of the register.
            return [f"cpu->xmm[{d}].u64[0] = 0; cpu->xmm[{d}].u64[1] = 0;",
                    f"cpu->xmm[{d}].{lane}[0] = {reader}({addr});"]
        if self._is_xmm(insn, src):
            s = self._xmm_index(insn, src)
            addr = self.mem_address(insn, dst)
            return [f"{writer}({addr}, cpu->xmm[{s}].{lane}[0]);"]
        raise Unsupported(f"{insn.mnemonic} form")

    def _op_movss(self, insn, ops):
        return self._scalar_move(insn, ops, "f32", 4)

    def _op_movsd(self, insn, ops):
        # Two unrelated instructions share this mnemonic. The SSE form always
        # names an xmm register; the string form names none (capstone may still
        # list its implicit [esi]/[edi] memory operands).
        if len(ops) >= 2 and (self._is_xmm(insn, ops[0]) or self._is_xmm(insn, ops[1])):
            return self._scalar_move(insn, ops, "f64", 8)
        return self._string_move(insn, 4)

    # -- 128-bit moves ------------------------------------------------------
    def _vector_move(self, insn, ops):
        dst, src = ops[0], ops[1]
        if self._is_xmm(insn, dst) and self._is_xmm(insn, src):
            return [f"cpu->xmm[{self._xmm_index(insn, dst)}] = "
                    f"cpu->xmm[{self._xmm_index(insn, src)}];"]
        if self._is_xmm(insn, dst):
            addr = self.mem_address(insn, src)
            return [f"cpu->xmm[{self._xmm_index(insn, dst)}] = "
                    f"*(const Xmm *)recomp_ptr({addr});"]
        if self._is_xmm(insn, src):
            addr = self.mem_address(insn, dst)
            return [f"*(Xmm *)recomp_ptr({addr}) = "
                    f"cpu->xmm[{self._xmm_index(insn, src)}];"]
        raise Unsupported(f"{insn.mnemonic} form")

    _op_movaps = _vector_move
    _op_movups = _vector_move
    _op_movapd = _vector_move
    _op_movupd = _vector_move
    _op_movdqa = _vector_move
    _op_movdqu = _vector_move

    def _op_movlps(self, insn, ops):
        return self._half_move(insn, ops, 0)

    def _op_movhps(self, insn, ops):
        return self._half_move(insn, ops, 1)

    def _half_move(self, insn, ops, half: int):
        dst, src = ops[0], ops[1]
        if self._is_xmm(insn, dst):
            addr = self.mem_address(insn, src)
            return [f"cpu->xmm[{self._xmm_index(insn, dst)}].u64[{half}] = "
                    f"recomp_read64({addr});"]
        addr = self.mem_address(insn, dst)
        return [f"recomp_write64({addr}, "
                f"cpu->xmm[{self._xmm_index(insn, src)}].u64[{half}]);"]

    def _op_movd(self, insn, ops):
        dst, src = ops[0], ops[1]
        if self._is_xmm(insn, dst):
            d = self._xmm_index(insn, dst)
            value = self.operand(insn, src).read
            return [f"cpu->xmm[{d}].u64[0] = 0; cpu->xmm[{d}].u64[1] = 0;",
                    f"cpu->xmm[{d}].u32[0] = {value};"]
        s = self._xmm_index(insn, src)
        return self.assign(self.operand(insn, dst), f"cpu->xmm[{s}].u32[0]")

    def _op_movq(self, insn, ops):
        dst, src = ops[0], ops[1]
        if self._is_xmm(insn, dst) and self._is_xmm(insn, src):
            d, s = self._xmm_index(insn, dst), self._xmm_index(insn, src)
            return [f"cpu->xmm[{d}].u64[0] = cpu->xmm[{s}].u64[0];",
                    f"cpu->xmm[{d}].u64[1] = 0;"]
        if self._is_xmm(insn, dst):
            d = self._xmm_index(insn, dst)
            addr = self.mem_address(insn, src)
            return [f"cpu->xmm[{d}].u64[0] = recomp_read64({addr});",
                    f"cpu->xmm[{d}].u64[1] = 0;"]
        addr = self.mem_address(insn, dst)
        return [f"recomp_write64({addr}, cpu->xmm[{self._xmm_index(insn, src)}].u64[0]);"]

    # -- bitwise ------------------------------------------------------------
    def _bitwise(self, insn, ops, operator: str):
        d = self._xmm_index(insn, ops[0])
        if self._is_xmm(insn, ops[1]):
            rhs = f"cpu->xmm[{self._xmm_index(insn, ops[1])}]"
        else:
            rhs = f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, ops[1])}))"
        t = self.tmp()
        return [f"Xmm {t} = {rhs};",
                f"cpu->xmm[{d}].u64[0] {operator}= {t}.u64[0];",
                f"cpu->xmm[{d}].u64[1] {operator}= {t}.u64[1];"]

    def _op_xorps(self, insn, ops):
        return self._bitwise(insn, ops, "^")

    _op_xorpd = _op_xorps
    _op_pxor = _op_xorps

    def _op_andps(self, insn, ops):
        return self._bitwise(insn, ops, "&")

    _op_andpd = _op_andps
    _op_pand = _op_andps

    def _op_orps(self, insn, ops):
        return self._bitwise(insn, ops, "|")

    _op_orpd = _op_orps
    _op_por = _op_orps

    def _op_andnps(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        if self._is_xmm(insn, ops[1]):
            rhs = f"cpu->xmm[{self._xmm_index(insn, ops[1])}]"
        else:
            rhs = f"(*(const Xmm *)recomp_ptr({self.mem_address(insn, ops[1])}))"
        t = self.tmp()
        return [f"Xmm {t} = {rhs};",
                f"cpu->xmm[{d}].u64[0] = ~cpu->xmm[{d}].u64[0] & {t}.u64[0];",
                f"cpu->xmm[{d}].u64[1] = ~cpu->xmm[{d}].u64[1] & {t}.u64[1];"]

    _op_andnpd = _op_andnps
    _op_pandn = _op_andnps

    # -- arithmetic ---------------------------------------------------------
    def _rhs_lane(self, insn, op, field: str, lane: int) -> str:
        if self._is_xmm(insn, op):
            return f"cpu->xmm[{self._xmm_index(insn, op)}].{field}[{lane}]"
        addr = self.mem_address(insn, op)
        return f"((const Xmm *)recomp_ptr({addr}))->{field}[{lane}]"

    def _sse_scalar(self, insn, ops, field: str, _lanes: int, operator: str):
        d = self._xmm_index(insn, ops[0])
        rhs = self._rhs_lane(insn, ops[1], field, 0)
        return [f"cpu->xmm[{d}].{field}[0] = "
                f"cpu->xmm[{d}].{field}[0] {operator} {rhs};"]

    def _sse_packed(self, insn, ops, field: str, lanes: int, operator: str):
        d = self._xmm_index(insn, ops[0])
        t = self.tmp()
        lines = [f"Xmm {t} = cpu->xmm[{d}];"]
        for lane in range(lanes):
            rhs = self._rhs_lane(insn, ops[1], field, lane)
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = "
                         f"{t}.{field}[{lane}] {operator} {rhs};")
        return lines

    def _op_sqrtss(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        return [f"cpu->xmm[{d}].f32[0] = __builtin_sqrtf({self._rhs_lane(insn, ops[1], 'f32', 0)});"]

    def _op_sqrtsd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        return [f"cpu->xmm[{d}].f64[0] = __builtin_sqrt({self._rhs_lane(insn, ops[1], 'f64', 0)});"]

    def _op_minss(self, insn, ops):
        return self._minmax(insn, ops, "f32", "<")

    def _op_maxss(self, insn, ops):
        return self._minmax(insn, ops, "f32", ">")

    def _op_minsd(self, insn, ops):
        return self._minmax(insn, ops, "f64", "<")

    def _op_maxsd(self, insn, ops):
        return self._minmax(insn, ops, "f64", ">")

    def _minmax(self, insn, ops, field: str, operator: str):
        d = self._xmm_index(insn, ops[0])
        rhs = self._rhs_lane(insn, ops[1], field, 0)
        t = self.tmp()
        # x86 MINSS/MAXSS return the second operand when either input is NaN.
        return [f"{'float' if field == 'f32' else 'double'} {t} = {rhs};",
                f"cpu->xmm[{d}].{field}[0] = "
                f"(cpu->xmm[{d}].{field}[0] {operator} {t}) ? cpu->xmm[{d}].{field}[0] : {t};"]

    # -- conversions --------------------------------------------------------
    def _op_cvtsi2ss(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        src = self.operand(insn, ops[1])
        return [f"cpu->xmm[{d}].f32[0] = (float)(int32_t)({src.read});"]

    def _op_cvtsi2sd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        src = self.operand(insn, ops[1])
        return [f"cpu->xmm[{d}].f64[0] = (double)(int32_t)({src.read});"]

    def _op_cvttss2si(self, insn, ops):
        dst = self.operand(insn, ops[0])
        return self.assign(dst, f"recomp_trunc_i32({self._rhs_lane(insn, ops[1], 'f32', 0)})")

    def _op_cvttsd2si(self, insn, ops):
        dst = self.operand(insn, ops[0])
        return self.assign(dst, f"recomp_trunc_i32({self._rhs_lane(insn, ops[1], 'f64', 0)})")

    def _op_cvtss2sd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        return [f"cpu->xmm[{d}].f64[0] = (double)({self._rhs_lane(insn, ops[1], 'f32', 0)});"]

    def _op_cvtsd2ss(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        return [f"cpu->xmm[{d}].f32[0] = (float)({self._rhs_lane(insn, ops[1], 'f64', 0)});"]

    def _packed_convert(self, insn, ops, src_field: str, dst_field: str,
                        lanes: int, cast: str):
        d = self._xmm_index(insn, ops[0])
        t = self.tmp()
        lines = [f"Xmm {t};"]
        for lane in range(lanes):
            rhs = self._rhs_lane(insn, ops[1], src_field, lane)
            lines.append(f"{t}.{dst_field}[{lane}] = ({cast})({rhs});")
        # Lanes the conversion does not produce are zeroed, matching the
        # narrowing forms (cvtpd2ps writes two floats and clears the top half).
        lines.append(f"cpu->xmm[{d}] = {t};")
        for lane in range(lanes, 4 if dst_field == "f32" else 2):
            lines.append(f"cpu->xmm[{d}].{dst_field}[{lane}] = 0;")
        return lines

    def _op_cvtpd2ps(self, insn, ops):
        return self._packed_convert(insn, ops, "f64", "f32", 2, "float")

    def _op_cvtps2pd(self, insn, ops):
        return self._packed_convert(insn, ops, "f32", "f64", 2, "double")

    def _op_cvtdq2ps(self, insn, ops):
        return self._packed_convert(insn, ops, "i32", "f32", 4, "float")

    def _op_cvtdq2pd(self, insn, ops):
        return self._packed_convert(insn, ops, "i32", "f64", 2, "double")

    def _op_cvttps2dq(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        t = self.tmp()
        lines = [f"Xmm {t};"]
        for lane in range(4):
            rhs = self._rhs_lane(insn, ops[1], "f32", lane)
            lines.append(f"{t}.u32[{lane}] = recomp_trunc_i32({rhs});")
        return lines + [f"cpu->xmm[{d}] = {t};"]

    # -- compares -----------------------------------------------------------
    def _compare(self, insn, ops, field: str):
        """COMISS/UCOMISS write CF/ZF/PF directly; unordered sets all three."""
        a = f"cpu->xmm[{self._xmm_index(insn, ops[0])}].{field}[0]"
        b = self._rhs_lane(insn, ops[1], field, 0)
        ta, tb = self.tmp(), self.tmp()
        ctype = "float" if field == "f32" else "double"
        return [
            f"{ctype} {ta} = {a}, {tb} = {b};",
            "cpu->flags_op = FLAGS_NONE;",
            "cpu->flags_eager &= ~(FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF);",
            f"if (__builtin_isunordered({ta}, {tb})) {{",
            "  cpu->flags_eager |= FLAG_CF | FLAG_PF | FLAG_ZF;",
            f"}} else if ({ta} < {tb}) {{",
            "  cpu->flags_eager |= FLAG_CF;",
            f"}} else if ({ta} == {tb}) {{",
            "  cpu->flags_eager |= FLAG_ZF;",
            "}",
        ]

    def _op_comiss(self, insn, ops):
        return self._compare(insn, ops, "f32")

    _op_ucomiss = _op_comiss

    def _op_comisd(self, insn, ops):
        return self._compare(insn, ops, "f64")

    _op_ucomisd = _op_comisd

    def _op_shufps(self, insn, ops):
        # The low two lanes select from the destination, the high two from the
        # source; both are snapshotted because the source may be the same
        # register or a 128-bit memory operand.
        d = self._xmm_index(insn, ops[0])
        imm = ops[2].imm & 0xFF
        t, s = self.tmp(), self.tmp()
        lines = [f"Xmm {t} = cpu->xmm[{d}];", f"Xmm {s} = {self._xmm_source(insn, ops[1])};"]
        for lane in range(4):
            sel = (imm >> (lane * 2)) & 3
            source = t if lane < 2 else s
            lines.append(f"cpu->xmm[{d}].u32[{lane}] = {source}.u32[{sel}];")
        return lines

    def _op_shufpd(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        imm = ops[2].imm & 3
        t, u = self.tmp(), self.tmp()
        return [f"Xmm {t} = cpu->xmm[{d}];",
                f"Xmm {u} = {self._xmm_source(insn, ops[1])};",
                f"cpu->xmm[{d}].u64[0] = {t}.u64[{imm & 1}];",
                f"cpu->xmm[{d}].u64[1] = {u}.u64[{(imm >> 1) & 1}];"]

    def _op_unpcklps(self, insn, ops):
        d = self._xmm_index(insn, ops[0])
        t, s = self.tmp(), self.tmp()
        return [f"Xmm {t} = cpu->xmm[{d}];",
                f"Xmm {s} = {self._xmm_source(insn, ops[1])};",
                f"cpu->xmm[{d}].u32[0] = {t}.u32[0];",
                f"cpu->xmm[{d}].u32[1] = {s}.u32[0];",
                f"cpu->xmm[{d}].u32[2] = {t}.u32[1];",
                f"cpu->xmm[{d}].u32[3] = {s}.u32[1];"]

    # -- string operations --------------------------------------------------
    def _string_move(self, insn, width: int):
        """MOVS with an optional REP prefix, honouring the direction flag."""
        body = [
            f"  recomp_write{width * 8}(cpu->edi, recomp_read{width * 8}(cpu->esi));",
            f"  cpu->esi += step; cpu->edi += step;",
        ]
        return self._string_loop(insn, width, body)

    def _string_store(self, insn, width: int):
        lane = {1: "& 0xFFu", 2: "& 0xFFFFu", 4: ""}[width]
        body = [
            f"  recomp_write{width * 8}(cpu->edi, cpu->eax {lane});",
            "  cpu->edi += step;",
        ]
        return self._string_loop(insn, width, body)

    def _string_loop(self, insn, width: int, body: list[str]):
        repeated = "rep" in insn.mnemonic or (insn.prefix and insn.prefix[0] in (0xF2, 0xF3))
        lines = [
            "{",
            f"  const int32_t step = (cpu->flags_eager & FLAG_DF) ? -{width} : {width};",
        ]
        if repeated:
            lines.append("  while (cpu->ecx != 0) {")
            lines += [f"  {s}" for s in body]
            lines.append("    cpu->ecx--;")
            lines.append("  }")
        else:
            lines += body
        lines.append("}")
        return lines

    def _string_load(self, insn, width: int):
        """LODS: load the accumulator from [esi]; partial widths keep the rest
        of eax."""
        load = {
            1: "cpu->eax = (cpu->eax & 0xFFFFFF00u) | recomp_read8(cpu->esi);",
            2: "cpu->eax = (cpu->eax & 0xFFFF0000u) | recomp_read16(cpu->esi);",
            4: "cpu->eax = recomp_read32(cpu->esi);",
        }[width]
        return self._string_loop(insn, width, [f"  {load}", "  cpu->esi += step;"])

    def _op_lodsb(self, insn, ops):
        return self._string_load(insn, 1)

    def _op_lodsw(self, insn, ops):
        return self._string_load(insn, 2)

    def _op_lodsd(self, insn, ops):
        return self._string_load(insn, 4)

    def _op_movsb(self, insn, ops):
        return self._string_move(insn, 1)

    def _op_movsw(self, insn, ops):
        return self._string_move(insn, 2)

    def _op_movsq(self, insn, ops):
        raise Unsupported("movsq in 32-bit code")

    def _op_stosb(self, insn, ops):
        return self._string_store(insn, 1)

    def _op_stosw(self, insn, ops):
        return self._string_store(insn, 2)

    def _op_stosd(self, insn, ops):
        return self._string_store(insn, 4)

    # -- x87 ----------------------------------------------------------------
    # The stack is modelled as st[] with st_top as the index of ST(0).
    def _st(self, offset: str | int = 0) -> str:
        return f"cpu->st[(cpu->st_top + {offset}) & 7]"

    def _op_fld(self, insn, ops):
        op = ops[0]
        if op.type == CS_OP_MEM:
            size = op.size
            if size == 4:
                value = f"(double)recomp_read_f32({self.mem_address(insn, op)})"
            elif size == 8:
                value = f"recomp_read_f64({self.mem_address(insn, op)})"
            else:
                raise Unsupported(f"fld of {size} bytes")
        else:
            value = self._st(self.operand(insn, op).read if False else self._st_index(insn, op))
        return ["cpu->st_top = (cpu->st_top - 1) & 7;", f"{self._st(0)} = {value};"]

    @staticmethod
    def _st_index(insn, op) -> int:
        name = insn.reg_name(op.reg).lower()
        if name == "st(0)" or name == "st0":
            return 0
        if name.startswith("st(") and name.endswith(")"):
            return int(name[3:-1])
        raise Unsupported(f"x87 register {name}")

    def _op_fstp(self, insn, ops):
        op = ops[0]
        lines = []
        if op.type == CS_OP_MEM:
            size = op.size
            addr = self.mem_address(insn, op)
            if size == 4:
                lines.append(f"recomp_write_f32({addr}, (float){self._st(0)});")
            elif size == 8:
                lines.append(f"recomp_write_f64({addr}, {self._st(0)});")
            else:
                raise Unsupported(f"fstp of {size} bytes")
        else:
            lines.append(f"{self._st(self._st_index(insn, op))} = {self._st(0)};")
        lines.append("cpu->st_top = (cpu->st_top + 1) & 7;")
        return lines

    def _op_fst(self, insn, ops):
        op = ops[0]
        if op.type != CS_OP_MEM:
            return [f"{self._st(self._st_index(insn, op))} = {self._st(0)};"]
        addr = self.mem_address(insn, op)
        if op.size == 4:
            return [f"recomp_write_f32({addr}, (float){self._st(0)});"]
        if op.size == 8:
            return [f"recomp_write_f64({addr}, {self._st(0)});"]
        raise Unsupported(f"fst of {op.size} bytes")

    def _op_fild(self, insn, ops):
        op = ops[0]
        addr = self.mem_address(insn, op)
        reader = {2: "(double)(int16_t)recomp_read16", 4: "(double)(int32_t)recomp_read32",
                  8: "(double)(int64_t)recomp_read64"}.get(op.size)
        if reader is None:
            raise Unsupported(f"fild of {op.size} bytes")
        return ["cpu->st_top = (cpu->st_top - 1) & 7;",
                f"{self._st(0)} = {reader}({addr});"]

    def _op_fistp(self, insn, ops):
        op = ops[0]
        addr = self.mem_address(insn, op)
        writer = {2: ("recomp_write16", "int16_t"), 4: ("recomp_write32", "int32_t"),
                  8: ("recomp_write64", "int64_t")}.get(op.size)
        if writer is None:
            raise Unsupported(f"fistp of {op.size} bytes")
        fn, ctype = writer
        return [f"{fn}({addr}, (uint{op.size * 8}_t)({ctype})recomp_f2i({self._st(0)}, cpu));",
                "cpu->st_top = (cpu->st_top + 1) & 7;"]

    def _fpu_arith(self, insn, ops, operator: str, pop: bool, reverse: bool = False):
        if not ops:
            # Implicit pop form: ST(1) op ST(0), then advance TOP.
            dest, src = self._st(1), self._st(0)
        elif ops[0].type == CS_OP_MEM:
            addr = self.mem_address(insn, ops[0])
            reader = "recomp_read_f32" if ops[0].size == 4 else "recomp_read_f64"
            dest, src = self._st(0), f"(double){reader}({addr})"
        elif len(ops) == 2:
            dest = self._st(self._st_index(insn, ops[0]))
            src = self._st(self._st_index(insn, ops[1]))
        else:
            # Capstone omits ST(0) for these encodings. It's the source for
            # popping forms, and the destination for non-popping forms.
            other, top = self._st(self._st_index(insn, ops[0])), self._st(0)
            dest, src = (other, top) if pop else (top, other)
        a, b = (src, dest) if reverse else (dest, src)
        lines = [f"{dest} = {a} {operator} {b};"]
        if pop:
            lines.append("cpu->st_top = (cpu->st_top + 1) & 7;")
        return lines

    def _op_fadd(self, insn, ops):
        return self._fpu_arith(insn, ops, "+", False)

    def _op_faddp(self, insn, ops):
        return self._fpu_arith(insn, ops, "+", True)

    def _op_fsub(self, insn, ops):
        return self._fpu_arith(insn, ops, "-", False)

    def _op_fsubp(self, insn, ops):
        return self._fpu_arith(insn, ops, "-", True)

    def _op_fsubr(self, insn, ops):
        return self._fpu_arith(insn, ops, "-", False, reverse=True)

    def _op_fsubrp(self, insn, ops):
        return self._fpu_arith(insn, ops, "-", True, reverse=True)

    def _op_fmul(self, insn, ops):
        return self._fpu_arith(insn, ops, "*", False)

    def _op_fmulp(self, insn, ops):
        return self._fpu_arith(insn, ops, "*", True)

    def _op_fdiv(self, insn, ops):
        return self._fpu_arith(insn, ops, "/", False)

    def _op_fdivp(self, insn, ops):
        return self._fpu_arith(insn, ops, "/", True)

    def _op_fdivr(self, insn, ops):
        return self._fpu_arith(insn, ops, "/", False, reverse=True)

    def _op_fdivrp(self, insn, ops):
        return self._fpu_arith(insn, ops, "/", True, reverse=True)

    def _op_fchs(self, insn, ops):
        return [f"{self._st(0)} = -{self._st(0)};"]

    def _op_fabs(self, insn, ops):
        return [f"{self._st(0)} = __builtin_fabs({self._st(0)});"]

    def _op_fsqrt(self, insn, ops):
        return [f"{self._st(0)} = __builtin_sqrt({self._st(0)});"]

    def _op_fld1(self, insn, ops):
        return ["cpu->st_top = (cpu->st_top - 1) & 7;", f"{self._st(0)} = 1.0;"]

    def _op_fldz(self, insn, ops):
        return ["cpu->st_top = (cpu->st_top - 1) & 7;", f"{self._st(0)} = 0.0;"]

    def _op_fxch(self, insn, ops):
        # Capstone reports "fxch st(i)" as two operands, st(0) and st(i).
        index = self._st_index(insn, ops[-1]) if ops else 1
        t = self.tmp()
        return [f"double {t} = {self._st(0)};",
                f"{self._st(0)} = {self._st(index)};",
                f"{self._st(index)} = {t};"]

    def _op_fnstcw(self, insn, ops):
        return [f"recomp_write16({self.mem_address(insn, ops[0])}, cpu->fpu_control);"]

    def _op_fnclex(self, insn, ops):
        # Clear the six exceptions, stack fault, summary and busy bits.
        # The condition codes, stack top, control word and MXCSR are unchanged.
        return ["cpu->fpu_status &= 0x7f00u;"]

    def _op_fldcw(self, insn, ops):
        return [f"cpu->fpu_control = recomp_read16({self.mem_address(insn, ops[0])});"]
