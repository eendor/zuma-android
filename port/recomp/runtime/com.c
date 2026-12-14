// Host COM objects: creation, lookup, reference counting, QueryInterface.
// See com.h for the object layout handed to the guest.
#include "com.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t guest_alloc_zeroed(uint32_t size);
int      guest_free(uint32_t addr);

typedef struct {
    ComClass *cls;        // NULL for a free slot
    void     *impl;
    uint32_t  refcount;
    uint32_t  object;     // guest address
    uint32_t  next_free;  // free-list link when cls == NULL
} ComSlot;

// Handle 0 is never used, so a zeroed guest object is never mistaken for a
// live one.
static ComSlot        *g_slots = NULL;
static uint32_t        g_slot_capacity = 0;
static uint32_t        g_slot_used = 1;
static uint32_t        g_free_head = 0;
static pthread_mutex_t g_com_lock = PTHREAD_MUTEX_INITIALIZER;

static const ComGuid kIID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

static uint32_t build_vtable(ComClass *cls) {
    uint32_t table = guest_alloc_zeroed(cls->method_count * 4u);
    if (!table) return 0;
    for (uint32_t i = 0; i < cls->method_count; ++i)
        recomp_write32(table + 4u * i, recomp_host_thunk(cls->methods[i]));
    return table;
}

uint32_t com_new(ComClass *cls, void *impl) {
    pthread_mutex_lock(&g_com_lock);
    if (!cls->vtable) cls->vtable = build_vtable(cls);
    uint32_t object = cls->vtable ? guest_alloc_zeroed(16u) : 0u;
    if (!object) {
        pthread_mutex_unlock(&g_com_lock);
        return 0;
    }

    uint32_t handle;
    if (g_free_head) {
        handle = g_free_head;
        g_free_head = g_slots[handle].next_free;
    } else {
        if (g_slot_used >= g_slot_capacity) {
            uint32_t capacity = g_slot_capacity ? g_slot_capacity * 2u : 4096u;
            ComSlot *grown = realloc(g_slots, capacity * sizeof(ComSlot));
            if (!grown) {
                guest_free(object);
                pthread_mutex_unlock(&g_com_lock);
                return 0;
            }
            memset(grown + g_slot_capacity, 0, (capacity - g_slot_capacity) * sizeof(ComSlot));
            g_slots = grown;
            g_slot_capacity = capacity;
        }
        handle = g_slot_used++;
    }
    g_slots[handle] = (ComSlot){ cls, impl, 1u, object, 0u };
    recomp_write32(object + 0u, cls->vtable);
    recomp_write32(object + 4u, handle);
    pthread_mutex_unlock(&g_com_lock);
    return object;
}

// Caller holds g_com_lock.
static ComSlot *slot_for(uint32_t object) {
    if (object < 0x10000u || object >= RECOMP_HOST_THUNK_BASE) return NULL;
    uint32_t handle = recomp_read32(object + 4u);
    if (handle == 0 || handle >= g_slot_used) return NULL;
    ComSlot *slot = &g_slots[handle];
    return (slot->cls && slot->object == object) ? slot : NULL;
}

void *com_impl(uint32_t object, const ComClass *cls) {
    pthread_mutex_lock(&g_com_lock);
    ComSlot *slot = slot_for(object);
    void *impl = (slot && (!cls || slot->cls == cls)) ? slot->impl : NULL;
    pthread_mutex_unlock(&g_com_lock);
    return impl;
}

const ComClass *com_class_of(uint32_t object) {
    pthread_mutex_lock(&g_com_lock);
    ComSlot *slot = slot_for(object);
    const ComClass *cls = slot ? slot->cls : NULL;
    pthread_mutex_unlock(&g_com_lock);
    return cls;
}

uint32_t com_add_ref(uint32_t object) {
    pthread_mutex_lock(&g_com_lock);
    ComSlot *slot = slot_for(object);
    uint32_t count = slot ? ++slot->refcount : 0u;
    pthread_mutex_unlock(&g_com_lock);
    return count;
}

uint32_t com_ref_count(uint32_t object) {
    pthread_mutex_lock(&g_com_lock);
    ComSlot *slot = slot_for(object);
    uint32_t count = slot ? slot->refcount : 0u;
    pthread_mutex_unlock(&g_com_lock);
    return count;
}

uint32_t com_release(uint32_t object) {
    pthread_mutex_lock(&g_com_lock);
    ComSlot *slot = slot_for(object);
    if (!slot || slot->refcount == 0) {
        pthread_mutex_unlock(&g_com_lock);
        return 0;
    }
    uint32_t count = --slot->refcount;
    ComClass *cls = slot->cls;
    void *impl = slot->impl;
    if (count == 0) {
        // Retire the slot before running the destructor, which may itself
        // release child objects and so re-enter this function.
        uint32_t handle = recomp_read32(object + 4u);
        slot->cls = NULL;
        slot->impl = NULL;
        slot->next_free = g_free_head;
        g_free_head = handle;
        recomp_write32(object + 0u, 0u);
        recomp_write32(object + 4u, 0u);
    }
    pthread_mutex_unlock(&g_com_lock);
    if (count == 0) {
        if (cls->destroy) cls->destroy(impl, object);
        guest_free(object);
    }
    return count;
}

int com_guid_equals(uint32_t guest_guid, const ComGuid *guid) {
    if (!guest_guid) return 0;
    return memcmp(recomp_ptr(guest_guid), guid, sizeof(ComGuid)) == 0;
}

// IUnknown::QueryInterface(this, REFIID riid, void **out)
void com_QueryInterface(Cpu *cpu) {
    uint32_t self = ARG32(0), riid = ARG32(1), out = ARG32(2);
    if (!out) { return_stdcall(cpu, E_POINTER, 3); return; }
    const ComClass *cls = com_class_of(self);
    int match = cls && com_guid_equals(riid, &kIID_IUnknown);
    for (uint32_t i = 0; cls && !match && cls->iids && cls->iids[i]; ++i)
        match = com_guid_equals(riid, cls->iids[i]);
    if (match) {
        com_add_ref(self);
        recomp_write32(out, self);
        return_stdcall(cpu, S_OK, 3);
    } else {
        recomp_write32(out, 0);
        return_stdcall(cpu, E_NOINTERFACE, 3);
    }
}

// IUnknown::AddRef(this)
void com_AddRef(Cpu *cpu) {
    return_stdcall(cpu, com_add_ref(ARG32(0)), 1);
}

// IUnknown::Release(this)
void com_Release(Cpu *cpu) {
    return_stdcall(cpu, com_release(ARG32(0)), 1);
}
