// Fault reporting, tracing and boot for the recompiled image.
#define _GNU_SOURCE
#include "recomp_runtime.h"
#include "recomp_modules.h"
#include "recomp_profile.h"
#include "guest_thread.h"
#include "win32_abi.h"
#include "win32_audio.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define LOG_TAG "recomp"
#define LOGI(...) recomp_android_log(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) recomp_android_log(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#else
#define LOGI(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)
#define LOGE(...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while (0)
#endif

// ---------------------------------------------------------------------------
// Stop reason
// ---------------------------------------------------------------------------
// The guest is entered inside a setjmp so that the first thing it needs which
// does not exist yet unwinds cleanly and is reported, instead of aborting the
// process with no context. That makes a single run enumerate the next piece of
// work rather than just failing.
typedef enum {
    STOP_NONE = 0,
    STOP_MISSING_IMPORT,
    STOP_NOT_LIFTED,
    STOP_UNRESOLVED,
    STOP_DIVIDE_ERROR,
    STOP_RETURNED,
    STOP_FAULT,
    STOP_EXITED,
} StopReason;

static _Thread_local sigjmp_buf g_thread_unwind;
static _Thread_local bool g_thread_running;
static _Thread_local bool g_main_thread;
static _Thread_local uint32_t g_thread_exit_code;
StopReason      recomp_stop_reason = STOP_NONE;
char            recomp_stop_detail[1536];

// ---------------------------------------------------------------------------
// Import call log
// ---------------------------------------------------------------------------
// With BR_TRACE_IMPORTS=1 Win32 imports record here (see WIN32_IMPORT). When the guest
// stops or exits, two views are printed:
//   * the most recent *significant* calls (high-frequency calls such as heap
//     and critical-section traffic are skipped) with their string arguments
//     and results: what the guest last asked the system for and what it got
//     back is usually the explanation for an init path giving up;
//   * every distinct import in order of first use, with call counts: a
//     timeline of which subsystems the guest reached at all.
#define IMPORT_LOG_SIZE   16384u
#define SIGNIFICANT_LOG_SIZE 512u
#define IMPORT_STATS_SIZE 1024u      // power of two, > distinct imports
#define IMPORT_NOTE_LEN   96
#define IMPORT_SAMPLE     8u         // keep early calls to otherwise unannotated imports

typedef enum {
    NOTE_END = 0,
    NOTE_ANSI,            // const char *
    NOTE_WIDE,            // const WCHAR *
    NOTE_ANSI_OR_ID,      // const char * or a 16-bit atom / ordinal / resource id
    NOTE_INT,             // plain 32-bit value
    NOTE_WNDCLASSA,       // WNDCLASSA *, print lpszClassName
    NOTE_WNDCLASSEXA,     // WNDCLASSEXA *, print lpszClassName
} NoteKind;

typedef struct {
    const char *name;
    struct { uint8_t index, kind; } args[3];
} NoteSpec;

static const NoteSpec kNoteSpecs[] = {
    { "kernel32!CreateFileA",              {{0, NOTE_ANSI}} },
    { "kernel32!CreateFileW",              {{0, NOTE_WIDE}} },
    { "kernel32!GetFileAttributesA",       {{0, NOTE_ANSI}} },
    { "kernel32!GetFileAttributesW",       {{0, NOTE_WIDE}} },
    { "kernel32!GetFileAttributesExA",     {{0, NOTE_ANSI}} },
    { "kernel32!GetFileAttributesExW",     {{0, NOTE_WIDE}} },
    { "kernel32!DeleteFileA",              {{0, NOTE_ANSI}} },
    { "kernel32!CopyFileA",                {{0, NOTE_ANSI}, {1, NOTE_ANSI}} },
    { "kernel32!CreateDirectoryA",         {{0, NOTE_ANSI}} },
    { "kernel32!CreateDirectoryExA",       {{0, NOTE_ANSI}, {1, NOTE_ANSI}} },
    { "kernel32!SetCurrentDirectoryA",     {{0, NOTE_ANSI}} },
    { "kernel32!FindFirstFileA",           {{0, NOTE_ANSI}} },
    { "kernel32!FindFirstFileExW",         {{0, NOTE_WIDE}} },
    { "kernel32!GetModuleHandleA",         {{0, NOTE_ANSI}} },
    { "kernel32!GetModuleHandleW",         {{0, NOTE_WIDE}} },
    { "kernel32!GetModuleHandleExW",       {{1, NOTE_WIDE}} },
    { "kernel32!LoadLibraryA",             {{0, NOTE_ANSI}} },
    { "kernel32!LoadLibraryW",             {{0, NOTE_WIDE}} },
    { "kernel32!LoadLibraryExA",           {{0, NOTE_ANSI}} },
    { "kernel32!LoadLibraryExW",           {{0, NOTE_WIDE}} },
    { "kernel32!GetProcAddress",           {{1, NOTE_ANSI_OR_ID}} },
    { "kernel32!GetPrivateProfileStringA", {{0, NOTE_ANSI}, {1, NOTE_ANSI}, {5, NOTE_ANSI}} },
    { "kernel32!GetPrivateProfileIntA",    {{0, NOTE_ANSI}, {1, NOTE_ANSI}, {3, NOTE_ANSI}} },
    { "kernel32!WritePrivateProfileStringA", {{0, NOTE_ANSI}, {1, NOTE_ANSI}, {2, NOTE_ANSI}} },
    { "kernel32!GetEnvironmentVariableA",  {{0, NOTE_ANSI}} },
    { "kernel32!GetEnvironmentVariableW",  {{0, NOTE_WIDE}} },
    { "kernel32!CreateMutexA",             {{2, NOTE_ANSI}} },
    { "kernel32!CreateEventA",             {{3, NOTE_ANSI}} },
    { "kernel32!OutputDebugStringA",       {{0, NOTE_ANSI}} },
    { "kernel32!OutputDebugStringW",       {{0, NOTE_WIDE}} },
    { "kernel32!ExitProcess",              {{0, NOTE_INT}} },
    { "kernel32!RaiseException",           {{0, NOTE_INT}} },
    { "kernel32!CreateThread",             {{2, NOTE_INT}} },
    { "msacm32!acmStreamOpen",             {{2, NOTE_INT}, {3, NOTE_INT}} },
    { "user32!RegisterClassA",             {{0, NOTE_WNDCLASSA}} },
    { "user32!RegisterClassExA",           {{0, NOTE_WNDCLASSEXA}} },
    { "user32!CreateWindowExA",            {{1, NOTE_ANSI_OR_ID}, {2, NOTE_ANSI}, {3, NOTE_INT}} },
    { "user32!FindWindowA",                {{0, NOTE_ANSI}, {1, NOTE_ANSI}} },
    { "user32!MessageBoxA",                {{1, NOTE_ANSI}, {2, NOTE_ANSI}} },
    { "user32!LoadImageA",                 {{1, NOTE_ANSI_OR_ID}} },
    { "user32!LoadCursorA",                {{1, NOTE_ANSI_OR_ID}} },
    { "user32!LoadIconA",                  {{1, NOTE_ANSI_OR_ID}} },
    { "user32!GetSystemMetrics",           {{0, NOTE_INT}} },
    { "user32!SystemParametersInfoA",      {{0, NOTE_INT}} },
    { "user32!ShowWindow",                 {{1, NOTE_INT}} },
    { "user32!PostMessageA",               {{1, NOTE_INT}} },
    { "user32!SendMessageA",               {{1, NOTE_INT}} },
    { "user32!PostQuitMessage",            {{0, NOTE_INT}} },
    { "advapi32!RegOpenKeyExA",            {{1, NOTE_ANSI}} },
    { "advapi32!RegCreateKeyExA",          {{1, NOTE_ANSI}} },
    { "advapi32!RegQueryValueExA",         {{1, NOTE_ANSI}} },
    { "advapi32!RegSetValueExA",           {{1, NOTE_ANSI}} },
    { "shell32!ShellExecuteA",             {{1, NOTE_ANSI}, {2, NOTE_ANSI}} },
    { "Device::Reset",                      {{1, NOTE_INT}} },
    { "Device::ResetEx",                    {{1, NOTE_INT}} },
};

typedef struct {
    const char     *name;          // string literal from WIN32_IMPORT: identity key
    uint64_t        count;
    uint64_t        first_seen;    // sequence number of the first call
    uint32_t        first_site;    // guest return address of the first call
    uint32_t        last_result;
    const NoteSpec *spec;
} ImportStats;

typedef struct {
    ImportStats *stats;
    uint32_t seq;
    uint64_t significant;
} PendingImport;

typedef struct {
    const ImportStats *stats;
    uint32_t return_address;
    uint32_t result;
    uint32_t returned;
    char     note[IMPORT_NOTE_LEN];
} ImportCall;

static ImportStats     g_import_stats[IMPORT_STATS_SIZE];
static PendingImport   g_import_log[IMPORT_LOG_SIZE];
static ImportCall      g_significant_log[SIGNIFICANT_LOG_SIZE];
static uint64_t        g_import_count = 0;
static uint64_t        g_significant_count = 0;
static pthread_mutex_t g_import_lock = PTHREAD_MUTEX_INITIALIZER;
bool recomp_trace_imports;

// Guest strings are read defensively: the log must never be the thing that
// faults. Anything outside the 2 GiB guest window or in the null page is
// printed as a raw value.
static int guest_string_ok(uint32_t addr) {
    return addr >= 0x10000u && addr < 0x80000000u;
}

static size_t append_note(char *out, size_t used, size_t size, const char *text) {
    if (used >= size) return used;
    int n = snprintf(out + used, size - used, "%s%s", used ? " | " : "", text);
    return n < 0 ? used : used + (size_t)n;
}

static void describe_argument(const Cpu *cpu, uint8_t index, uint8_t kind,
                              char *out, size_t size) {
    uint32_t value = recomp_read32(cpu->esp + 4u + 4u * index);
    if (kind == NOTE_WNDCLASSA || kind == NOTE_WNDCLASSEXA) {
        if (!guest_string_ok(value)) { snprintf(out, size, "%#x", value); return; }
        value = recomp_read32(value + (kind == NOTE_WNDCLASSA ? 36u : 40u));
        kind = NOTE_ANSI_OR_ID;
    }
    if (kind == NOTE_INT) { snprintf(out, size, "%#x", value); return; }
    if (value == 0) { snprintf(out, size, "(null)"); return; }
    if (kind == NOTE_ANSI_OR_ID && value < 0x10000u) { snprintf(out, size, "#%u", value); return; }
    if (!guest_string_ok(value)) { snprintf(out, size, "%#x", value); return; }
    size_t i = 0;
    out[i++] = '"';
    for (uint32_t k = 0; i + 2 < size && k < 200; ++k) {
        uint32_t ch = kind == NOTE_WIDE ? recomp_read16(value + 2u * k)
                                        : recomp_read8(value + k);
        if (ch == 0) break;
        out[i++] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    out[i++] = '"';
    out[i] = '\0';
}

static ImportStats *import_stats_for(const char *name) {
    uint32_t h = (uint32_t)(((uintptr_t)name >> 3) * 2654435761u) & (IMPORT_STATS_SIZE - 1);
    for (uint32_t probe = 0; probe < IMPORT_STATS_SIZE; ++probe) {
        ImportStats *s = &g_import_stats[(h + probe) & (IMPORT_STATS_SIZE - 1)];
        if (s->name == name) return s;
        if (s->name == NULL) {
            s->name = name;
            s->first_seen = g_import_count;
            for (size_t k = 0; k < sizeof(kNoteSpecs) / sizeof(kNoteSpecs[0]); ++k)
                if (strcmp(kNoteSpecs[k].name, name) == 0) { s->spec = &kNoteSpecs[k]; break; }
            return s;
        }
    }
    return &g_import_stats[0];   // table full: stats merge, the log still works
}

uint32_t recomp_import_enter(const char *name, const Cpu *cpu) {
    pthread_mutex_lock(&g_import_lock);
    ImportStats *s = import_stats_for(name);
    uint32_t seq = (uint32_t)g_import_count;
    uint32_t site = recomp_read32(cpu->esp);
    if (!s->count++) s->first_site = site;
    PendingImport *pending = &g_import_log[seq % IMPORT_LOG_SIZE];
    *pending = (PendingImport){ s, seq, UINT64_MAX };
    if (s->spec || s->count <= IMPORT_SAMPLE) {
        pending->significant = g_significant_count++;
        ImportCall *c = &g_significant_log[pending->significant % SIGNIFICANT_LOG_SIZE];
        *c = (ImportCall){ .stats = s, .return_address = site };
        if (s->spec) {
            size_t used = 0;
            for (int k = 0; k < 3 && s->spec->args[k].kind != NOTE_END; ++k) {
                char text[IMPORT_NOTE_LEN];
                describe_argument(cpu, s->spec->args[k].index, s->spec->args[k].kind,
                                  text, sizeof(text));
                used = append_note(c->note, used, sizeof(c->note), text);
            }
        }
    }
    ++g_import_count;
    pthread_mutex_unlock(&g_import_lock);
    return seq;
}

void recomp_import_leave(uint32_t seq, uint32_t result) {
    pthread_mutex_lock(&g_import_lock);
    PendingImport *pending = &g_import_log[seq % IMPORT_LOG_SIZE];
    if (pending->seq == seq) {
        pending->stats->last_result = result;
        if (pending->significant != UINT64_MAX &&
            g_significant_count - pending->significant <= SIGNIFICANT_LOG_SIZE) {
            ImportCall *c = &g_significant_log[pending->significant % SIGNIFICANT_LOG_SIZE];
            c->result = result;
            c->returned = 1;
        }
    }
    pthread_mutex_unlock(&g_import_lock);
}

static int compare_first_seen(const void *a, const void *b) {
    const ImportStats *x = *(const ImportStats *const *)a, *y = *(const ImportStats *const *)b;
    return x->first_seen < y->first_seen ? -1 : x->first_seen > y->first_seen;
}

static void dump_import_log(unsigned want) {
    pthread_mutex_lock(&g_import_lock);
    uint64_t recent = g_significant_count;
    if (want > SIGNIFICANT_LOG_SIZE) want = SIGNIFICANT_LOG_SIZE;
    if (want > recent) want = (unsigned)recent;
    LOGI("last %u significant of %llu import calls (call site, import, arguments -> result):",
         want, (unsigned long long)g_import_count);
    for (uint64_t i = recent - want; i < recent; ++i) {
        const ImportCall *c = &g_significant_log[i % SIGNIFICANT_LOG_SIZE];
        if (c->returned)
            LOGI("  %08x  %-32s %s -> %08x", c->return_address, c->stats->name, c->note, c->result);
        else
            LOGI("  %08x  %-32s %s (did not return)", c->return_address, c->stats->name, c->note);
    }

    static const ImportStats *order[IMPORT_STATS_SIZE];
    unsigned n = 0;
    for (unsigned i = 0; i < IMPORT_STATS_SIZE; ++i)
        if (g_import_stats[i].name) order[n++] = &g_import_stats[i];
    qsort(order, n, sizeof(order[0]), compare_first_seen);
    LOGI("%u distinct imports in order of first use (first call #, first call site, calls, last result):", n);
    for (unsigned i = 0; i < n; ++i)
        LOGI("  #%-8llu %08x  %-36s %9llu  -> %08x",
             (unsigned long long)order[i]->first_seen, order[i]->first_site, order[i]->name,
              (unsigned long long)order[i]->count, order[i]->last_result);
    pthread_mutex_unlock(&g_import_lock);
}

static _Noreturn void stop(StopReason reason, const char *fmt, ...) {
    char detail[sizeof(recomp_stop_detail)];
    va_list args;
    va_start(args, fmt);
    vsnprintf(detail, sizeof(detail), fmt, args);
    va_end(args);
    if (g_main_thread) {
        snprintf(recomp_stop_detail, sizeof(recomp_stop_detail), "%s", detail);
        recomp_stop_reason = reason;
    }
    LOGE("%s", detail);
    if (g_thread_running) siglongjmp(g_thread_unwind, 1);
    abort();
}

_Noreturn void recomp_exit_thread(uint32_t code) {
    g_thread_exit_code = code;
    if (g_thread_running) siglongjmp(g_thread_unwind, 2);
    abort();
}

_Noreturn void recomp_exit_process(uint32_t code) {
    if (g_main_thread) {
        recomp_stop_reason = STOP_EXITED;
        snprintf(recomp_stop_detail, sizeof(recomp_stop_detail), "ExitProcess(%u)", code);
    }
    recomp_exit_thread(code);
}

// ---------------------------------------------------------------------------
// Memory faults
// ---------------------------------------------------------------------------
// A wild guest pointer lands on a PROT_NONE page of the 4 GiB reservation and
// raises SIGSEGV. Without this the process just dies. With it, the fault is
// reported as a guest address, attributed to the recompiled function it
// happened in (the fn_<address> symbols are exported for dladdr), and the
// guest registers are captured, then execution unwinds to the boot harness.
// One Cpu per guest thread, so the pointer is thread-local.
static __thread Cpu *g_active_cpu;

Cpu *recomp_current_cpu(void) { return g_active_cpu; }
void recomp_set_current_cpu(Cpu *cpu) { g_active_cpu = cpu; }

// ---------------------------------------------------------------------------
// Host -> guest calls
// ---------------------------------------------------------------------------
// Calls guest code the way a Win32 API calls back into the application
// (window procedures, enumeration callbacks, thread entry points): arguments
// are pushed right to left, then a return address. The recompiled `ret`
// returns to us through the host call stack, so the pushed address is never
// executed; it is a recognisable value for stack dumps. The stack pointer is
// restored afterwards, which is correct whether the callee is stdcall (pops
// its arguments) or cdecl (leaves them). Callee-saved registers are preserved
// by the guest itself; eax/ecx/edx are clobbered exactly as the real API
// would clobber them.
#define RECOMP_CALLBACK_RETURN 0xF00FFFF0u

uint32_t recomp_call_guest(Cpu *cpu, uint32_t target, unsigned argc, const uint32_t *args) {
    uint32_t saved_esp = cpu->esp;
    for (unsigned i = argc; i-- > 0;) {
        cpu->esp -= 4u;
        recomp_write32(cpu->esp, args[i]);
    }
    cpu->esp -= 4u;
    recomp_write32(cpu->esp, RECOMP_CALLBACK_RETURN);
    RecompFn fn = recomp_lookup(target);
    fn(cpu);
    cpu->esp = saved_esp;
    return cpu->eax;
}

_Noreturn void recomp_resume(Cpu *cpu, uint32_t target) {
    RecompFrame *frame = cpu->eh_frames;
    while (frame && frame->entry_esp <= cpu->ebp) frame = frame->prev;
    if (!frame || frame->guest_ebp != cpu->ebp) {
        stop(STOP_FAULT, "exception transfer to %08x: ebp=%08x, frame %08x expects ebp=%08x",
             target, cpu->ebp, frame ? frame->fn : 0, frame ? frame->guest_ebp : 0);
    }
    cpu->eh_frames = frame;
    cpu->eh_resume = target;
    _longjmp(frame->jb, 1);
}

// Names the symbol containing pc. When the dynamic symbol table cannot, falls
// back to the offset within the loaded module, which can be resolved offline
// with llvm-symbolizer or nm against the unstripped binary.
static const char *symbol_for(uintptr_t pc, uintptr_t *offset) {
    static _Thread_local char fallback[2][64];
    static _Thread_local int slot;
    Dl_info info;
    if (dladdr((void *)pc, &info)) {
        if (info.dli_sname) {
            *offset = pc - (uintptr_t)info.dli_saddr;
            return info.dli_sname;
        }
        char *text = fallback[slot ^= 1];
        snprintf(text, sizeof(fallback[0]), "module+%#lx",
                 (unsigned long)(pc - (uintptr_t)info.dli_fbase));
        *offset = 0;
        return text;
    }
    char *text = fallback[slot ^= 1];
    snprintf(text, sizeof(fallback[0]), "pc=%#lx", (unsigned long)pc);
    *offset = 0;
    return text;
}

static void on_fault(int signo, siginfo_t *info, void *context) {
    uintptr_t fault = (uintptr_t)info->si_addr;
    uintptr_t base = (uintptr_t)recomp_mem_base;
    uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__)
    ucontext_t *uc = (ucontext_t *)context;
    pc = (uintptr_t)uc->uc_mcontext.pc;
    lr = (uintptr_t)uc->uc_mcontext.regs[30];
#else
    (void)context;
#endif
    uintptr_t pc_off, lr_off;
    const char *pc_sym = symbol_for(pc, &pc_off);
    const char *lr_sym = symbol_for(lr, &lr_off);

    char where[96];
    if (base && fault >= base && fault - base < RECOMP_GUEST_SIZE) {
        snprintf(where, sizeof(where), "guest address %#010x",
                 (uint32_t)(fault - base));
    } else {
        snprintf(where, sizeof(where), "host address %p", (void *)fault);
    }

    const Cpu *c = g_active_cpu;
    if (c) {
        // Guest backtrace from the saved-ebp chain. The guest stack holds the
        // real x86 return addresses, so this names the guest call path even
        // though the host frames are recompiled code.
        char trace[512] = "";
        size_t used = 0;
        for (int i = 0; i < 10 && used < sizeof(trace); ++i)
            used += (size_t)snprintf(trace + used, sizeof(trace) - used, " [%08x]",
                                     recomp_read32(c->esp + 4u * i));
        uint32_t frame = c->ebp;
        uint32_t low = recomp_read32(c->fs_base + 8);
        uint32_t high = recomp_read32(c->fs_base + 4);
        for (int depth = 0; depth < 12; ++depth) {
            if (frame < low || frame > high - 8 || (frame & 3)) break;
            uint32_t ret = recomp_read32(frame + 4);
            used += (size_t)snprintf(trace + used, sizeof(trace) - used, " %08x", ret);
            if (used >= sizeof(trace)) break;
            uint32_t next = recomp_read32(frame);
            if (next <= frame) break;   // frames only move up the stack
            frame = next;
        }
        stop(STOP_FAULT,
             "%s on %s in %s+%#lx (called from %s+%#lx) "
             "eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x"
             " | guest return addresses:%s",
             signo == SIGBUS ? "SIGBUS" : "SIGSEGV", where,
             pc_sym, (unsigned long)pc_off, lr_sym, (unsigned long)lr_off,
             c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, trace);
    }
    stop(STOP_FAULT, "%s on %s in %s+%#lx",
         signo == SIGBUS ? "SIGBUS" : "SIGSEGV", where, pc_sym, (unsigned long)pc_off);
}

static void install_fault_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}

bool recomp_run_thread(Cpu *cpu, GuestThreadEntry entry, void *arg, uint32_t *exit_code) {
    // A host stack overflow must still have enough stack to report itself.
    uint8_t alt[64 * 1024];
    stack_t old_stack;
    stack_t stack = { .ss_sp = alt, .ss_size = sizeof(alt) };
    bool installed = sigaltstack(&stack, &old_stack) == 0;
    g_active_cpu = cpu;
    uint32_t code = UINT32_MAX;
    g_thread_running = true;
    int state = sigsetjmp(g_thread_unwind, 1);
    if (state == 0) code = entry(cpu, arg);
    else if (state == 2) code = g_thread_exit_code;
    if (state) recomp_leave_loader();
    cpu->eh_frames = NULL;
    g_thread_running = false;
    g_active_cpu = NULL;
    if (installed) sigaltstack(&old_stack, NULL);
    if (exit_code) *exit_code = code;
    return state != 1;
}

// ---------------------------------------------------------------------------
// Execution trace
// ---------------------------------------------------------------------------
#define TRACE_SIZE 1024
static _Thread_local uint32_t g_trace[TRACE_SIZE];
static _Thread_local size_t   g_trace_head;
static _Thread_local uint64_t g_trace_total;

void recomp_trace(uint32_t guest_addr) {
    if (!recomp_trace_imports) return;
    g_trace[g_trace_head] = guest_addr;
    g_trace_head = (g_trace_head + 1) % TRACE_SIZE;
    ++g_trace_total;
}

// For a hang: the calls leading up to it, on request.
void recomp_dump_imports(void) {
    if (recomp_trace_imports) dump_import_log(250);
}

void recomp_dump_trace(size_t count) {
    if (count > TRACE_SIZE) count = TRACE_SIZE;
    if (count > g_trace_total) count = (size_t)g_trace_total;
    LOGI("last %zu of %llu traced guest calls:", count,
         (unsigned long long)g_trace_total);
    for (size_t i = count; i > 0; --i) {
        size_t index = (g_trace_head + TRACE_SIZE - i) % TRACE_SIZE;
        LOGI("  %#010x", g_trace[index]);
    }
}

// ---------------------------------------------------------------------------
// Faults
// ---------------------------------------------------------------------------
void recomp_missing_import(const char *module, const char *name) {
    stop(STOP_MISSING_IMPORT, "unimplemented import %s!%s", module, name);
}

_Noreturn void recomp_not_lifted(Cpu *cpu, uint32_t guest_addr, const char *text) {
    (void)cpu;
    stop(STOP_NOT_LIFTED, "instruction not lifted at %#010x: %s",
         guest_addr, text ? text : "?");
}

// Describes where the guest is: registers, the top stack words (for a call,
// [esp] is the return address just pushed, i.e. the call site + length) and
// the saved-ebp chain of return addresses.
static void guest_context(char *out, size_t size) {
    const Cpu *c = g_active_cpu;
    out[0] = '\0';
    if (!c) return;
    uint32_t low = recomp_read32(c->fs_base + 8);
    uint32_t high = recomp_read32(c->fs_base + 4);
    size_t used = (size_t)snprintf(out, size,
        " eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x | stack:",
        c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    for (uint32_t i = 0; i < 8 && used < size; ++i) {
        uint32_t a = c->esp + i * 4;
        if (a < low || a > high - 4) break;
        used += (size_t)snprintf(out + used, size - used, " %08x", recomp_read32(a));
    }
    if (used < size) used += (size_t)snprintf(out + used, size - used, " | ebp chain:");
    uint32_t frame = c->ebp;
    for (int depth = 0; depth < 12 && used < size; ++depth) {
        if (frame < low || frame > high - 8 || (frame & 3)) break;
        used += (size_t)snprintf(out + used, size - used, " %08x", recomp_read32(frame + 4));
        uint32_t next = recomp_read32(frame);
        if (next <= frame) break;
        frame = next;
    }
}

_Noreturn void recomp_unresolved(uint32_t guest_addr, const char *context) {
    char where[768];
    guest_context(where, sizeof(where));
    stop(STOP_UNRESOLVED, "unresolved guest address %#010x (%s)%s",
         guest_addr, context ? context : "?", where);
}

_Noreturn void recomp_exception_fault(uint32_t code, uint32_t address, const char *detail) {
    char where[768];
    guest_context(where, sizeof(where));
    stop(STOP_FAULT, "guest exception %08x at %08x: %s%s", code, address, detail, where);
}

_Noreturn void recomp_divide_error(Cpu *cpu) {
    (void)cpu;
    stop(STOP_DIVIDE_ERROR, "guest divide by zero");
}

void recomp_breakpoint(Cpu *cpu, uint32_t guest_addr) {
    (void)cpu;
    LOGE("guest int3 at %#010x", guest_addr);
}

// ---------------------------------------------------------------------------
// x87 rounding
// ---------------------------------------------------------------------------
double recomp_f2i(double value, const Cpu *cpu) {
    // Bits 10-11 of the control word select the rounding mode. MSVC switches
    // to truncate around integer casts, so honouring this is required for a
    // deterministic simulation rather than a nicety.
    switch ((cpu->fpu_control >> 10) & 3) {
        case 0: return nearbyint(value);  // round to nearest, ties to even
        case 1: return floor(value);
        case 2: return ceil(value);
        default: return trunc(value);
    }
}

// ---------------------------------------------------------------------------
// Boot
// ---------------------------------------------------------------------------
int      recomp_reserve_address_space(void);
int      recomp_load_pe(const char *path);
extern uint32_t recomp_image_base;
extern uint32_t recomp_entry_point;
extern const size_t kRecompDispatchCount;
void win32_shutdown_timers(void);

static Cpu g_cpu;

const char *recomp_stop_reason_name(void) {
    switch (recomp_stop_reason) {
        case STOP_NONE:           return "still running";
        case STOP_MISSING_IMPORT: return "missing import";
        case STOP_NOT_LIFTED:     return "instruction not lifted";
        case STOP_UNRESOLVED:     return "unresolved address";
        case STOP_DIVIDE_ERROR:   return "divide error";
        case STOP_RETURNED:       return "guest entry returned";
        case STOP_FAULT:          return "memory fault";
        case STOP_EXITED:         return "guest exited";
        default:                  return "unknown";
    }
}

static uint32_t run_main(Cpu *cpu, void *arg) {
    (void)arg;
    // DLL_PROCESS_ATTACH: recompiled DLLs (DllMain, CRT initialisers), then
    // the executable's TLS callbacks.
    recomp_boot_mark("guest-attach-start");
    if (!recomp_attach_process(cpu)) {
        recomp_stop_reason = STOP_EXITED;
        snprintf(recomp_stop_detail, sizeof(recomp_stop_detail),
                 "a guest DLL failed DLL_PROCESS_ATTACH");
        return 1;
    }
    recomp_boot_mark("guest-attach-return");
    uint32_t code = recomp_call_guest(cpu, recomp_entry_point, 0, NULL);
    recomp_notify_tls(cpu, 0);  // DLL_PROCESS_DETACH
    return code;
}

// Loads the image and runs the guest from its entry point until it stops.
// Returns 0 if the guest ran to completion, 1 if it stopped early; either way
// recomp_stop_reason and recomp_stop_detail describe the outcome.
int recomp_boot(const char *exe_path) {
    recomp_stop_reason = STOP_NONE;
    recomp_stop_detail[0] = '\0';
    const char *trace = getenv("BR_TRACE_IMPORTS");
    recomp_trace_imports = trace && strcmp(trace, "1") == 0;
    recomp_boot_profile_begin();

    LOGI("recompiled image: %zu functions", kRecompDispatchCount);

    extern const char *recomp_pe_last_error(void);
    if (recomp_load_pe(exe_path) != 0) {
        const char *err = recomp_pe_last_error();
        if (err && err[0]) {
            snprintf(recomp_stop_detail, sizeof(recomp_stop_detail), "%s", err);
        } else {
            snprintf(recomp_stop_detail, sizeof(recomp_stop_detail),
                     "could not load %s", exe_path);
        }
        return 1;
    }
    LOGI("loaded %s at %#010x, entry %#010x",
         exe_path, recomp_image_base, recomp_entry_point);
    recomp_boot_mark("exe-loaded");
    if (recomp_load_guest_modules(exe_path) != 0) {
        const char *err = recomp_pe_last_error();
        if (err && err[0]) {
            snprintf(recomp_stop_detail, sizeof(recomp_stop_detail), "%s", err);
        } else {
            snprintf(recomp_stop_detail, sizeof(recomp_stop_detail),
                     "could not load the recompiled DLLs next to %s", exe_path);
        }
        return 1;
    }
    recomp_boot_mark("dll-images-loaded");

    if (recomp_init_thread(&g_cpu, 0, true) != 0) {
        snprintf(recomp_stop_detail, sizeof(recomp_stop_detail),
                 "could not set up the guest stack");
        return 1;
    }

    install_fault_handler();
    g_main_thread = true;
    uint32_t code;
    bool finished = recomp_run_thread(&g_cpu, run_main, NULL, &code);
    win32_shutdown_timers();
        if (finished && recomp_stop_reason == STOP_NONE) {
        recomp_stop_reason = STOP_RETURNED;
        snprintf(recomp_stop_detail, sizeof(recomp_stop_detail),
                 "guest entry returned with eax=%#010x", code);
    }
    g_main_thread = false;

    LOGI("stopped: %s -- %s", recomp_stop_reason_name(), recomp_stop_detail);
    if (recomp_trace_imports) {
        dump_import_log(250);
        recomp_dump_trace(32);
    }
    return finished && code == 0 ? 0 : 1;
}

const char *recomp_stop_detail_text(void) { return recomp_stop_detail; }
