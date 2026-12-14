// Calling-convention helpers for host implementations of guest imports.
//
// The recompiler models `call` faithfully: it pushes the return address and
// then calls the host function. It does not pop anything. So a host import
// implementation has to behave exactly like the original callee did, including
// removing the return address and, for stdcall, the arguments.
//
//   guest stack on entry to an import stub
//   -------------------------------------
//   [esp + 0]           return address
//   [esp + 4]           first argument
//   [esp + 8]           second argument   ...
//
// Almost every Win32 and COM entry point is stdcall, so ARG/RETURN_STDCALL is
// the common case. Getting the pop wrong corrupts the guest stack in a way
// that surfaces much later, so the argument count is always stated explicitly
// rather than inferred.
#ifndef RECOMP_WIN32_ABI_H
#define RECOMP_WIN32_ABI_H
#ifdef ZUMA_REVENGE
#define DESKTOP_WIDTH 800
#define DESKTOP_HEIGHT 600
#else
#define DESKTOP_WIDTH 640
#define DESKTOP_HEIGHT 480
#endif

#include "x86_state.h"

#ifdef __cplusplus
extern "C" {
#endif

// -- argument access --------------------------------------------------------
#define ARG32(i)  recomp_read32(cpu->esp + 4u + 4u * (uint32_t)(i))
#define ARG16(i)  ((uint16_t)ARG32(i))
#define ARG8(i)   ((uint8_t)ARG32(i))
#define ARGPTR(i) ((uint32_t)ARG32(i))

static inline uint64_t arg64(const Cpu *cpu, unsigned index) {
    return (uint64_t)recomp_read32(cpu->esp + 4u + 4u * index) |
           ((uint64_t)recomp_read32(cpu->esp + 8u + 4u * index) << 32);
}

static inline float argf32(const Cpu *cpu, unsigned index) {
    uint32_t bits = recomp_read32(cpu->esp + 4u + 4u * index);
    float value;
    __builtin_memcpy(&value, &bits, 4);
    return value;
}

// A guest pointer turned into something the host can dereference. Returns
// NULL for a guest NULL so host code can null-check normally.
static inline void *guest_ptr(uint32_t addr) {
    return addr ? (void *)(recomp_mem_base + addr) : NULL;
}

// -- returning --------------------------------------------------------------
// stdcall: the callee removes the return address and the arguments.
static inline void return_stdcall(Cpu *cpu, uint32_t value, unsigned argc) {
    cpu->eax = value;
    cpu->esp += 4u + 4u * argc;
}

// cdecl: the callee removes only the return address.
static inline void return_cdecl(Cpu *cpu, uint32_t value) {
    cpu->eax = value;
    cpu->esp += 4u;
}

// A 64-bit result is returned in EDX:EAX by both conventions.
static inline void return_stdcall64(Cpu *cpu, uint64_t value, unsigned argc) {
    cpu->eax = (uint32_t)value;
    cpu->edx = (uint32_t)(value >> 32);
    cpu->esp += 4u + 4u * argc;
}

// `void` stdcall. Spelled separately so an implementation never has to invent
// a return value that the guest might then read.
static inline void return_stdcall_void(Cpu *cpu, unsigned argc) {
    cpu->esp += 4u + 4u * argc;
}

// -- declaring an import ----------------------------------------------------
// Defines a non-weak implementation that overrides the generated stub. The
// exported symbol can record calls for diagnostics. Normal execution skips
// both ring-buffer operations, including their global lock.
extern bool recomp_trace_imports;
uint32_t recomp_import_enter(const char *name, const Cpu *cpu);
void     recomp_import_leave(uint32_t seq, uint32_t result);

#define RECOMP_TRACE_ENTER(name, cpu) \
    (recomp_trace_imports ? recomp_import_enter((name), (cpu)) : 0u)
#define RECOMP_TRACE_LEAVE(seq, cpu) \
    do { if (recomp_trace_imports) recomp_import_leave((seq), (cpu)->eax); } while (0)

#define WIN32_IMPORT(module, name)                                            \
    static void impl_##module##__##name(Cpu *cpu);                            \
    void imp_##module##__##name(Cpu *cpu) {                                   \
        uint32_t seq_ = RECOMP_TRACE_ENTER(#module "!" #name, cpu);           \
        impl_##module##__##name(cpu);                                         \
        RECOMP_TRACE_LEAVE(seq_, cpu);                                       \
    }                                                                         \
    static void impl_##module##__##name(Cpu *cpu)

// -- calling the guest ------------------------------------------------------
// Calls guest code at `target` with `argc` 32-bit arguments, as a Win32 API
// calls back into the application, and returns eax. Works for stdcall and
// cdecl callees alike: the stack pointer is restored afterwards.
uint32_t recomp_call_guest(Cpu *cpu, uint32_t target, unsigned argc, const uint32_t *args);

// The Cpu of the guest thread running on the calling host thread, or NULL.
Cpu *recomp_current_cpu(void);
void recomp_set_current_cpu(Cpu *cpu);

// -- guest heap (guest_heap.c) ---------------------------------------------
// Addresses in the guest heap; 0 on failure. Memory the guest can read.
uint32_t guest_alloc(uint32_t size);
uint32_t guest_alloc_zeroed(uint32_t size);
int      guest_free(uint32_t address);

// -- last error -------------------------------------------------------------
uint32_t win32_get_last_error(void);
void     win32_set_last_error(uint32_t code);

#define ERROR_SUCCESS                0u
#define ERROR_FILE_NOT_FOUND         2u
#define ERROR_PATH_NOT_FOUND         3u
#define ERROR_ACCESS_DENIED          5u
#define ERROR_INVALID_HANDLE         6u
#define ERROR_NOT_ENOUGH_MEMORY      8u
#define ERROR_INVALID_PARAMETER     87u
#define ERROR_INSUFFICIENT_BUFFER  122u
#define ERROR_MOD_NOT_FOUND        126u
#define ERROR_PROC_NOT_FOUND       127u
#define ERROR_ALREADY_EXISTS       183u
#define ERROR_NO_MORE_FILES         18u
#define ERROR_HANDLE_EOF            38u
#define ERROR_CALL_NOT_IMPLEMENTED 120u

#ifdef __cplusplus
}
#endif
#endif  // RECOMP_WIN32_ABI_H
