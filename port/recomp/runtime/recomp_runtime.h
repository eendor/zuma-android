// Support declarations referenced by generated code.
#ifndef RECOMP_RUNTIME_H
#define RECOMP_RUNTIME_H

#include <setjmp.h>

#include "recomp_functions.h"
#include "recomp_imports.h"
#include "x86_state.h"

#ifdef __cplusplus
extern "C" {
#endif

// -- float memory access ----------------------------------------------------
static inline float recomp_read_f32(uint32_t a) {
    float v; __builtin_memcpy(&v, recomp_mem_base + a, 4); return v;
}
static inline double recomp_read_f64(uint32_t a) {
    double v; __builtin_memcpy(&v, recomp_mem_base + a, 8); return v;
}
static inline void recomp_write_f32(uint32_t a, float v) {
    __builtin_memcpy(recomp_mem_base + a, &v, 4);
}
static inline void recomp_write_f64(uint32_t a, double v) {
    __builtin_memcpy(recomp_mem_base + a, &v, 8);
}

// x87 store-integer honours the rounding mode in the FPU control word, which
// MSVC code switches to truncate around casts. Ignoring it would shift values
// by one and desynchronise a lockstep simulation.
double recomp_f2i(double value, const Cpu *cpu);

// -- faults -----------------------------------------------------------------
// An instruction the recompiler could not translate. Reaching one is a build
// defect, so it aborts with the guest address and the original disassembly.
// An import with no host implementation yet. Reported by name and module so a
// single boot attempt identifies the next piece of work.
void recomp_missing_import(const char *module, const char *name);

_Noreturn void recomp_not_lifted(Cpu *cpu, uint32_t guest_addr, const char *text);
_Noreturn void recomp_divide_error(Cpu *cpu);
void recomp_breakpoint(Cpu *cpu, uint32_t guest_addr);

// -- non-local CRT exception transfers --------------------------------------
typedef struct RecompFrame {
    struct RecompFrame *prev;
    uint32_t entry_esp, guest_ebp, fn;
    jmp_buf jb;
} RecompFrame;

static inline void recomp_frame_push(Cpu *cpu, RecompFrame *frame, uint32_t fn,
                                     unsigned alignment) {
    frame->prev = cpu->eh_frames;
    frame->entry_esp = cpu->esp;
    frame->guest_ebp = alignment ? (cpu->esp - 12u) & (0u - alignment) : cpu->esp - 4u;
    frame->fn = fn;
    cpu->eh_frames = frame;
}

static inline void recomp_frame_pop(Cpu *cpu, const RecompFrame *frame) {
    cpu->eh_frames = frame->prev;
}

_Noreturn void recomp_resume(Cpu *cpu, uint32_t target);
_Noreturn void recomp_exception_fault(uint32_t code, uint32_t address, const char *detail);

// -- x87 state --------------------------------------------------------------
double recomp_read_f80(uint32_t addr);
void   recomp_write_f80(uint32_t addr, double value);
void   recomp_x87_init(Cpu *cpu);
void   recomp_x87_store_env(Cpu *cpu, uint32_t addr);
void   recomp_x87_load_env(Cpu *cpu, uint32_t addr);
void   recomp_x87_save(Cpu *cpu, uint32_t addr);
void   recomp_x87_restore(Cpu *cpu, uint32_t addr);
void   recomp_x87_compare(Cpu *cpu, double a, double b);
void   recomp_x87_compare_eflags(Cpu *cpu, double a, double b);
void   recomp_x87_examine(Cpu *cpu);
double recomp_x87_round(const Cpu *cpu, double value);
double recomp_sse_round(const Cpu *cpu, double value);

// -- processor identification -----------------------------------------------
void recomp_cpuid(Cpu *cpu);
void recomp_rdtsc(Cpu *cpu);
void recomp_software_interrupt(Cpu *cpu, uint32_t vector, uint32_t guest_addr);

// -- locked read/modify/write ----------------------------------------------
typedef enum {
    RECOMP_ATOMIC_ADD, RECOMP_ATOMIC_SUB, RECOMP_ATOMIC_AND, RECOMP_ATOMIC_OR,
    RECOMP_ATOMIC_XOR, RECOMP_ATOMIC_EXCHANGE, RECOMP_ATOMIC_COMPARE_EXCHANGE,
} RecompAtomicOp;

// Returns the value observed before the operation, masked to the operand width.
uint32_t recomp_atomic_rmw(uint32_t address, unsigned width, RecompAtomicOp op,
                           uint32_t value, uint32_t expected);

// CMPXCHG8B: stores `desired` if the quadword equals *expected and returns 1;
// otherwise loads the quadword into *expected and returns 0.
int recomp_cmpxchg8b(uint32_t address, uint64_t *expected, uint64_t desired);

// -- packed integer saturation ------------------------------------------------
static inline int8_t recomp_sat_i8(int32_t v) {
    return (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v);
}
static inline uint8_t recomp_sat_u8(int32_t v) {
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}
static inline int16_t recomp_sat_i16(int32_t v) {
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}
static inline uint16_t recomp_sat_u16(int32_t v) {
    return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v);
}

// -- tracing ----------------------------------------------------------------
// The first boot is driven by finding which import the guest reaches first, so
// the runtime keeps a ring buffer of executed guest functions for the report.
void recomp_trace(uint32_t guest_addr);

// Set while the game is asked to save without leaving the level.
extern int zuma_save_only;
int revenge_decode_png(Cpu *cpu);
// The C runtime's float-to-int (__ftol2_sse), which translated code is slow at:
// truncate and pop st(0), with x86's result for NaN and out of range.
static inline int revenge_ftol(Cpu *cpu) {
    if (!recomp_read32(0xE64AD8u)) return 0;    // no SSE2: the x87 path
    double value = cpu->st[cpu->st_top];
    cpu->st_top = (cpu->st_top + 1) & 7;
    cpu->eax = value > -2147483649.0 && value < 2147483648.0
        ? (uint32_t)(int32_t)value : 0x80000000u;
    cpu->esp += 4u;
    return 1;
}
void zuma_quit_started(void);
void zuma_quit_finished(Cpu *cpu);

#ifdef __cplusplus
}
#endif
#endif  // RECOMP_RUNTIME_H
