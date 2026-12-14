// x86 Win32 exception dispatch. MSVC's handlers and funclets are guest code.
#include "recomp_runtime.h"
#include "recomp_modules.h"
#include "win32_abi.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

enum {
    EXCEPTION_NONCONTINUABLE = 1,
    EXCEPTION_UNWINDING = 2,
    EXCEPTION_EXIT_UNWIND = 4,
    EXCEPTION_NESTED_CALL = 0x10,
    EXCEPTION_COLLIDED_UNWIND = 0x40,
    CONTINUE_EXECUTION = 0,
    CONTINUE_SEARCH = 1,
    NESTED_EXCEPTION = 2,
    COLLIDED_UNWIND = 3,
    VECTORED_CONTINUE_EXECUTION = -1,
};

#define STATUS_NONCONTINUABLE_EXCEPTION 0xC0000025u
#define STATUS_INVALID_DISPOSITION      0xC0000026u
#define STATUS_UNWIND                   0xC0000027u
#define STATUS_BAD_STACK                0xC0000028u
#define STATUS_INVALID_UNWIND_TARGET    0xC0000029u

typedef struct {
    uint32_t code, flags, record, address, count;
    uint32_t parameters[15];
} ExceptionRecord;

typedef struct {
    uint32_t flags, debug[6];
    uint8_t float_save[112];
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebx, edx, ecx, eax, ebp, eip, cs, eflags, esp, ss;
    uint8_t extended[512];
} ExceptionContext;

_Static_assert(sizeof(ExceptionRecord) == 0x50, "Win32 EXCEPTION_RECORD");
_Static_assert(sizeof(ExceptionContext) == 0x2cc, "Win32 CONTEXT");
_Static_assert(offsetof(ExceptionContext, eip) == 0xb8, "Win32 CONTEXT Eip");

typedef struct {
    uint32_t record, context, pointers;
} ExceptionStack;

typedef struct {
    uint32_t token, callback;
} VectoredHandler;

static atomic_uint g_unhandled_filter;
static pthread_mutex_t g_vectored_mutex = PTHREAD_MUTEX_INITIALIZER;
static VectoredHandler g_vectored[128];
static unsigned g_vectored_count;
static uint32_t g_vectored_token;

static uint32_t stack_space(Cpu *cpu, uint32_t size) {
    uint32_t limit = recomp_read32(cpu->fs_base + 8);
    if (cpu->esp < limit || cpu->esp - limit < size)
        recomp_exception_fault(STATUS_BAD_STACK, cpu->esp, "exception stack exhausted");
    cpu->esp -= size;
    return cpu->esp;
}

static void capture_context(Cpu *cpu, ExceptionContext *ctx, uint32_t eip, uint32_t esp) {
    *ctx = (ExceptionContext){
        .flags = 0x10007u, .gs = 0x2bu, .fs = 0x53u, .es = 0x2bu, .ds = 0x2bu,
        .edi = cpu->edi, .esi = cpu->esi, .ebx = cpu->ebx, .edx = cpu->edx,
        .ecx = cpu->ecx, .eax = cpu->eax, .ebp = cpu->ebp, .eip = eip,
        .cs = 0x23u, .eflags = recomp_flags_read(cpu), .esp = esp, .ss = 0x2bu,
    };
}

static void restore_context(Cpu *cpu, const ExceptionContext *ctx) {
    cpu->edi = ctx->edi;
    cpu->esi = ctx->esi;
    cpu->ebx = ctx->ebx;
    cpu->edx = ctx->edx;
    cpu->ecx = ctx->ecx;
    cpu->eax = ctx->eax;
    cpu->ebp = ctx->ebp;
    cpu->esp = ctx->esp;
    recomp_flags_write(cpu, ctx->eflags);
}

static ExceptionStack exception_stack(Cpu *cpu, const ExceptionRecord *record, uint32_t esp) {
    ExceptionStack frame;
    frame.record = stack_space(cpu, sizeof(ExceptionRecord));
    frame.context = stack_space(cpu, sizeof(ExceptionContext));
    frame.pointers = stack_space(cpu, 8);
    memcpy(recomp_ptr(frame.record), record, sizeof(*record));
    capture_context(cpu, recomp_ptr(frame.context), record->address, esp);
    recomp_write32(frame.pointers, frame.record);
    recomp_write32(frame.pointers + 4, frame.context);
    return frame;
}

static void registration_marker(Cpu *cpu) {
    return_cdecl(cpu, CONTINUE_SEARCH);
}

static void unwind_marker(Cpu *cpu) {
    return_cdecl(cpu, CONTINUE_SEARCH);
}

static pthread_once_t g_markers_once = PTHREAD_ONCE_INIT;
static uint32_t g_dispatch_marker, g_unwind_marker;

static void register_markers(void) {
    g_dispatch_marker = recomp_host_thunk(registration_marker);
    g_unwind_marker = recomp_host_thunk(unwind_marker);
}

static bool chain_end(uint32_t node) {
    return node == UINT32_MAX || node == 0;
}

static void check_registration(const Cpu *cpu, uint32_t node, uint32_t address) {
    uint32_t bottom = recomp_read32(cpu->fs_base + 8);
    uint32_t top = recomp_read32(cpu->fs_base + 4);
    if ((node & 3u) || node < bottom || node > top - 8u)
        recomp_exception_fault(STATUS_BAD_STACK, address, "invalid SEH registration");
    uint32_t next = recomp_read32(node);
    if (!chain_end(next) && next <= node)
        recomp_exception_fault(STATUS_BAD_STACK, address, "nonascending SEH chain");
}

static uint32_t call_handler(Cpu *cpu, uint32_t node, uint32_t record, uint32_t context,
                             uint32_t dispatcher, uint32_t marker_handler) {
    uint32_t saved_esp = cpu->esp;
    uint32_t marker = stack_space(cpu, 12);
    recomp_write32(marker, recomp_read32(cpu->fs_base));
    recomp_write32(marker + 4, marker_handler);
    recomp_write32(marker + 8, node);
    recomp_write32(cpu->fs_base, marker);
    cpu->flags_eager &= ~FLAG_DF;
    uint32_t args[] = { record, node, context, dispatcher };
    uint32_t result = recomp_call_guest(cpu, recomp_read32(node + 4), 4, args);
    recomp_write32(cpu->fs_base, recomp_read32(marker));
    cpu->esp = saved_esp;
    return result;
}

WIN32_IMPORT(kernel32, SetUnhandledExceptionFilter) {
    return_stdcall(cpu, atomic_exchange(&g_unhandled_filter, ARG32(0)), 1);
}

WIN32_IMPORT(kernel32, AddVectoredExceptionHandler) {
    uint32_t first = ARG32(0), callback = ARG32(1), token = 0;
    pthread_mutex_lock(&g_vectored_mutex);
    if (callback && g_vectored_count < sizeof(g_vectored) / sizeof(g_vectored[0])) {
        if (++g_vectored_token == 0) ++g_vectored_token;
        token = g_vectored_token;
        unsigned index = first ? 0 : g_vectored_count;
        if (first) memmove(g_vectored + 1, g_vectored,
                           g_vectored_count * sizeof(g_vectored[0]));
        g_vectored[index] = (VectoredHandler){ token, callback };
        ++g_vectored_count;
    }
    pthread_mutex_unlock(&g_vectored_mutex);
    if (!token) win32_set_last_error(callback ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
    return_stdcall(cpu, token, 2);
}

WIN32_IMPORT(kernel32, RemoveVectoredExceptionHandler) {
    uint32_t token = ARG32(0);
    bool found = false;
    pthread_mutex_lock(&g_vectored_mutex);
    for (unsigned i = 0; i < g_vectored_count; ++i) {
        if (g_vectored[i].token != token) continue;
        --g_vectored_count;
        memmove(g_vectored + i, g_vectored + i + 1,
                (g_vectored_count - i) * sizeof(g_vectored[0]));
        found = true;
        break;
    }
    pthread_mutex_unlock(&g_vectored_mutex);
    return_stdcall(cpu, found, 1);
}

static bool vectored_dispatch(Cpu *cpu, uint32_t pointers) {
    // Callbacks may remove themselves, add other callbacks, or leave through
    // an exception transfer, so never hold the mutex while running guest code.
    VectoredHandler snapshot[sizeof(g_vectored) / sizeof(g_vectored[0])];
    pthread_mutex_lock(&g_vectored_mutex);
    unsigned count = g_vectored_count;
    memcpy(snapshot, g_vectored, count * sizeof(snapshot[0]));
    pthread_mutex_unlock(&g_vectored_mutex);
    for (unsigned i = 0; i < count; ++i) {
        if ((int32_t)recomp_call_guest(cpu, snapshot[i].callback, 1, &pointers)
                == VECTORED_CONTINUE_EXECUTION)
            return true;
    }
    return false;
}

static int32_t unhandled_filter(Cpu *cpu, uint32_t pointers) {
    uint32_t callback = atomic_load(&g_unhandled_filter);
    return callback ? (int32_t)recomp_call_guest(cpu, callback, 1, &pointers) : 1;
}

WIN32_IMPORT(kernel32, UnhandledExceptionFilter) {
    uint32_t pointers = ARG32(0);
    int32_t result = unhandled_filter(cpu, pointers);
    if (result != VECTORED_CONTINUE_EXECUTION && pointers) {
        uint32_t record = recomp_read32(pointers);
        if (record) fprintf(stderr, "unhandled guest exception %08x at %08x\n",
                            recomp_read32(record), recomp_read32(record + 12));
    }
    return_stdcall(cpu, result, 1);
}

static _Noreturn void unhandled_exception(const ExceptionRecord *record) {
    char name[128] = "no handler accepted the exception";
    if (record->code == 0xE06D7363u && record->count == 3) {
        uint32_t info = record->parameters[2];
        uint32_t types = recomp_image_containing(info + 12) ? recomp_read32(info + 12) : 0;
        uint32_t type = recomp_image_containing(types + 4) ? recomp_read32(types + 4) : 0;
        uint32_t desc = recomp_image_containing(type + 4) ? recomp_read32(type + 4) : 0;
        if (recomp_image_containing(desc + 8))
            snprintf(name, sizeof(name), "unhandled C++ exception %.100s",
                     (const char *)recomp_ptr(desc + 8));
    }
    recomp_exception_fault(record->code, record->address, name);
}

static void dispatch_exception(Cpu *cpu, const ExceptionRecord *record, uint32_t return_esp) {
    ExceptionStack frame = exception_stack(cpu, record, return_esp);
    ExceptionRecord *active_record = recomp_ptr(frame.record);
    ExceptionContext *context = recomp_ptr(frame.context);
    uint32_t dispatcher = stack_space(cpu, 4);
    bool resume = vectored_dispatch(cpu, frame.pointers);
    uint32_t nested = 0;
    for (uint32_t node = recomp_read32(cpu->fs_base); !resume && !chain_end(node);
         node = recomp_read32(node)) {
        check_registration(cpu, node, record->address);
        if (node == nested) {
            nested = 0;
            active_record->flags &= ~EXCEPTION_NESTED_CALL;
        }
        uint32_t handler = recomp_read32(node + 4);
        if (handler == g_unwind_marker) continue;
        if (handler == g_dispatch_marker) {
            uint32_t enclosing = recomp_read32(node + 8);
            if (enclosing > nested) nested = enclosing;
            active_record->flags |= EXCEPTION_NESTED_CALL;
            continue;
        }
        recomp_write32(dispatcher, 0);
        uint32_t result = call_handler(cpu, node, frame.record, frame.context,
                                       dispatcher, g_dispatch_marker);
        switch (result) {
        case CONTINUE_EXECUTION:
            resume = true;
            break;
        case CONTINUE_SEARCH:
            break;
        case NESTED_EXCEPTION: {
            uint32_t enclosing = recomp_read32(dispatcher);
            if (enclosing > nested) nested = enclosing;
            active_record->flags |= EXCEPTION_NESTED_CALL;
            break;
        }
        default:
            recomp_exception_fault(STATUS_INVALID_DISPOSITION, record->address,
                                   "invalid SEH handler disposition");
        }
    }
    if (!resume)
        resume = unhandled_filter(cpu, frame.pointers) == VECTORED_CONTINUE_EXECUTION;
    if (!resume) unhandled_exception(record);
    if (record->flags & EXCEPTION_NONCONTINUABLE) {
        if (record->code == STATUS_NONCONTINUABLE_EXCEPTION)
            unhandled_exception(record);
        ExceptionRecord nested_record = {
            .code = STATUS_NONCONTINUABLE_EXCEPTION, .flags = EXCEPTION_NONCONTINUABLE,
            .record = frame.record, .address = record->address,
        };
        dispatch_exception(cpu, &nested_record, return_esp);
        return;
    }
    if (context->eip != record->address)
        recomp_exception_fault(record->code, context->eip, "handler changed CONTEXT.Eip");
    restore_context(cpu, context);
}

WIN32_IMPORT(kernel32, RaiseException) {
    pthread_once(&g_markers_once, register_markers);
    ExceptionRecord record = {
        .code = ARG32(0), .flags = ARG32(1) & EXCEPTION_NONCONTINUABLE,
        .address = recomp_read32(cpu->esp),
    };
    uint32_t parameters = ARG32(3);
    if (parameters) {
        record.count = ARG32(2);
        if (record.count > 15) record.count = 15;
        memcpy(record.parameters, recomp_ptr(parameters), record.count * sizeof(uint32_t));
    }
    dispatch_exception(cpu, &record, cpu->esp + 20);
}

static void rtl_unwind(Cpu *cpu) {
    pthread_once(&g_markers_once, register_markers);
    uint32_t target = ARG32(0), record_address = ARG32(2), value = ARG32(3);
    uint32_t saved_esp = cpu->esp, site = recomp_read32(saved_esp);
    ExceptionContext saved;
    capture_context(cpu, &saved, site, saved_esp);
    uint32_t context = stack_space(cpu, sizeof(saved));
    memcpy(recomp_ptr(context), &saved, sizeof(saved));
    if (!record_address) {
        ExceptionRecord unwind_record = { .code = STATUS_UNWIND, .address = site };
        record_address = stack_space(cpu, sizeof(unwind_record));
        memcpy(recomp_ptr(record_address), &unwind_record, sizeof(unwind_record));
    }
    ExceptionRecord *record = recomp_ptr(record_address);
    record->flags |= EXCEPTION_UNWINDING | (target ? 0 : EXCEPTION_EXIT_UNWIND);
    uint32_t dispatcher = stack_space(cpu, 4);
    uint32_t node = recomp_read32(cpu->fs_base);
    while (node != target && !chain_end(node)) {
        check_registration(cpu, node, site);
        if (!chain_end(target) && target < node)
            recomp_exception_fault(STATUS_INVALID_UNWIND_TARGET, site, "SEH target below frame");
        uint32_t handler = recomp_read32(node + 4);
        uint32_t next = recomp_read32(node);
        if (handler == g_unwind_marker) {
            next = recomp_read32(node + 8);
            record->flags |= EXCEPTION_COLLIDED_UNWIND;
        } else if (handler != g_dispatch_marker) {
            recomp_write32(dispatcher, 0);
            uint32_t result = call_handler(cpu, node, record_address, context,
                                           dispatcher, g_unwind_marker);
            if (result == COLLIDED_UNWIND) {
                next = recomp_read32(dispatcher);
                record->flags |= EXCEPTION_COLLIDED_UNWIND;
            } else if (result != CONTINUE_SEARCH) {
                recomp_exception_fault(STATUS_INVALID_DISPOSITION, site,
                                       "invalid unwind handler disposition");
            }
        }
        if (!chain_end(next) && next <= node)
            recomp_exception_fault(STATUS_BAD_STACK, site, "unwind revisited a registration");
        recomp_write32(cpu->fs_base, next);
        node = next;
    }
    if (node != target && !chain_end(target))
        recomp_exception_fault(STATUS_INVALID_UNWIND_TARGET, site, "SEH target not on chain");
    restore_context(cpu, &saved);
    return_stdcall(cpu, value, 4);
}

WIN32_IMPORT(kernel32, RtlUnwind) { rtl_unwind(cpu); }
WIN32_IMPORT(ntdll, RtlUnwind) { rtl_unwind(cpu); }
