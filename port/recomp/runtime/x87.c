// x87 state, 80-bit conversion and comparison helpers for lifted code.
//
// The register stack is modelled in double precision (see x86_state.h). The
// helpers here implement the parts of the x87 architecture that are about
// state rather than arithmetic: the 28-byte environment, the 108-byte save
// image, condition codes, and conversion to and from the 80-bit memory format.
#include "recomp_runtime.h"

#include <math.h>
#include <string.h>

#define X87_C0 0x0100u
#define X87_C1 0x0200u
#define X87_C2 0x0400u
#define X87_C3 0x4000u
#define X87_TOP_MASK 0x3800u

static uint16_t status_word(const Cpu *cpu) {
    return (uint16_t)((cpu->fpu_status & ~X87_TOP_MASK) | ((cpu->st_top & 7u) << 11));
}

static void set_status_word(Cpu *cpu, uint16_t status) {
    cpu->fpu_status = (uint16_t)(status & ~X87_TOP_MASK);
    cpu->st_top = (uint8_t)((status >> 11) & 7u);
}

// ---------------------------------------------------------------------------
// 80-bit extended precision
// ---------------------------------------------------------------------------
double recomp_read_f80(uint32_t addr) {
    uint64_t mantissa = recomp_read64(addr);
    uint16_t sign_exp = recomp_read16(addr + 8);
    int negative = (sign_exp & 0x8000u) != 0;
    uint32_t exponent = sign_exp & 0x7FFFu;
    double value;
    if (exponent == 0x7FFFu) {
        value = (mantissa << 1) ? NAN : INFINITY;
    } else if (exponent == 0 && mantissa == 0) {
        value = 0.0;
    } else {
        // The integer bit is explicit, so the mantissa is a 64-bit integer
        // scaled by 2^(exponent - bias - 63). Converting it to double rounds
        // to nearest, which is what the hardware load does under the default
        // 53-bit precision control.
        value = ldexp((double)mantissa, (int)exponent - 16383 - 63);
    }
    return negative ? -value : value;
}

void recomp_write_f80(uint32_t addr, double value) {
    uint16_t sign = signbit(value) ? 0x8000u : 0u;
    uint64_t mantissa;
    uint16_t exponent;
    if (isnan(value)) {
        mantissa = 0xC000000000000000ull;
        exponent = 0x7FFFu;
    } else if (isinf(value)) {
        mantissa = 0x8000000000000000ull;
        exponent = 0x7FFFu;
    } else if (value == 0.0) {
        mantissa = 0;
        exponent = 0;
    } else {
        int e;
        double fraction = frexp(fabs(value), &e);   // [0.5, 1)
        // Every double fits exactly in a 64-bit significand.
        mantissa = (uint64_t)ldexp(fraction, 64);
        exponent = (uint16_t)(e - 1 + 16383);
    }
    recomp_write64(addr, mantissa);
    recomp_write16(addr + 8, (uint16_t)(sign | exponent));
}

// ---------------------------------------------------------------------------
// Environment and full state
// ---------------------------------------------------------------------------
void recomp_x87_init(Cpu *cpu) {
    cpu->fpu_control = 0x037Fu;
    cpu->fpu_status = 0;
    cpu->st_top = 0;
    for (int i = 0; i < 8; ++i) cpu->st[i] = 0.0;
}

// 32-bit protected-mode layout: control, status, tag, then the instruction
// and operand pointers, each in a 32-bit slot.
void recomp_x87_store_env(Cpu *cpu, uint32_t addr) {
    recomp_write32(addr + 0, 0xFFFF0000u | cpu->fpu_control);
    recomp_write32(addr + 4, 0xFFFF0000u | status_word(cpu));
    // Register tags are not tracked. Reporting every register as empty is
    // the state the CRT establishes and checks for at its call sites.
    recomp_write32(addr + 8, 0xFFFFFFFFu);
    recomp_write32(addr + 12, 0);
    recomp_write32(addr + 16, 0);
    recomp_write32(addr + 20, 0);
    recomp_write32(addr + 24, 0xFFFF0000u);
    // fnstenv masks all exceptions after storing the environment.
    cpu->fpu_control |= 0x003Fu;
}

void recomp_x87_load_env(Cpu *cpu, uint32_t addr) {
    cpu->fpu_control = recomp_read16(addr + 0);
    set_status_word(cpu, recomp_read16(addr + 4));
}

void recomp_x87_save(Cpu *cpu, uint32_t addr) {
    recomp_x87_store_env(cpu, addr);
    for (int i = 0; i < 8; ++i)
        recomp_write_f80(addr + 28u + 10u * (uint32_t)i, cpu->st[(cpu->st_top + i) & 7]);
    // fnsave reinitialises the unit after storing it.
    recomp_x87_init(cpu);
}

void recomp_x87_restore(Cpu *cpu, uint32_t addr) {
    recomp_x87_load_env(cpu, addr);
    for (int i = 0; i < 8; ++i)
        cpu->st[(cpu->st_top + i) & 7] = recomp_read_f80(addr + 28u + 10u * (uint32_t)i);
}

// ---------------------------------------------------------------------------
// Comparison and classification
// ---------------------------------------------------------------------------
// fcom family: C3 C2 C0 = 000 greater, 001 less, 100 equal, 111 unordered.
void recomp_x87_compare(Cpu *cpu, double a, double b) {
    uint16_t status = cpu->fpu_status & (uint16_t)~(X87_C0 | X87_C1 | X87_C2 | X87_C3);
    if (isunordered(a, b))   status |= X87_C0 | X87_C2 | X87_C3;
    else if (a < b)          status |= X87_C0;
    else if (a == b)         status |= X87_C3;
    cpu->fpu_status = status;
}

// fcomi family writes ZF/PF/CF directly, the same encoding as comiss.
void recomp_x87_compare_eflags(Cpu *cpu, double a, double b) {
    cpu->flags_op = FLAGS_NONE;
    cpu->flags_eager &= ~(FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF);
    if (isunordered(a, b))   cpu->flags_eager |= FLAG_CF | FLAG_PF | FLAG_ZF;
    else if (a < b)          cpu->flags_eager |= FLAG_CF;
    else if (a == b)         cpu->flags_eager |= FLAG_ZF;
}

// fxam: C1 is the sign; C3 C2 C0 encode the class.
void recomp_x87_examine(Cpu *cpu) {
    double value = cpu->st[cpu->st_top & 7];
    uint16_t status = cpu->fpu_status & (uint16_t)~(X87_C0 | X87_C1 | X87_C2 | X87_C3);
    if (signbit(value)) status |= X87_C1;
    switch (fpclassify(value)) {
        case FP_NAN:       status |= X87_C0; break;
        case FP_INFINITE:  status |= X87_C2 | X87_C0; break;
        case FP_ZERO:      status |= X87_C3; break;
        case FP_SUBNORMAL: status |= X87_C3 | X87_C2; break;
        default:           status |= X87_C2; break;   // normal
    }
    cpu->fpu_status = status;
}

// cvtsd2si and cvtss2si round by MXCSR bits 13-14, not the x87 control word.
double recomp_sse_round(const Cpu *cpu, double value) {
    switch ((cpu->mxcsr >> 13) & 3u) {
        case 0:  return nearbyint(value);
        case 1:  return floor(value);
        case 2:  return ceil(value);
        default: return trunc(value);
    }
}

// frndint honours the rounding-control field, like fistp.
double recomp_x87_round(const Cpu *cpu, double value) {
    return recomp_f2i(value, cpu);
}
