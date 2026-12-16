// Guest CPU state and memory model for statically recompiled x86 code.
//
// The recompiler emits one C function per guest function, each taking a Cpu*.
// Guest registers live in the Cpu struct so that the host compiler keeps them
// in ARM64 registers across a function body, and flags are computed lazily:
// an arithmetic instruction records its operands and kind, and only a
// consumer (setcc/jcc/adc/pushf) materializes the bit it needs. This keeps
// the ~1.07M lifted instructions from paying for flag updates nobody reads.
#ifndef RECOMP_X86_STATE_H
#define RECOMP_X86_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Guest address space
// ---------------------------------------------------------------------------
// A single 4 GiB reservation. Guest pointers are uint32_t, so host address
// translation is one add and 32-bit wraparound is free and correct. Pages are
// committed on demand by the loader; uncommitted pages stay PROT_NONE so a
// guest wild pointer faults instead of silently corrupting host state.
extern uint8_t *recomp_mem_base;

#if UINTPTR_MAX == 0xffffffffu
// 32-bit hosts (armeabi-v7a) cannot reserve 4 GiB, so the runtime packs the
// heap, VirtualAlloc range, stacks and thread blocks into one smaller span
// starting at guest address 0. The span size is chosen at startup from the
// address space the process actually has free.
#define RECOMP_COMPACT 1
typedef struct {
    uint32_t span;
    uint32_t heap_base, heap_limit;
    uint32_t vm_start, vm_limit;
    uint32_t worker_base, worker_stride, worker_stack;
    uint32_t stack_top, peb, tib;
} RecompLayout;
extern RecompLayout recomp_layout;
#define RECOMP_GUEST_SIZE ((uint64_t)recomp_layout.span)
#else
#define RECOMP_GUEST_SIZE ((uint64_t)1 << 32)
#endif

static inline void *recomp_ptr(uint32_t addr) { return recomp_mem_base + addr; }

static inline uint8_t  recomp_read8(uint32_t a)  { uint8_t  v; __builtin_memcpy(&v, recomp_mem_base + a, 1); return v; }
static inline uint16_t recomp_read16(uint32_t a) { uint16_t v; __builtin_memcpy(&v, recomp_mem_base + a, 2); return v; }
static inline uint32_t recomp_read32(uint32_t a) { uint32_t v; __builtin_memcpy(&v, recomp_mem_base + a, 4); return v; }
static inline uint64_t recomp_read64(uint32_t a) { uint64_t v; __builtin_memcpy(&v, recomp_mem_base + a, 8); return v; }

static inline void recomp_write8(uint32_t a, uint8_t v)   { __builtin_memcpy(recomp_mem_base + a, &v, 1); }
static inline void recomp_write16(uint32_t a, uint16_t v) { __builtin_memcpy(recomp_mem_base + a, &v, 2); }
static inline void recomp_write32(uint32_t a, uint32_t v) { __builtin_memcpy(recomp_mem_base + a, &v, 4); }
static inline void recomp_write64(uint32_t a, uint64_t v) { __builtin_memcpy(recomp_mem_base + a, &v, 8); }

// ---------------------------------------------------------------------------
// Lazy flag model
// ---------------------------------------------------------------------------
typedef enum {
    FLAGS_NONE = 0,   // no pending computation; use Cpu.flags_eager bits
    FLAGS_ADD,        // res = a + b
    FLAGS_ADC,        // res = a + b + carry_in
    FLAGS_SUB,        // res = a - b  (also CMP)
    FLAGS_SBB,        // res = a - b - carry_in
    FLAGS_LOGIC,      // AND/OR/XOR/TEST: CF=OF=0
    FLAGS_INC,        // like ADD 1 but CF preserved
    FLAGS_DEC,        // like SUB 1 but CF preserved
    FLAGS_SHL,
    FLAGS_SHR,
    FLAGS_SAR,
    FLAGS_MUL,        // IMUL/MUL set CF/OF from overflow in flags_aux
    FLAGS_NEG,
} FlagOp;

typedef union {
    float    f32[4];
    double   f64[2];
    int8_t   i8[16];
    int16_t  i16[8];
    int32_t  i32[4];
    int64_t  i64[2];
    uint8_t  u8[16];
    uint16_t u16[8];
    uint32_t u32[4];
    uint64_t u64[2];
} Xmm;

struct RecompFrame;

typedef struct Cpu {
    // General purpose registers, indexable for lifted ModRM decoding.
    union {
        struct { uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi; };
        uint32_t gpr[8];
    };

    // Lazy flag inputs. `size` is the operand width in bytes (1, 2 or 4).
    uint32_t flags_a;
    uint32_t flags_b;
    uint32_t flags_res;
    uint8_t  flags_op;     // FlagOp
    uint8_t  flags_size;
    uint8_t  flags_aux;    // carry-in for ADC/SBB, overflow for MUL
    // Flags whose value is known concretely rather than derived (DF, and any
    // bit written by popf/sahf). Bit positions match the x86 EFLAGS layout.
    uint32_t flags_eager;

    Xmm      xmm[8];
    uint32_t mxcsr;

    // x87: an 8-deep register stack. Only 1,388 instructions use it, so a
    // straightforward double-precision stack is accurate enough for the
    // sequences that remain (long double is not used by this build).
    union { double st[8]; uint64_t mm[8]; };
    uint8_t  st_top;
    uint16_t fpu_control;
    uint16_t fpu_status;

    // Segment bases. Flat model: all zero except FS, which the Win32 layer
    // points at the Thread Information Block for this thread.
    uint32_t fs_base;
    uint32_t gs_base;

    // Set when the guest returns from the outermost recompiled frame.
    uint32_t eip;
    struct RecompFrame *eh_frames;
    uint32_t eh_resume;
} Cpu;

#define FLAG_CF 0x0001u
#define FLAG_PF 0x0004u
#define FLAG_AF 0x0010u
#define FLAG_ZF 0x0040u
#define FLAG_SF 0x0080u
#define FLAG_DF 0x0400u
#define FLAG_OF 0x0800u

// ---------------------------------------------------------------------------
// Flag materialization
// ---------------------------------------------------------------------------
static inline uint32_t recomp_mask(uint8_t size) {
    return size == 4 ? 0xFFFFFFFFu : (size == 2 ? 0xFFFFu : 0xFFu);
}

static inline uint32_t recomp_sign_bit(uint8_t size) {
    return size == 4 ? 0x80000000u : (size == 2 ? 0x8000u : 0x80u);
}

// Inline: profiling showed the out-of-line call at ~15% of boot CPU time.
// Unsigned branches after CMP dominate, so that case comes first and needs
// only the operands, not the result.
static inline __attribute__((always_inline)) bool recomp_flag_cf(const Cpu *cpu) {
    const FlagOp op = cpu->flags_op;
    if (op == FLAGS_SUB) {
        const uint32_t mask = recomp_mask(cpu->flags_size);
        return (cpu->flags_a & mask) < (cpu->flags_b & mask);
    }
    switch (op) {
        case FLAGS_NONE:
        case FLAGS_INC:
        case FLAGS_DEC:   return (cpu->flags_eager & FLAG_CF) != 0;
        case FLAGS_LOGIC: return false;
        case FLAGS_MUL:
        case FLAGS_SHL:
        case FLAGS_SHR:
        case FLAGS_SAR:   return cpu->flags_aux != 0;
        case FLAGS_NEG:   return (cpu->flags_a & recomp_mask(cpu->flags_size)) != 0;
        case FLAGS_ADD:
        case FLAGS_ADC:
        case FLAGS_SBB: {
            const uint32_t mask = recomp_mask(cpu->flags_size);
            const uint32_t a = cpu->flags_a & mask;
            const uint32_t other = (op == FLAGS_SBB ? cpu->flags_b : cpu->flags_res) & mask;
            const uint32_t lhs = op == FLAGS_SBB ? a : other;
            const uint32_t rhs = op == FLAGS_SBB ? other : a;
            return (op != FLAGS_ADD && cpu->flags_aux) ? lhs <= rhs : lhs < rhs;
        }
        default: return false;
    }
}
static inline __attribute__((always_inline)) bool recomp_flag_of(const Cpu *cpu) {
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
bool recomp_flag_af(const Cpu *cpu);
bool recomp_flag_pf(const Cpu *cpu);

static inline bool recomp_flag_zf(const Cpu *cpu) {
    if (cpu->flags_op == FLAGS_NONE) return (cpu->flags_eager & FLAG_ZF) != 0;
    return (cpu->flags_res & recomp_mask(cpu->flags_size)) == 0;
}

static inline bool recomp_flag_sf(const Cpu *cpu) {
    if (cpu->flags_op == FLAGS_NONE) return (cpu->flags_eager & FLAG_SF) != 0;
    return (cpu->flags_res & recomp_sign_bit(cpu->flags_size)) != 0;
}

// SSE truncating conversion: invalid (including NaN) produces the x86
// integer-indefinite bit pattern, not ARM saturation or undefined C casts.
static inline uint32_t recomp_trunc_i32(double value) {
    return value > -2147483649.0 && value < 2147483648.0
        ? (uint32_t)(int32_t)value : 0x80000000u;
}

// Full EFLAGS, for pushf/pushfd and for the few places that need the word.
uint32_t recomp_flags_read(const Cpu *cpu);
void recomp_flags_write(Cpu *cpu, uint32_t eflags);

// ---------------------------------------------------------------------------
// Indirect control flow
// ---------------------------------------------------------------------------
// Every recompiled function has this signature. Callers push arguments into
// guest memory exactly as the original code did, so stdcall/cdecl/thiscall
// and purged-argument differences need no special handling in the lifter.
typedef void (*RecompFn)(Cpu *cpu);

// Host code the guest can call.
//
// COM is the reason this exists. The guest obtains an interface pointer from
// Direct3DCreate9, DirectSoundCreate or DirectInput8Create and then calls
// through its vtable: `call [vtable + n]`. That is an ordinary indirect call,
// so the vtable has to contain guest addresses. Host implementations are
// therefore registered and handed a synthetic address in a range no real
// section occupies, which the dispatcher recognises.
#define RECOMP_HOST_THUNK_BASE  0xF0000000u
#define RECOMP_HOST_THUNK_LIMIT 0xF0100000u

// Registers a host function and returns the guest address that calls it.
uint32_t recomp_host_thunk(RecompFn fn);

// Resolves a synthetic thunk address, or NULL if it is not one.
RecompFn recomp_host_lookup(uint32_t guest_addr);

// Resolve a guest code address to its recompiled body. Targets come from the
// exported vtable/callback pointer set and from every function entry; an
// unknown address is a hard error naming the address, not a silent no-op.
RecompFn recomp_lookup(uint32_t guest_addr);

// The same lookup without the report: NULL when guest_addr is not the start
// of a recompiled function or wrapper. For callers that probe (the module
// loader checking an export, the exception dispatcher checking a handler).
RecompFn recomp_find_function(uint32_t guest_addr);

static inline void recomp_call_indirect(Cpu *cpu, uint32_t target) {
    recomp_lookup(target)(cpu);
}

// Reports an address the recompiler never saw and aborts.
_Noreturn void recomp_unresolved(uint32_t guest_addr, const char *context);

#ifdef __cplusplus
}
#endif
#endif  // RECOMP_X86_STATE_H
