// Host implementations of the KERNEL32 imports, starting with everything the
// MSVC C runtime touches before main().
//
// Each function mirrors the documented contract, including the error codes the
// CRT branches on. Where Windows behaviour cannot be reproduced on Android the
// function reports that explicitly rather than returning a plausible lie,
// because a wrong success is far harder to debug than a clean failure.
#include "recomp_runtime.h"
#include "guest_thread.h"
#include "win32_abi.h"
#include "win32_archive.h"
#include "recomp_profile.h"
#include "win32_sync.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

uint32_t guest_alloc(uint32_t size);
uint32_t guest_alloc_zeroed(uint32_t size);
uint32_t guest_realloc(uint32_t addr, uint32_t size);
uint32_t guest_block_size(uint32_t addr);
int      guest_free(uint32_t addr);
extern uint32_t recomp_image_base;

// ---------------------------------------------------------------------------
// Last error
// ---------------------------------------------------------------------------
static _Thread_local uint32_t g_last_error;

uint32_t win32_get_last_error(void) { return g_last_error; }
void win32_set_last_error(uint32_t code) { g_last_error = code; }

WIN32_IMPORT(kernel32, GetLastError) {
    return_stdcall(cpu, g_last_error, 0);
}

WIN32_IMPORT(kernel32, SetLastError) {
    g_last_error = ARG32(0);
    return_stdcall_void(cpu, 1);
}

// ---------------------------------------------------------------------------
// Handles
// ---------------------------------------------------------------------------
// Pseudo-handles are small tagged integers. They are never dereferenced by the
// guest, only passed back to us, so a table is sufficient and avoids handing
// the guest a host pointer it could not store.
typedef enum {
    HANDLE_NONE = 0,
    HANDLE_FILE,
    HANDLE_STD,
    HANDLE_FIND,
    HANDLE_WAITABLE,
} HandleKind;

typedef struct {
    HandleKind kind;
    uint32_t   value;
    int        fd;
    void      *native;
    Win32WaitKind wait_kind;
} HandleSlot;

#define HANDLE_INDEX_BITS 12u
#define MAX_HANDLES (1u << HANDLE_INDEX_BITS)
#define HANDLE_INDEX_MASK (MAX_HANDLES - 1u)
#define HANDLE_BASE 0x40000000u

static HandleSlot g_handles[MAX_HANDLES];
static uint32_t g_next_handle;
static pthread_mutex_t g_handles_lock = PTHREAD_MUTEX_INITIALIZER;

#define INVALID_HANDLE_VALUE 0xFFFFFFFFu

static uint32_t handle_create(HandleKind kind, int fd, void *native, Win32WaitKind wait_kind) {
    pthread_mutex_lock(&g_handles_lock);
    uint32_t value = INVALID_HANDLE_VALUE;
    for (unsigned i = 0; i < MAX_HANDLES; ++i) {
        uint32_t index = g_next_handle++ & HANDLE_INDEX_MASK;
        HandleSlot *slot = &g_handles[index];
        if (slot->kind != HANDLE_NONE) continue;
        // Preserve the slot index and advance its generation on reuse.
        value = HANDLE_BASE | index | ((slot->value + MAX_HANDLES) & 0x0ffff000u);
        *slot = (HandleSlot){ kind, value, fd, native, wait_kind };
        break;
    }
    pthread_mutex_unlock(&g_handles_lock);
    return value;
}

// Caller holds g_handles_lock. HANDLE_NONE accepts any live handle type.
static HandleSlot *handle_get(uint32_t handle, HandleKind kind) {
    HandleSlot *slot = &g_handles[handle & HANDLE_INDEX_MASK];
    if (slot->value != handle || slot->kind == HANDLE_NONE) return NULL;
    if (kind != HANDLE_NONE && slot->kind != kind) return NULL;
    return slot;
}

// Accessors so the file implementation can share this one handle table
// instead of keeping a second one that CloseHandle would not know about.
uint32_t win32_handle_create_file(int fd) {
    return handle_create(HANDLE_FILE, fd, NULL, 0);
}

uint32_t win32_handle_create_archive(int fd, Win32Archive *archive) {
    return handle_create(HANDLE_FILE, fd, archive, 0);
}

int win32_handle_file(uint32_t handle, Win32Archive **archive) {
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(handle, HANDLE_NONE);
    int fd = slot ? slot->fd : -1;
    if (archive) {
        *archive = slot && slot->kind == HANDLE_FILE ? slot->native : NULL;
        if (*archive) win32_archive_retain(*archive);
    }
    pthread_mutex_unlock(&g_handles_lock);
    return fd;
}

int win32_handle_fd(uint32_t handle) { return win32_handle_file(handle, NULL); }

uint32_t win32_handle_create_find(void *dir) {
    return handle_create(HANDLE_FIND, -1, dir, 0);
}

void *win32_handle_find_dir(uint32_t handle) {
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(handle, HANDLE_FIND);
    void *dir = slot ? slot->native : NULL;
    pthread_mutex_unlock(&g_handles_lock);
    return dir;
}

void *win32_handle_close_find(uint32_t handle) {
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(handle, HANDLE_FIND);
    void *dir = slot ? slot->native : NULL;
    if (slot) slot->kind = HANDLE_NONE;
    pthread_mutex_unlock(&g_handles_lock);
    return dir;
}

uint32_t win32_handle_create_waitable(Win32Waitable *object, Win32WaitKind kind) {
    uint32_t value = handle_create(HANDLE_WAITABLE, -1, object, kind);
    return value == INVALID_HANDLE_VALUE ? 0 : value;
}

Win32Waitable *win32_handle_get_waitable(uint32_t handle, Win32WaitKind *kind) {
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(handle, HANDLE_WAITABLE);
    Win32Waitable *object = NULL;
    if (slot) {
        object = slot->native;
        *kind = slot->wait_kind;
        win32_waitable_retain(object);
    }
    pthread_mutex_unlock(&g_handles_lock);
    return object;
}

bool win32_close_handle(uint32_t handle) {
    HandleSlot closed = {0};
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(handle, HANDLE_NONE);
    if (slot && slot->kind != HANDLE_FIND) {
        closed = *slot;
        slot->kind = HANDLE_NONE;
    }
    pthread_mutex_unlock(&g_handles_lock);
    if (closed.kind == HANDLE_FILE) {
        win32_archive_release(closed.native);
        close(closed.fd);
    }
    if (closed.kind == HANDLE_WAITABLE) win32_waitable_release(closed.native);
    return closed.kind != HANDLE_NONE;
}

WIN32_IMPORT(kernel32, CloseHandle) {
    bool ok = win32_close_handle(ARG32(0));
    if (!ok) g_last_error = ERROR_INVALID_HANDLE;
    return_stdcall(cpu, ok, 1);
}

// ---------------------------------------------------------------------------
// Process and module
// ---------------------------------------------------------------------------
#define CURRENT_PROCESS_HANDLE 0xFFFFFFFFu

WIN32_IMPORT(kernel32, GetCurrentProcess) {
    return_stdcall(cpu, CURRENT_PROCESS_HANDLE, 0);
}

WIN32_IMPORT(kernel32, GetCurrentProcessId) {
    return_stdcall(cpu, (uint32_t)getpid(), 0);
}

WIN32_IMPORT(kernel32, GetCurrentThreadId) {
    return_stdcall(cpu, (uint32_t)gettid(), 0);
}

// The guest asks for its own module handle, which on Windows is the image
// base. Returning the real guest image base keeps resource lookups honest.
// A named module resolves through win32_module.c: a recompiled DLL by its real
// base, a system DLL the port provides by a pseudo handle, anything else not.
uint32_t win32_lookup_module(const char *path);
bool     win32_module_path(uint32_t handle, char *out, size_t out_size);

WIN32_IMPORT(kernel32, GetModuleHandleA) {
    uint32_t name = ARG32(0);
    if (name == 0) { return_stdcall(cpu, recomp_image_base, 1); return; }
    uint32_t handle = win32_lookup_module((const char *)recomp_ptr(name));
    if (!handle) g_last_error = ERROR_MOD_NOT_FOUND;
    return_stdcall(cpu, handle, 1);
}

WIN32_IMPORT(kernel32, GetModuleHandleW) {
    uint32_t name = ARG32(0);
    if (name == 0) { return_stdcall(cpu, recomp_image_base, 1); return; }
    char path[512];
    uint32_t i = 0;
    for (; i + 1 < sizeof(path); ++i) {
        uint16_t unit = recomp_read16(name + i * 2);
        if (!unit) break;
        path[i] = unit < 0x80 ? (char)unit : '?';
    }
    path[i] = '\0';
    uint32_t handle = win32_lookup_module(path);
    if (!handle) g_last_error = ERROR_MOD_NOT_FOUND;
    return_stdcall(cpu, handle, 1);
}

static uint32_t copy_ansi(uint32_t dest, uint32_t capacity, const char *text) {
    uint32_t length = (uint32_t)strlen(text);
    if (capacity == 0) return length;
    uint32_t copy = length < capacity - 1 ? length : capacity - 1;
    memcpy(recomp_ptr(dest), text, copy);
    recomp_write8(dest + copy, 0);
    return copy;
}

static uint32_t copy_wide(uint32_t dest, uint32_t capacity, const char *text) {
    uint32_t length = (uint32_t)strlen(text);
    if (capacity == 0) return length;
    uint32_t copy = length < capacity - 1 ? length : capacity - 1;
    for (uint32_t i = 0; i < copy; ++i)
        recomp_write16(dest + i * 2, (uint8_t)text[i]);
    recomp_write16(dest + copy * 2, 0);
    return copy;
}

// The guest derives its data folders from its own module path, so that path is
// always inside the guest root (see win32_file.c), never the Android path. A
// host path would be translated twice and point nowhere. Only the file name is
// taken from the host.
const char *win32_guest_root(void);
static char g_module_path[512] = "C:\\Zuma\\Zuma.exe";

void win32_set_module_path(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    snprintf(g_module_path, sizeof(g_module_path), "%s\\%s",
             win32_guest_root(), name);
}

const char *win32_exe_guest_path(void) { return g_module_path; }

// (hModule, lpFilename, nSize). NULL means the executable. On truncation
// Windows (Vista and later) writes nSize - 1 characters and a terminator,
// returns nSize and sets ERROR_INSUFFICIENT_BUFFER; callers that grow their
// buffer in a loop depend on exactly that.
static void module_file_name(Cpu *cpu, bool wide) {
    uint32_t handle = ARG32(0), buffer = ARG32(1), size = ARG32(2);
    char path[512];
    if (!win32_module_path(handle, path, sizeof(path))) {
        g_last_error = ERROR_MOD_NOT_FOUND;
        return_stdcall(cpu, 0, 3);
        return;
    }
    if (size == 0) {
        g_last_error = ERROR_INSUFFICIENT_BUFFER;
        return_stdcall(cpu, 0, 3);
        return;
    }
    uint32_t length = (uint32_t)strlen(path);
    uint32_t copied = wide ? copy_wide(buffer, size, path) : copy_ansi(buffer, size, path);
    if (copied < length) {
        g_last_error = ERROR_INSUFFICIENT_BUFFER;
        return_stdcall(cpu, size, 3);
        return;
    }
    g_last_error = ERROR_SUCCESS;
    return_stdcall(cpu, copied, 3);
}

WIN32_IMPORT(kernel32, GetModuleFileNameA) { module_file_name(cpu, false); }
WIN32_IMPORT(kernel32, GetModuleFileNameW) { module_file_name(cpu, true); }

WIN32_IMPORT(kernel32, ExitProcess) {
    recomp_exit_process(ARG32(0));
}

WIN32_IMPORT(kernel32, TerminateProcess) {
    if (ARG32(0) == CURRENT_PROCESS_HANDLE) recomp_exit_process(ARG32(1));
    win32_set_last_error(ERROR_INVALID_HANDLE);
    return_stdcall(cpu, 0, 2);
}

WIN32_IMPORT(kernel32, IsDebuggerPresent) {
    return_stdcall(cpu, 0, 0);
}

// The CRT queries CPU features to pick code paths. Reporting only the features
// the lifter models keeps the guest off paths we cannot execute.
WIN32_IMPORT(kernel32, IsProcessorFeaturePresent) {
    uint32_t feature = ARG32(0);
    // 0: floating point, 6: SSE, 10: SSE2, 12: SSE3, 36: SSE4.2, 39: AVX
    uint32_t present = (feature == 0 || feature == 6 || feature == 10) ? 1u : 0u;
    return_stdcall(cpu, present, 1);
}

WIN32_IMPORT(kernel32, SetErrorMode) {
    return_stdcall(cpu, 0, 1);
}

// ---------------------------------------------------------------------------
// Command line and environment
// ---------------------------------------------------------------------------
static uint32_t g_command_line_a = 0;
static uint32_t g_command_line_w = 0;

static uint32_t guest_command_line(bool wide) {
    char text[sizeof(g_module_path) + 2];
    snprintf(text, sizeof(text), "\"%s\"", g_module_path);
    uint32_t capacity = (uint32_t)strlen(text) + 1;
    uint32_t address = guest_alloc(wide ? 2 * capacity : capacity);
    if (address) {
        if (wide) copy_wide(address, capacity, text);
        else copy_ansi(address, capacity, text);
    }
    return address;
}

WIN32_IMPORT(kernel32, GetCommandLineA) {
    if (!g_command_line_a) g_command_line_a = guest_command_line(false);
    return_stdcall(cpu, g_command_line_a, 0);
}

WIN32_IMPORT(kernel32, GetCommandLineW) {
    if (!g_command_line_w) g_command_line_w = guest_command_line(true);
    return_stdcall(cpu, g_command_line_w, 0);
}

// The guest starts with an empty environment. Keep any variables it creates
// private to the guest process and visible to both CRTs.
typedef struct EnvironmentVar {
    struct EnvironmentVar *next;
    uint16_t *name, *value;
    uint32_t name_length, value_length;
} EnvironmentVar;

static EnvironmentVar *g_environment;
static pthread_mutex_t g_environment_lock = PTHREAD_MUTEX_INITIALIZER;

static uint16_t environment_char(uint32_t address, unsigned index, bool wide) {
    return wide ? recomp_read16(address + index * 2) : recomp_read8(address + index);
}

static uint16_t fold_environment_char(uint16_t unit) {
    return unit >= 'a' && unit <= 'z' ? unit - 'a' + 'A' : unit;
}

static EnvironmentVar **find_environment_var(uint32_t name, bool wide) {
    EnvironmentVar **link = &g_environment;
    for (; *link; link = &(*link)->next) {
        const EnvironmentVar *var = *link;
        unsigned i = 0;
        while (i < var->name_length &&
               fold_environment_char(environment_char(name, i, wide)) ==
               fold_environment_char(var->name[i])) ++i;
        if (i == var->name_length && !environment_char(name, i, wide)) break;
    }
    return link;
}

static void get_environment_var(Cpu *cpu, bool wide) {
    uint32_t name = ARG32(0), out = ARG32(1), capacity = ARG32(2), result = 0;
    uint32_t error = 203; // ERROR_ENVVAR_NOT_FOUND
    if (!name || !environment_char(name, 0, wide) || (!out && capacity)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 3);
        return;
    }
    pthread_mutex_lock(&g_environment_lock);
    const EnvironmentVar *var = *find_environment_var(name, wide);
    if (var) {
        result = var->value_length;
        error = ERROR_SUCCESS;
        if (capacity <= result) ++result;
        else if (wide) memcpy(recomp_ptr(out), var->value, (result + 1) * 2);
        else for (unsigned i = 0; i <= result; ++i)
            recomp_write8(out + i, var->value[i] <= 255 ? (uint8_t)var->value[i] : '?');
    }
    pthread_mutex_unlock(&g_environment_lock);
    win32_set_last_error(error);
    return_stdcall(cpu, result, 3);
}

WIN32_IMPORT(kernel32, GetEnvironmentVariableA) { get_environment_var(cpu, false); }
WIN32_IMPORT(kernel32, GetEnvironmentVariableW) { get_environment_var(cpu, true); }

WIN32_IMPORT(kernel32, GetEnvironmentStringsW) {
    pthread_mutex_lock(&g_environment_lock);
    unsigned units = g_environment ? 1 : 2;
    for (const EnvironmentVar *v = g_environment; v; v = v->next)
        units += v->name_length + v->value_length + 2;
    uint32_t block = guest_alloc_zeroed(2 * units);
    if (block) {
        uint32_t out = block;
        for (const EnvironmentVar *v = g_environment; v; v = v->next) {
            memcpy(recomp_ptr(out), v->name, v->name_length * 2);
            out += v->name_length * 2;
            recomp_write16(out, '=');
            memcpy(recomp_ptr(out + 2), v->value, (v->value_length + 1) * 2);
            out += (v->value_length + 2) * 2;
        }
    }
    pthread_mutex_unlock(&g_environment_lock);
    if (!block) win32_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    return_stdcall(cpu, block, 0);
}

WIN32_IMPORT(kernel32, FreeEnvironmentStringsW) {
    guest_free(ARG32(0));
    return_stdcall(cpu, 1, 1);
}

WIN32_IMPORT(kernel32, SetEnvironmentVariableW) {
    uint32_t name = ARG32(0), value = ARG32(1);
    unsigned n = 0, v = 0;
    while (name && recomp_read16(name + n * 2) && recomp_read16(name + n * 2) != '=') ++n;
    while (value && recomp_read16(value + v * 2)) ++v;
    if (!n || recomp_read16(name + n * 2) || n > 32766 || v > 32766) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 2);
        return;
    }
    EnvironmentVar *replacement = NULL;
    if (value) {
        replacement = malloc(sizeof(*replacement) + (n + v + 2) * 2);
        if (!replacement) {
            win32_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            return_stdcall(cpu, 0, 2);
            return;
        }
        uint16_t *key = (uint16_t *)(replacement + 1);
        *replacement = (EnvironmentVar){ .name = key, .name_length = n,
                                         .value = key + n + 1, .value_length = v };
        memcpy(replacement->name, recomp_ptr(name), (n + 1) * 2);
        memcpy(replacement->value, recomp_ptr(value), (v + 1) * 2);
    }
    pthread_mutex_lock(&g_environment_lock);
    EnvironmentVar **link = find_environment_var(name, true);
    EnvironmentVar *old = *link;
    if (replacement) {
        replacement->next = old ? old->next : NULL;
        *link = replacement;
    } else if (old) *link = old->next;
    pthread_mutex_unlock(&g_environment_lock);
    free(old);
    return_stdcall(cpu, 1, 2);
}

// STARTUPINFOW is 68 bytes on x86. Zeroing it with cb set is what a process
// started without redirected handles sees.
WIN32_IMPORT(kernel32, GetStartupInfoW) {
    uint32_t info = ARG32(0);
    memset(recomp_ptr(info), 0, 68);
    recomp_write32(info, 68);
    return_stdcall_void(cpu, 1);
}

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------
#define PROCESS_HEAP 0x00BEEF01u
#define HEAP_ZERO_MEMORY 0x00000008u

WIN32_IMPORT(kernel32, GetProcessHeap) {
    return_stdcall(cpu, PROCESS_HEAP, 0);
}

WIN32_IMPORT(kernel32, HeapAlloc) {
    recomp_boot_count(BOOT_HEAP_ALLOC, 1);
    uint32_t flags = ARG32(1), size = ARG32(2);
    uint32_t addr = (flags & HEAP_ZERO_MEMORY) ? guest_alloc_zeroed(size)
                                               : guest_alloc(size);
    if (!addr) g_last_error = ERROR_NOT_ENOUGH_MEMORY;
    return_stdcall(cpu, addr, 3);
}

WIN32_IMPORT(kernel32, HeapFree) {
    recomp_boot_count(BOOT_HEAP_FREE, 1);
    uint32_t ok = (uint32_t)guest_free(ARG32(2));
    if (!ok) g_last_error = ERROR_INVALID_PARAMETER;
    return_stdcall(cpu, ok, 3);
}

WIN32_IMPORT(kernel32, HeapReAlloc) {
    uint32_t flags = ARG32(1), addr = ARG32(2), size = ARG32(3);
    uint32_t previous = guest_block_size(addr);
    uint32_t fresh = guest_realloc(addr, size);
    if (fresh && (flags & HEAP_ZERO_MEMORY) && size > previous)
        memset(recomp_ptr(fresh + previous), 0, size - previous);
    if (!fresh) g_last_error = ERROR_NOT_ENOUGH_MEMORY;
    return_stdcall(cpu, fresh, 4);
}

WIN32_IMPORT(kernel32, HeapSize) {
    uint32_t size = guest_block_size(ARG32(2));
    // HeapSize returns (SIZE_T)-1, not zero, on failure. MSVC CRT checks
    // that sentinel before using the result as a buffer capacity.
    if (!size) g_last_error = ERROR_INVALID_PARAMETER;
    return_stdcall(cpu, size ? size : UINT32_MAX, 3);
}

// The guest uses Global* only for clipboard-style blocks; a plain allocation
// with a handle that is also the pointer is the documented GMEM_FIXED case.
WIN32_IMPORT(kernel32, GlobalAlloc) {
    uint32_t flags = ARG32(0), size = ARG32(1);
    uint32_t addr = (flags & 0x0040u) ? guest_alloc_zeroed(size)
                                      : guest_alloc(size);
    return_stdcall(cpu, addr, 2);
}

WIN32_IMPORT(kernel32, GlobalFree) {
    guest_free(ARG32(0));
    return_stdcall(cpu, 0, 1);
}

WIN32_IMPORT(kernel32, GlobalLock) {
    return_stdcall(cpu, ARG32(0), 1);
}

WIN32_IMPORT(kernel32, GlobalUnlock) {
    return_stdcall(cpu, 1, 1);
}

// ---------------------------------------------------------------------------
// Thread-local storage
// ---------------------------------------------------------------------------
#define MAX_TLS 1088
#define MAX_FLS 128

typedef struct { atomic_uint generation; uint32_t callback; } TlsSlot;
typedef struct { uint32_t generation, value; } TlsValue;
static TlsSlot tls_slots[MAX_TLS], fls_slots[MAX_FLS];
static _Thread_local TlsValue tls_values[MAX_TLS], fls_values[MAX_FLS];
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t alloc_tls(TlsSlot *slots, uint32_t count, uint32_t callback) {
    pthread_mutex_lock(&tls_lock);
    uint32_t index;
    for (index = 0; index < count; ++index) {
        uint32_t generation = atomic_load_explicit(&slots[index].generation, memory_order_relaxed);
        if (generation & 1) continue;
        slots[index].callback = callback;
        atomic_store_explicit(&slots[index].generation, generation + 1, memory_order_release);
        break;
    }
    pthread_mutex_unlock(&tls_lock);
    if (index < count) return index;
    g_last_error = ERROR_NOT_ENOUGH_MEMORY;
    return UINT32_MAX;
}

static void free_tls(Cpu *cpu, TlsSlot *slots, TlsValue *values, uint32_t count) {
    uint32_t index = ARG32(0), callback = 0, value = 0;
    bool ok = false;
    if (index < count) {
        pthread_mutex_lock(&tls_lock);
        uint32_t generation = atomic_load_explicit(&slots[index].generation, memory_order_relaxed);
        if (generation & 1) {
            if (values[index].generation == generation) {
                callback = slots[index].callback;
                value = values[index].value;
            }
            slots[index].callback = 0;
            atomic_store_explicit(&slots[index].generation, generation + 1, memory_order_release);
            ok = true;
        }
        pthread_mutex_unlock(&tls_lock);
    }
    if (callback && value) recomp_call_guest(cpu, callback, 1, &value);
    if (!ok) g_last_error = ERROR_INVALID_PARAMETER;
    return_stdcall(cpu, ok, 1);
}

static uint32_t tls_generation(TlsSlot *slots, uint32_t count, uint32_t index) {
    if (index < count) return atomic_load_explicit(&slots[index].generation, memory_order_acquire);
    return 0;
}

static void get_tls(Cpu *cpu, TlsSlot *slots, TlsValue *values, uint32_t count) {
    uint32_t index = ARG32(0), generation = tls_generation(slots, count, index);
    if (!(generation & 1)) {
        g_last_error = ERROR_INVALID_PARAMETER;
        return_stdcall(cpu, 0, 1);
        return;
    }
    g_last_error = ERROR_SUCCESS;
    return_stdcall(cpu, values[index].generation == generation ? values[index].value : 0, 1);
}

static void set_tls(Cpu *cpu, TlsSlot *slots, TlsValue *values, uint32_t count) {
    uint32_t index = ARG32(0), generation = tls_generation(slots, count, index);
    if (!(generation & 1)) {
        g_last_error = ERROR_INVALID_PARAMETER;
        return_stdcall(cpu, 0, 2);
        return;
    }
    values[index] = (TlsValue){generation, ARG32(1)};
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, TlsAlloc) {
    return_stdcall(cpu, alloc_tls(tls_slots, MAX_TLS, 0), 0);
}

WIN32_IMPORT(kernel32, TlsFree) {
    free_tls(cpu, tls_slots, tls_values, MAX_TLS);
}

WIN32_IMPORT(kernel32, TlsGetValue) {
    get_tls(cpu, tls_slots, tls_values, MAX_TLS);
}

WIN32_IMPORT(kernel32, TlsSetValue) {
    set_tls(cpu, tls_slots, tls_values, MAX_TLS);
}

WIN32_IMPORT(kernel32, FlsAlloc) {
    return_stdcall(cpu, alloc_tls(fls_slots, MAX_FLS, ARG32(0)), 1);
}

WIN32_IMPORT(kernel32, FlsFree) {
    free_tls(cpu, fls_slots, fls_values, MAX_FLS);
}

WIN32_IMPORT(kernel32, FlsGetValue) {
    get_tls(cpu, fls_slots, fls_values, MAX_FLS);
}

WIN32_IMPORT(kernel32, FlsSetValue) {
    set_tls(cpu, fls_slots, fls_values, MAX_FLS);
}

void win32_fls_cleanup(Cpu *cpu) {
    for (unsigned i = 0; i < MAX_FLS; ++i) {
        uint32_t value = fls_values[i].value;
        if (!value) continue;
        pthread_mutex_lock(&tls_lock);
        uint32_t generation = atomic_load_explicit(&fls_slots[i].generation, memory_order_relaxed);
        uint32_t callback = (generation == fls_values[i].generation) ? fls_slots[i].callback : 0;
        pthread_mutex_unlock(&tls_lock);
        fls_values[i].value = 0;
        if (callback) recomp_call_guest(cpu, callback, 1, &value);
    }
}

// ---------------------------------------------------------------------------
// Pointer encoding
// ---------------------------------------------------------------------------
// Windows XORs with a per-process cookie purely to harden stored function
// pointers. Identity is a valid implementation and keeps guest pointers
// readable in traces.
WIN32_IMPORT(kernel32, EncodePointer) {
    return_stdcall(cpu, ARG32(0), 1);
}

WIN32_IMPORT(kernel32, DecodePointer) {
    return_stdcall(cpu, ARG32(0), 1);
}

WIN32_IMPORT(kernel32, InitializeSListHead) {
    memset(recomp_ptr(ARG32(0)), 0, 8);
    return_stdcall_void(cpu, 1);
}

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------
// Windows FILETIME counts 100 ns ticks from 1601-01-01; the offset to the Unix
// epoch is 11644473600 seconds.
#define EPOCH_DIFFERENCE 116444736000000000ull

static void system_filetime(Cpu *cpu) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ticks = EPOCH_DIFFERENCE + (uint64_t)ts.tv_sec * 10000000ull +
                     (uint64_t)ts.tv_nsec / 100ull;
    uint32_t out = ARG32(0);
    recomp_write32(out, (uint32_t)ticks);
    recomp_write32(out + 4, (uint32_t)(ticks >> 32));
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, GetSystemTimeAsFileTime) { system_filetime(cpu); }
WIN32_IMPORT(kernel32, GetSystemTimePreciseAsFileTime) { system_filetime(cpu); }

WIN32_IMPORT(kernel32, GetTickCount) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t ms = (uint32_t)((uint64_t)ts.tv_sec * 1000ull +
                             (uint64_t)ts.tv_nsec / 1000000ull);
    return_stdcall(cpu, ms, 0);
}

WIN32_IMPORT(kernel32, QueryPerformanceFrequency) {
    // A 1 MHz timebase, matching the resolution actually delivered below.
    uint32_t out = ARG32(0);
    recomp_write32(out, 1000000u);
    recomp_write32(out + 4, 0u);
    return_stdcall(cpu, 1, 1);
}

WIN32_IMPORT(kernel32, QueryPerformanceCounter) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t us = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
    uint32_t out = ARG32(0);
    recomp_write32(out, (uint32_t)us);
    recomp_write32(out + 4, (uint32_t)(us >> 32));
    return_stdcall(cpu, 1, 1);
}

static void system_time(Cpu *cpu, bool utc) {
    time_t now = time(NULL);
    struct tm parts;
    if (utc) gmtime_r(&now, &parts);
    else localtime_r(&now, &parts);
    uint32_t out = ARG32(0);
    recomp_write16(out +  0, (uint16_t)(parts.tm_year + 1900));
    recomp_write16(out +  2, (uint16_t)(parts.tm_mon + 1));
    recomp_write16(out +  4, (uint16_t)parts.tm_wday);
    recomp_write16(out +  6, (uint16_t)parts.tm_mday);
    recomp_write16(out +  8, (uint16_t)parts.tm_hour);
    recomp_write16(out + 10, (uint16_t)parts.tm_min);
    recomp_write16(out + 12, (uint16_t)parts.tm_sec);
    recomp_write16(out + 14, 0);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, GetLocalTime) { system_time(cpu, false); }
WIN32_IMPORT(kernel32, GetSystemTime) { system_time(cpu, true); }

WIN32_IMPORT(kernel32, Sleep) {
    uint32_t ms = ARG32(0);
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    return_stdcall_void(cpu, 1);
}

// ---------------------------------------------------------------------------
// Standard handles and console output
// ---------------------------------------------------------------------------
#define STD_INPUT_HANDLE  0xFFFFFFF6u
#define STD_OUTPUT_HANDLE 0xFFFFFFF5u
#define STD_ERROR_HANDLE  0xFFFFFFF4u

WIN32_IMPORT(kernel32, GetStdHandle) {
    uint32_t which = ARG32(0);
    int fd = which == STD_INPUT_HANDLE ? 0 : which == STD_ERROR_HANDLE ? 2 : 1;
    uint32_t handle = handle_create(HANDLE_STD, fd, NULL, 0);
    return_stdcall(cpu, handle, 1);
}

WIN32_IMPORT(kernel32, SetStdHandle) {
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, GetFileType) {
    pthread_mutex_lock(&g_handles_lock);
    HandleSlot *slot = handle_get(ARG32(0), HANDLE_NONE);
    // 1: FILE_TYPE_DISK, 2: FILE_TYPE_CHAR
    uint32_t type = !slot ? 0 : slot->kind == HANDLE_STD ? 2u : 1u;
    pthread_mutex_unlock(&g_handles_lock);
    if (!type) g_last_error = ERROR_INVALID_HANDLE;
    return_stdcall(cpu, type, 1);
}

WIN32_IMPORT(kernel32, GetConsoleMode) {
    // No console is attached, which is what the CRT checks for.
    g_last_error = ERROR_INVALID_HANDLE;
    return_stdcall(cpu, 0, 2);
}

WIN32_IMPORT(kernel32, GetConsoleOutputCP) {
    return_stdcall(cpu, 437u, 0);
}

WIN32_IMPORT(kernel32, WriteConsoleW) {
    uint32_t text = ARG32(1), count = ARG32(2), written_out = ARG32(3);
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t unit = recomp_read16(text + i * 2);
        fputc(unit < 0x80 ? (int)unit : '?', stdout);
    }
    if (written_out) recomp_write32(written_out, count);
    return_stdcall(cpu, 1, 5);
}

WIN32_IMPORT(kernel32, ReadConsoleW) {
    if (ARG32(3)) recomp_write32(ARG32(3), 0);
    win32_set_last_error(ERROR_INVALID_HANDLE); // The process has no console.
    return_stdcall(cpu, 0, 5);
}

WIN32_IMPORT(kernel32, WriteFile) {
    recomp_boot_count(BOOT_WRITE, 1);
    uint32_t handle = ARG32(0), buffer = ARG32(1), count = ARG32(2);
    uint32_t written_out = ARG32(3);
    int fd = win32_handle_fd(handle);
    if (fd < 0) {
        g_last_error = ERROR_INVALID_HANDLE;
        return_stdcall(cpu, 0, 5);
        return;
    }
    ssize_t written = write(fd, guest_ptr(buffer), count);
    if (written < 0) {
        g_last_error = ERROR_ACCESS_DENIED;
        return_stdcall(cpu, 0, 5);
        return;
    }
    if (written_out) recomp_write32(written_out, (uint32_t)written);
    return_stdcall(cpu, 1, 5);
}

// ---------------------------------------------------------------------------
// Code pages and locale
// ---------------------------------------------------------------------------
// The installation ships Latin, Cyrillic and Thai text, but the guest selects
// its language from its own data files. Reporting the Windows-1252 ANSI page
// matches how the shipped strings were authored.
WIN32_IMPORT(kernel32, GetACP)   { return_stdcall(cpu, 1252u, 0); }
WIN32_IMPORT(kernel32, GetOEMCP) { return_stdcall(cpu,  437u, 0); }

WIN32_IMPORT(kernel32, IsValidCodePage) {
    uint32_t page = ARG32(0);
    uint32_t valid = (page == 1252u || page == 437u || page == 65001u) ? 1u : 0u;
    return_stdcall(cpu, valid, 1);
}

WIN32_IMPORT(kernel32, GetCPInfo) {
    uint32_t info = ARG32(1);
    // CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12]
    memset(recomp_ptr(info), 0, 18);
    recomp_write32(info, 1u);
    recomp_write8(info + 4, (uint8_t)'?');
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, MultiByteToWideChar) {
    uint32_t source = ARG32(2);
    int32_t source_len = (int32_t)ARG32(3);
    uint32_t dest = ARG32(4);
    int32_t dest_len = (int32_t)ARG32(5);

    if (!source || !source_len || dest_len < 0 || (dest_len && (!dest || dest == source))) {
        g_last_error = ERROR_INVALID_PARAMETER;
        return_stdcall(cpu, 0, 6);
        return;
    }
    uint32_t length = source_len < 0
        ? (uint32_t)strlen((const char *)recomp_ptr(source)) + 1u
        : (uint32_t)source_len;
    if (dest_len == 0) { return_stdcall(cpu, length, 6); return; }
    // Windows-1252 maps 0x00-0x7F directly; the 0x80-0x9F range differs from
    // Latin-1 but the shipped strings in that range are handled by the guest's
    // own localization tables, not here.
    // Windows writes the portion that fits before reporting a short buffer.
    // The game's string constructor leaves space for the NUL and appends it
    // itself, relying on this behavior for the rest of the string.
    uint32_t written = length < (uint32_t)dest_len ? length : (uint32_t)dest_len;
    for (uint32_t i = 0; i < written; ++i)
        recomp_write16(dest + i * 2, recomp_read8(source + i));
    if (written != length) g_last_error = ERROR_INSUFFICIENT_BUFFER;
    return_stdcall(cpu, written == length ? length : 0, 6);
}

WIN32_IMPORT(kernel32, WideCharToMultiByte) {
    uint32_t source = ARG32(2);
    int32_t source_len = (int32_t)ARG32(3);
    uint32_t dest = ARG32(4);
    int32_t dest_len = (int32_t)ARG32(5);

    if (!source || !source_len || dest_len < 0 || (dest_len && (!dest || dest == source))) {
        g_last_error = ERROR_INVALID_PARAMETER;
        return_stdcall(cpu, 0, 8);
        return;
    }
    uint32_t length = 0;
    if (source_len < 0) {
        while (recomp_read16(source + length * 2) != 0) ++length;
        ++length;
    } else {
        length = (uint32_t)source_len;
    }
    if (dest_len == 0) { return_stdcall(cpu, length, 8); return; }
    uint32_t written = length < (uint32_t)dest_len ? length : (uint32_t)dest_len;
    for (uint32_t i = 0; i < written; ++i) {
        uint16_t unit = recomp_read16(source + i * 2);
        recomp_write8(dest + i, unit < 0x100 ? (uint8_t)unit : (uint8_t)'?');
    }
    if (written != length) g_last_error = ERROR_INSUFFICIENT_BUFFER;
    return_stdcall(cpu, written == length ? length : 0, 8);
}

// ---------------------------------------------------------------------------
// Virtual memory
// ---------------------------------------------------------------------------
WIN32_IMPORT(kernel32, VirtualProtect) {
    // Every committed guest page is already readable and writable, and the
    // guest never executes from guest memory in this port: its code is the
    // recompiled ARM64 image. So a protection change has nothing to apply.
    uint32_t old_out = ARG32(3);
    if (old_out) recomp_write32(old_out, 0x04u);  // PAGE_READWRITE
    return_stdcall(cpu, 1, 4);
}

WIN32_IMPORT(kernel32, VirtualQuery) {
    uint32_t address = ARG32(0), info = ARG32(1), length = ARG32(2);
    if (length < 28) { return_stdcall(cpu, 0, 3); return; }
    // MEMORY_BASIC_INFORMATION for a committed, private, read-write region.
    memset(recomp_ptr(info), 0, 28);
    recomp_write32(info +  0, address & 0xFFFFF000u);  // BaseAddress
    recomp_write32(info +  4, address & 0xFFFFF000u);  // AllocationBase
    recomp_write32(info +  8, 0x04u);                  // AllocationProtect
    recomp_write32(info + 12, 0x1000u);                // RegionSize
    recomp_write32(info + 16, 0x1000u);                // State: MEM_COMMIT
    recomp_write32(info + 20, 0x04u);                  // Protect
    recomp_write32(info + 24, 0x20000u);               // Type: MEM_PRIVATE
    return_stdcall(cpu, 28, 3);
}

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------
WIN32_IMPORT(kernel32, lstrlenA) {
    uint32_t text = ARG32(0);
    uint32_t length = text ? (uint32_t)strlen((const char *)recomp_ptr(text)) : 0u;
    return_stdcall(cpu, length, 1);
}

WIN32_IMPORT(kernel32, lstrcpyA) {
    uint32_t dest = ARG32(0), source = ARG32(1);
    strcpy((char *)recomp_ptr(dest), (const char *)recomp_ptr(source));
    return_stdcall(cpu, dest, 2);
}

WIN32_IMPORT(kernel32, lstrcatA) {
    uint32_t dest = ARG32(0), source = ARG32(1);
    strcat((char *)recomp_ptr(dest), (const char *)recomp_ptr(source));
    return_stdcall(cpu, dest, 2);
}
