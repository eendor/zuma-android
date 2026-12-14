// Processor identification presented to the guest.
//
// The feature bits reported here are a policy decision, not a description of
// the ARM64 host. The MSVC C runtime and the game both branch on cpuid to
// select SSE2, SSE4.2 or AVX implementations of string and memory routines.
// The lifter models SSE and SSE2 fully; it does not model the SSE4.2 string
// instructions (pcmpestri) or any AVX encoding. Advertising only up to SSE2
// therefore keeps the guest on paths that can actually execute, instead of
// letting it choose a path that would hit an unlifted instruction.
//
// This is why the remaining unlifted opcodes in the image are not a blocker:
// they sit exclusively in code this feature report makes unreachable.
#include "recomp_runtime.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

// ---------------------------------------------------------------------------
// Feature bits, leaf 1
// ---------------------------------------------------------------------------
// EDX
#define CPUID_FPU    (1u <<  0)
#define CPUID_TSC    (1u <<  4)
#define CPUID_CX8    (1u <<  8)   // cmpxchg8b
#define CPUID_CMOV   (1u << 15)
#define CPUID_MMX    (1u << 23)
#define CPUID_FXSR   (1u << 24)
#define CPUID_SSE    (1u << 25)
#define CPUID_SSE2   (1u << 26)
// ECX
#define CPUID_CX16   (1u << 13)   // cmpxchg16b

void recomp_cpuid(Cpu *cpu) {
    const uint32_t leaf = cpu->eax;
    const uint32_t subleaf = cpu->ecx;

    switch (leaf) {
        case 0:
            // Highest leaf we answer, then the vendor string in EBX:EDX:ECX.
            cpu->eax = 1;
            cpu->ebx = 0x756E6547;   // "Genu"
            cpu->edx = 0x49656E69;   // "ineI"
            cpu->ecx = 0x6C65746E;   // "ntel"
            break;

        case 1:
            // Family 6, model 15, stepping 11: a plain SSE2-era part, which
            // matches the feature set below.
            cpu->eax = 0x000006FB;
            cpu->ebx = 0x00000800;   // one logical processor, CLFLUSH size 8
            cpu->ecx = CPUID_CX16;
            cpu->edx = CPUID_FPU | CPUID_TSC | CPUID_CX8 | CPUID_CMOV |
                       CPUID_MMX | CPUID_FXSR | CPUID_SSE | CPUID_SSE2;
            break;

        case 7:
            // Structured extended features: none. This is the leaf that would
            // advertise AVX2 and the string instructions, so it must be zero.
            cpu->eax = 0;
            cpu->ebx = 0;
            cpu->ecx = 0;
            cpu->edx = 0;
            break;

        case 0x80000000u:
            cpu->eax = 0x80000000u;  // no extended leaves beyond this one
            cpu->ebx = cpu->ecx = cpu->edx = 0;
            break;

        default:
            // An unsupported leaf reads as zero on real parts too.
            cpu->eax = cpu->ebx = cpu->ecx = cpu->edx = 0;
            break;
    }
    (void)subleaf;
}

// ---------------------------------------------------------------------------
// Timestamp counter
// ---------------------------------------------------------------------------
// Monotonic and nanosecond-based. The guest uses it for timing and seeding,
// never for cycle-accurate measurement, so a real clock is the honest answer.
void recomp_rdtsc(Cpu *cpu) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ticks = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    cpu->eax = (uint32_t)ticks;
    cpu->edx = (uint32_t)(ticks >> 32);
}

// ---------------------------------------------------------------------------
// Software interrupts
// ---------------------------------------------------------------------------
void recomp_software_interrupt(Cpu *cpu, uint32_t vector, uint32_t guest_addr) {
    (void)cpu;
    if (vector == 0x29) {
        // __fastfail: the CRT's unrecoverable-error path. ECX carries the
        // reason code, which is the only useful diagnostic the guest gives us.
        char detail[128];
        snprintf(detail, sizeof(detail),
                 "guest __fastfail(reason=%u) at %#010x", cpu->ecx, guest_addr);
        recomp_missing_import("guest", detail);
        return;
    }
    char detail[128];
    snprintf(detail, sizeof(detail), "guest int %#x at %#010x", vector, guest_addr);
    recomp_missing_import("guest", detail);
}
