// Lets the guest call host code, and lets the host hand the guest COM objects.
//
// The guest acquires Direct3D, DirectSound and DirectInput interfaces and then
// calls through their vtables. A vtable is guest memory holding guest code
// addresses, so each host method is registered here and given a synthetic
// address that the dispatcher routes back to the host.
//
// Object layout handed to the guest, matching the C ABI that COM specifies:
//
//   object + 0   -> vtable address      (guest)
//   object + 4   -> host context index   (ours, opaque to the guest)
//
// Keeping the host context inside the guest object means a method can recover
// its own state from the `this` pointer the guest passes in, which is how
// every one of these interfaces is called.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

uint32_t guest_alloc_zeroed(uint32_t size);

#define MAX_THUNKS 4096

static RecompFn g_thunks[MAX_THUNKS];
static atomic_uint g_thunk_count;
static pthread_mutex_t g_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t recomp_host_thunk(RecompFn fn) {
    if (fn == NULL) return 0;
    // Reuse an existing thunk for the same function so that a method shared
    // between interfaces compares equal, as it would in a real DLL.
    pthread_mutex_lock(&g_thunk_lock);
    uint32_t count = atomic_load_explicit(&g_thunk_count, memory_order_relaxed);
    uint32_t index = 0;
    while (index < count && g_thunks[index] != fn) ++index;
    if (index >= MAX_THUNKS) {
        pthread_mutex_unlock(&g_thunk_lock);
        fprintf(stderr, "com_thunk: out of thunk slots\n");
        return 0;
    }
    if (index == count) {
        g_thunks[index] = fn;
        atomic_store_explicit(&g_thunk_count, count + 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_thunk_lock);
    return RECOMP_HOST_THUNK_BASE + index * 4u;
}

// ---------------------------------------------------------------------------
// Unresolved imports
// ---------------------------------------------------------------------------
// An import the runtime does not implement still gets a distinct callable
// address, so that calling it reports *which* import was reached instead of
// "unresolved guest address 0". The reporter cannot take arguments, so the
// lookup that resolves the address records which import it was; the call
// follows the lookup immediately on the same thread.
#define UNRESOLVED_IMPORT_BASE  0xF0080000u
#define MAX_UNRESOLVED_IMPORTS  2048u

typedef struct { char module[64]; char name[96]; } UnresolvedImport;
static UnresolvedImport  g_unresolved[MAX_UNRESOLVED_IMPORTS];
static atomic_uint       g_unresolved_count;
static __thread uint32_t g_unresolved_pending = 0;

void recomp_missing_import(const char *module, const char *name);

static void report_unresolved_import(Cpu *cpu) {
    (void)cpu;
    const UnresolvedImport *u = &g_unresolved[g_unresolved_pending];
    recomp_missing_import(u->module, u->name);
}

uint32_t recomp_unresolved_import_thunk(const char *module, const char *name) {
    pthread_mutex_lock(&g_thunk_lock);
    uint32_t count = atomic_load_explicit(&g_unresolved_count, memory_order_relaxed);
    if (count >= MAX_UNRESOLVED_IMPORTS) {
        pthread_mutex_unlock(&g_thunk_lock);
        return 0;
    }
    UnresolvedImport *u = &g_unresolved[count];
    snprintf(u->module, sizeof(u->module), "%s", module);
    snprintf(u->name, sizeof(u->name), "%s", name);
    atomic_store_explicit(&g_unresolved_count, count + 1, memory_order_release);
    pthread_mutex_unlock(&g_thunk_lock);
    return UNRESOLVED_IMPORT_BASE + 4u * count;
}

RecompFn recomp_host_lookup(uint32_t guest_addr) {
    if (guest_addr >= UNRESOLVED_IMPORT_BASE &&
        guest_addr < UNRESOLVED_IMPORT_BASE +
            4u * atomic_load_explicit(&g_unresolved_count, memory_order_acquire) &&
        (guest_addr & 3u) == 0) {
        g_unresolved_pending = (guest_addr - UNRESOLVED_IMPORT_BASE) / 4u;
        return report_unresolved_import;
    }
    if (guest_addr < RECOMP_HOST_THUNK_BASE ||
        guest_addr >= RECOMP_HOST_THUNK_LIMIT) return NULL;
    uint32_t offset = guest_addr - RECOMP_HOST_THUNK_BASE;
    if (offset & 3u) return NULL;
    uint32_t index = offset / 4u;
    return index < atomic_load_explicit(&g_thunk_count, memory_order_acquire) ? g_thunks[index] : NULL;
}

// ---------------------------------------------------------------------------
// Interfaces
// ---------------------------------------------------------------------------
// Builds a vtable in guest memory from an array of host methods. The order is
// the interface's declaration order, which COM fixes, so a method must never
// be inserted in the middle of one of these arrays.
uint32_t com_build_vtable(const RecompFn *methods, uint32_t count) {
    uint32_t table = guest_alloc_zeroed(count * 4u);
    if (!table) return 0;
    for (uint32_t i = 0; i < count; ++i)
        recomp_write32(table + i * 4u, recomp_host_thunk(methods[i]));
    return table;
}

// Creates an object with the given vtable and host context, plus `extra`
// bytes the caller may use for guest-visible fields.
uint32_t com_create_object(uint32_t vtable, uint32_t context, uint32_t extra) {
    uint32_t object = guest_alloc_zeroed(8u + extra);
    if (!object) return 0;
    recomp_write32(object, vtable);
    recomp_write32(object + 4u, context);
    return object;
}

uint32_t com_context(uint32_t object) {
    return object ? recomp_read32(object + 4u) : 0u;
}

// ---------------------------------------------------------------------------
// Reference counting
// ---------------------------------------------------------------------------
// Every COM interface begins with these three methods. The counts are tracked
// so that a premature release shows up here rather than as a later use of a
// freed object.
typedef struct {
    uint32_t refcount;
} ComHeader;

#define MAX_OBJECTS 1024
static ComHeader g_objects[MAX_OBJECTS];
static uint32_t  g_object_count = 1;   // index 0 means "no context"

uint32_t com_alloc_context(void) {
    if (g_object_count >= MAX_OBJECTS) return 0;
    uint32_t index = g_object_count++;
    g_objects[index].refcount = 1;
    return index;
}

// IUnknown::QueryInterface(this, riid, out)
void com_legacy_query_interface(Cpu *cpu) {
    uint32_t self = ARG32(0), out = ARG32(2);
    // Returning the same object for any requested interface would be a lie
    // that only breaks later. The guest asks for specific DirectX interfaces,
    // and each is created by its own factory call, so a query that reaches
    // here is a case the port has not implemented.
    if (out) recomp_write32(out, 0);
    (void)self;
    return_stdcall(cpu, 0x80004002u /* E_NOINTERFACE */, 3);
}

// IUnknown::AddRef(this)
void com_legacy_add_ref(Cpu *cpu) {
    uint32_t context = com_context(ARG32(0));
    uint32_t count = 0;
    if (context && context < g_object_count)
        count = ++g_objects[context].refcount;
    return_stdcall(cpu, count, 1);
}

// IUnknown::Release(this)
void com_legacy_release(Cpu *cpu) {
    uint32_t context = com_context(ARG32(0));
    uint32_t count = 0;
    if (context && context < g_object_count && g_objects[context].refcount)
        count = --g_objects[context].refcount;
    return_stdcall(cpu, count, 1);
}
