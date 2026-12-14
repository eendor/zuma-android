// Materialization of lazily-recorded x86 flags.
#include "x86_state.h"

uint8_t *recomp_mem_base = NULL;

bool recomp_flag_of(const Cpu *cpu) {
    const uint32_t sign = recomp_sign_bit(cpu->flags_size);
    const uint32_t mask = recomp_mask(cpu->flags_size);
    const uint32_t a = cpu->flags_a & mask;
    const uint32_t b = cpu->flags_b & mask;
    const uint32_t res = cpu->flags_res & mask;
    switch (cpu->flags_op) {
        case FLAGS_NONE: return (cpu->flags_eager & FLAG_OF) != 0;
        case FLAGS_ADD:
        case FLAGS_ADC:
        case FLAGS_INC:
            // Overflow when both inputs share a sign that the result does not.
            return (~(a ^ b) & (a ^ res) & sign) != 0;
        case FLAGS_SUB:
        case FLAGS_SBB:
        case FLAGS_DEC:
            return ((a ^ b) & (a ^ res) & sign) != 0;
        case FLAGS_LOGIC: return false;
        case FLAGS_NEG:   return a == sign;
        case FLAGS_MUL:   return cpu->flags_aux != 0;
        case FLAGS_SHL:   return ((res ^ a) & sign) != 0;
        case FLAGS_SHR:   return (a & sign) != 0;
        case FLAGS_SAR:   return false;
        default:          return false;
    }
}

bool recomp_flag_af(const Cpu *cpu) {
    switch (cpu->flags_op) {
        case FLAGS_NONE: return (cpu->flags_eager & FLAG_AF) != 0;
        case FLAGS_LOGIC: return false;
        default:
            // Carry out of bit 3, by definition for every add/sub form.
            return ((cpu->flags_a ^ cpu->flags_b ^ cpu->flags_res) & 0x10u) != 0;
    }
}

bool recomp_flag_pf(const Cpu *cpu) {
    if (cpu->flags_op == FLAGS_NONE) return (cpu->flags_eager & FLAG_PF) != 0;
    // x86 parity is over the low byte only.
    return !(__builtin_popcount(cpu->flags_res & 0xFFu) & 1);
}

uint32_t recomp_flags_read(const Cpu *cpu) {
    uint32_t eflags = 0x02u;  // bit 1 reads as 1 on every x86.
    if (recomp_flag_cf(cpu)) eflags |= FLAG_CF;
    if (recomp_flag_pf(cpu)) eflags |= FLAG_PF;
    if (recomp_flag_af(cpu)) eflags |= FLAG_AF;
    if (recomp_flag_zf(cpu)) eflags |= FLAG_ZF;
    if (recomp_flag_sf(cpu)) eflags |= FLAG_SF;
    if (recomp_flag_of(cpu)) eflags |= FLAG_OF;
    eflags |= cpu->flags_eager & FLAG_DF;
    return eflags;
}

void recomp_flags_write(Cpu *cpu, uint32_t eflags) {
    cpu->flags_op = FLAGS_NONE;
    cpu->flags_eager = eflags & (FLAG_CF | FLAG_PF | FLAG_AF |
                                 FLAG_ZF | FLAG_SF | FLAG_OF | FLAG_DF);
}
