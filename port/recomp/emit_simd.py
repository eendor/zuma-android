"""Packed SSE/SSE2 operations: integer lanes, packs and unpacks, multiplies,
shifts, packed float min/max and the reciprocal approximations.

These are the ungated vector forms MSVC and the libraries it links emit at
/arch:SSE2. Wider extensions (SSSE3 and later, AVX) are not modelled: cpuid
reports only SSE2, so code that probes for them never reaches those paths.

Every handler snapshots both sources before writing the destination. The
destination is also the first source, and the second may alias it (for
example pmaddwd xmm0, xmm0), so writing lanes in place would read values that
were already overwritten.
"""
from __future__ import annotations

from capstone import CS_OP_IMM, CS_OP_MEM

from lift import Unsupported


class SimdMixin:
    # -- operand snapshots --------------------------------------------------
    def _simd_sources(self, insn, ops):
        """(destination index, first-source temp, second-source temp, lines)."""
        d = self._xmm_index(insn, ops[0])
        a, b = self.tmp(), self.tmp()
        lines = [f"Xmm {a} = cpu->xmm[{d}];",
                 f"Xmm {b} = {self._xmm_source(insn, ops[1])};"]
        return d, a, b, lines

    def _lanewise(self, insn, ops, field: str, lanes: int, expression):
        """dst.field[i] = expression(a.field[i], b.field[i]) for every lane."""
        d, a, b, lines = self._simd_sources(insn, ops)
        for lane in range(lanes):
            value = expression(f"{a}.{field}[{lane}]", f"{b}.{field}[{lane}]")
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = {value};")
        return lines

    # -- wrap-around integer add and subtract -------------------------------
    def _op_paddb(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16, lambda x, y: f"(uint8_t)({x} + {y})")

    def _op_paddw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8, lambda x, y: f"(uint16_t)({x} + {y})")

    def _op_psubb(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16, lambda x, y: f"(uint8_t)({x} - {y})")

    def _op_psubw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8, lambda x, y: f"(uint16_t)({x} - {y})")

    # -- saturating add and subtract ----------------------------------------
    def _op_paddsb(self, insn, ops):
        return self._lanewise(insn, ops, "i8", 16,
                              lambda x, y: f"recomp_sat_i8((int32_t){x} + {y})")

    def _op_paddsw(self, insn, ops):
        return self._lanewise(insn, ops, "i16", 8,
                              lambda x, y: f"recomp_sat_i16((int32_t){x} + {y})")

    def _op_psubsb(self, insn, ops):
        return self._lanewise(insn, ops, "i8", 16,
                              lambda x, y: f"recomp_sat_i8((int32_t){x} - {y})")

    def _op_psubsw(self, insn, ops):
        return self._lanewise(insn, ops, "i16", 8,
                              lambda x, y: f"recomp_sat_i16((int32_t){x} - {y})")

    def _op_paddusb(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16,
                              lambda x, y: f"recomp_sat_u8((int32_t){x} + {y})")

    def _op_paddusw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8,
                              lambda x, y: f"recomp_sat_u16((int32_t){x} + {y})")

    def _op_psubusb(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16,
                              lambda x, y: f"recomp_sat_u8((int32_t){x} - {y})")

    def _op_psubusw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8,
                              lambda x, y: f"recomp_sat_u16((int32_t){x} - {y})")

    # -- averages, minimum and maximum --------------------------------------
    def _op_pavgb(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16,
                              lambda x, y: f"(uint8_t)(((uint32_t){x} + {y} + 1u) >> 1)")

    def _op_pavgw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8,
                              lambda x, y: f"(uint16_t)(((uint32_t){x} + {y} + 1u) >> 1)")

    def _op_pminub(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16, lambda x, y: f"({y} < {x} ? {y} : {x})")

    def _op_pmaxub(self, insn, ops):
        return self._lanewise(insn, ops, "u8", 16, lambda x, y: f"({y} > {x} ? {y} : {x})")

    def _op_pminsw(self, insn, ops):
        return self._lanewise(insn, ops, "i16", 8, lambda x, y: f"({y} < {x} ? {y} : {x})")

    # -- signed compares ----------------------------------------------------
    # The result is a lane mask, so it is written through the unsigned view.
    def _greater_than(self, insn, ops, signed: str, unsigned: str, lanes: int, ones: str):
        d, a, b, lines = self._simd_sources(insn, ops)
        for lane in range(lanes):
            lines.append(f"cpu->xmm[{d}].{unsigned}[{lane}] = "
                         f"({a}.{signed}[{lane}] > {b}.{signed}[{lane}]) ? {ones} : 0u;")
        return lines

    def _op_pcmpgtb(self, insn, ops):
        return self._greater_than(insn, ops, "i8", "u8", 16, "0xFFu")

    def _op_pcmpgtw(self, insn, ops):
        return self._greater_than(insn, ops, "i16", "u16", 8, "0xFFFFu")

    def _op_pcmpgtd(self, insn, ops):
        return self._greater_than(insn, ops, "i32", "u32", 4, "0xFFFFFFFFu")

    # -- multiplies ---------------------------------------------------------
    def _op_pmullw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8,
                              lambda x, y: f"(uint16_t)((uint32_t){x} * {y})")

    def _op_pmulhw(self, insn, ops):
        # The product of two int16 always fits an int32; >> is arithmetic.
        return self._lanewise(insn, ops, "i16", 8,
                              lambda x, y: f"(int16_t)(((int32_t){x} * {y}) >> 16)")

    def _op_pmulhuw(self, insn, ops):
        return self._lanewise(insn, ops, "u16", 8,
                              lambda x, y: f"(uint16_t)(((uint32_t){x} * {y}) >> 16)")

    def _op_pmuludq(self, insn, ops):
        d, a, b, lines = self._simd_sources(insn, ops)
        for lane in range(2):
            lines.append(f"cpu->xmm[{d}].u64[{lane}] = "
                         f"(uint64_t){a}.u32[{2 * lane}] * {b}.u32[{2 * lane}];")
        return lines

    def _op_pmaddwd(self, insn, ops):
        d, a, b, lines = self._simd_sources(insn, ops)
        for lane in range(4):
            lo, hi = 2 * lane, 2 * lane + 1
            # Each product fits an int32; the sum is formed modulo 2^32, which
            # is what the hardware produces for the one overflowing input
            # (all four words -32768).
            lines.append(
                f"cpu->xmm[{d}].u32[{lane}] = "
                f"(uint32_t)((int32_t){a}.i16[{lo}] * {b}.i16[{lo}]) + "
                f"(uint32_t)((int32_t){a}.i16[{hi}] * {b}.i16[{hi}]);")
        return lines

    def _op_psadbw(self, insn, ops):
        d, a, b, lines = self._simd_sources(insn, ops)
        for half in range(2):
            terms = " + ".join(
                f"(uint64_t)__builtin_abs((int32_t){a}.u8[{i}] - (int32_t){b}.u8[{i}])"
                for i in range(8 * half, 8 * half + 8))
            lines.append(f"cpu->xmm[{d}].u64[{half}] = {terms};")
        return lines

    # -- packs ----------------------------------------------------------------
    def _pack(self, insn, ops, src_field: str, src_lanes: int, dst_field: str, saturate: str):
        d, a, b, lines = self._simd_sources(insn, ops)
        for lane in range(src_lanes):
            lines.append(f"cpu->xmm[{d}].{dst_field}[{lane}] = "
                         f"{saturate}({a}.{src_field}[{lane}]);")
            lines.append(f"cpu->xmm[{d}].{dst_field}[{src_lanes + lane}] = "
                         f"{saturate}({b}.{src_field}[{lane}]);")
        return lines

    def _op_packsswb(self, insn, ops):
        return self._pack(insn, ops, "i16", 8, "i8", "recomp_sat_i8")

    def _op_packuswb(self, insn, ops):
        # The source words are signed; negative values clamp to zero.
        return self._pack(insn, ops, "i16", 8, "u8", "recomp_sat_u8")

    def _op_packssdw(self, insn, ops):
        return self._pack(insn, ops, "i32", 4, "i16", "recomp_sat_i16")

    # -- unpacks ------------------------------------------------------------
    def _interleave(self, insn, ops, field: str, lanes: int, high: bool):
        """Alternate lanes of the low or high halves of both sources."""
        d, a, b, lines = self._simd_sources(insn, ops)
        half = lanes // 2
        start = half if high else 0
        for k in range(half):
            lines.append(f"cpu->xmm[{d}].{field}[{2 * k}] = {a}.{field}[{start + k}];")
            lines.append(f"cpu->xmm[{d}].{field}[{2 * k + 1}] = {b}.{field}[{start + k}];")
        return lines

    def _op_punpcklbw(self, insn, ops):
        return self._interleave(insn, ops, "u8", 16, False)

    def _op_punpckhbw(self, insn, ops):
        return self._interleave(insn, ops, "u8", 16, True)

    def _op_punpckhwd(self, insn, ops):
        return self._interleave(insn, ops, "u16", 8, True)

    def _op_punpckhdq(self, insn, ops):
        return self._interleave(insn, ops, "u32", 4, True)

    def _op_punpcklqdq(self, insn, ops):
        return self._interleave(insn, ops, "u64", 2, False)

    def _op_punpckhqdq(self, insn, ops):
        return self._interleave(insn, ops, "u64", 2, True)

    def _op_unpckhps(self, insn, ops):
        return self._interleave(insn, ops, "u32", 4, True)

    # -- shifts ---------------------------------------------------------------
    def _shift_amount(self, insn, op) -> str:
        """The count as a uint32_t expression, clamped so any count of 2^32 or
        more still compares as at least the lane width."""
        if op.type == CS_OP_IMM:
            return f"{op.imm & 0xFF}u"
        if self._is_xmm(insn, op):
            source = f"cpu->xmm[{self._xmm_index(insn, op)}].u64[0]"
        elif op.type == CS_OP_MEM:
            source = f"recomp_read64({self.mem_address(insn, op)})"
        else:
            raise Unsupported(f"{insn.mnemonic} shift count form")
        return f"({source} > 255u ? 255u : (uint32_t){source})"

    def _logical_shift(self, insn, ops, field: str, lanes: int, width: int, operator: str):
        d = self._xmm_index(insn, ops[0])
        c = self.tmp()
        lines = [f"uint32_t {c} = {self._shift_amount(insn, ops[1])};"]
        for lane in range(lanes):
            # A count at or beyond the lane width clears the lane.
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = {c} >= {width}u ? 0u : "
                         f"(uint{width}_t)(cpu->xmm[{d}].{field}[{lane}] {operator} {c});")
        return lines

    def _arithmetic_shift(self, insn, ops, field: str, lanes: int, width: int):
        d = self._xmm_index(insn, ops[0])
        c = self.tmp()
        # Counts beyond the lane width fill the lane with its sign bit, which
        # a shift by width - 1 produces.
        lines = [f"uint32_t {c} = {self._shift_amount(insn, ops[1])};",
                 f"if ({c} > {width - 1}u) {c} = {width - 1}u;"]
        for lane in range(lanes):
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = "
                         f"(int{width}_t)(cpu->xmm[{d}].{field}[{lane}] >> {c});")
        return lines

    def _op_psrlw(self, insn, ops):
        return self._logical_shift(insn, ops, "u16", 8, 16, ">>")

    def _op_psraw(self, insn, ops):
        return self._arithmetic_shift(insn, ops, "i16", 8, 16)

    def _op_psrad(self, insn, ops):
        return self._arithmetic_shift(insn, ops, "i32", 4, 32)

    # -- packed float minimum and maximum -----------------------------------
    # Like minss/maxss, each lane returns the second operand when the compare
    # is false, which covers NaN inputs and min(-0, +0).
    def _packed_minmax(self, insn, ops, field: str, lanes: int, operator: str):
        return self._lanewise(insn, ops, field, lanes,
                              lambda x, y: f"(({x} {operator} {y}) ? {x} : {y})")

    def _op_minps(self, insn, ops):
        return self._packed_minmax(insn, ops, "f32", 4, "<")

    def _op_maxps(self, insn, ops):
        return self._packed_minmax(insn, ops, "f32", 4, ">")

    def _op_minpd(self, insn, ops):
        return self._packed_minmax(insn, ops, "f64", 2, "<")

    def _op_maxpd(self, insn, ops):
        return self._packed_minmax(insn, ops, "f64", 2, ">")

    # -- square roots and reciprocal approximations -------------------------
    # rcp and rsqrt are only specified to 12 bits; the exact quotient is
    # within that bound, so it is a valid (and deterministic) result.
    def _unary_float(self, insn, ops, field: str, lanes: int, expression):
        d = self._xmm_index(insn, ops[0])
        s = self.tmp()
        lines = [f"Xmm {s} = {self._xmm_source(insn, ops[1])};"] if lanes > 1 else []
        for lane in range(lanes):
            source = (f"{s}.{field}[{lane}]" if lanes > 1
                      else self._rhs_lane(insn, ops[1], field, 0))
            lines.append(f"cpu->xmm[{d}].{field}[{lane}] = {expression(source)};")
        return lines

    def _op_sqrtps(self, insn, ops):
        return self._unary_float(insn, ops, "f32", 4, lambda x: f"__builtin_sqrtf({x})")

    def _op_sqrtpd(self, insn, ops):
        return self._unary_float(insn, ops, "f64", 2, lambda x: f"__builtin_sqrt({x})")

    def _op_rcpps(self, insn, ops):
        return self._unary_float(insn, ops, "f32", 4, lambda x: f"(1.0f / {x})")

    def _op_rcpss(self, insn, ops):
        return self._unary_float(insn, ops, "f32", 1, lambda x: f"(1.0f / {x})")

    def _op_rsqrtps(self, insn, ops):
        return self._unary_float(insn, ops, "f32", 4,
                                 lambda x: f"(1.0f / __builtin_sqrtf({x}))")

    def _op_rsqrtss(self, insn, ops):
        return self._unary_float(insn, ops, "f32", 1,
                                 lambda x: f"(1.0f / __builtin_sqrtf({x}))")

    # -- sign masks -----------------------------------------------------------
    def _sign_mask(self, insn, ops, field: str, lanes: int, sign_shift: int):
        dst = self.operand(insn, ops[0])
        s = self._xmm_index(insn, ops[1])
        bits = " | ".join(f"(uint32_t)((cpu->xmm[{s}].{field}[{lane}] >> {sign_shift}) & 1u) << {lane}"
                          for lane in range(lanes))
        return self.assign(dst, f"({bits})")

    def _op_movmskps(self, insn, ops):
        return self._sign_mask(insn, ops, "u32", 4, 31)

    def _op_movmskpd(self, insn, ops):
        return self._sign_mask(insn, ops, "u64", 2, 63)
