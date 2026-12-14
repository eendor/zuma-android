// COM objects implemented by the host and handed to the guest.
//
// The guest obtains DirectX interfaces from factory imports (Direct3DCreate9,
// DirectSoundCreate, DirectInput8Create, CreateDXGIFactory) and then calls
// through their vtables with `call [vtable + n]`. A vtable is therefore guest
// memory full of guest code addresses; each host method gets a synthetic
// address that the dispatcher routes back to the host (see com_thunk.c).
//
// Guest object layout, which is all the guest ever dereferences:
//
//   object + 0   vtable address (guest)
//   object + 4   handle into the host object table (opaque to the guest)
//
// A method recovers its host state from the `this` pointer the guest passes
// as the first stack argument with com_impl(). Reference counting and
// QueryInterface are shared by every class: QueryInterface answers with the
// same object for every IID the class lists, which matches how DirectX
// objects behave (IDirect3DTexture9 is also an IDirect3DBaseTexture9 and an
// IDirect3DResource9, and the same pointer is returned for each).
#ifndef RECOMP_COM_H
#define RECOMP_COM_H

#include "win32_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t data1;
    uint16_t data2, data3;
    uint8_t  data4[8];
} ComGuid;

typedef struct ComClass {
    const char     *name;            // interface name, used in logs
    const RecompFn *methods;         // full vtable in declaration order
    uint32_t        method_count;
    const ComGuid  *const *iids;     // NULL-terminated; IUnknown is implied
    void          (*destroy)(void *impl, uint32_t object);  // last Release
    uint32_t        vtable;          // guest vtable, built on first use
} ComClass;

// Creates an object with refcount 1 and returns its guest address (0 on
// failure). `impl` is owned by the caller's class: `destroy` frees it.
uint32_t com_new(ComClass *cls, void *impl);

// The host state behind a guest object, or NULL if `object` is not a live
// host object of class `cls` (pass NULL to accept any class).
void *com_impl(uint32_t object, const ComClass *cls);

// The class of a live host object, or NULL.
const ComClass *com_class_of(uint32_t object);

uint32_t com_add_ref(uint32_t object);
uint32_t com_release(uint32_t object);
uint32_t com_ref_count(uint32_t object);

// Compares a GUID in guest memory with a host GUID.
int com_guid_equals(uint32_t guest_guid, const ComGuid *guid);

// IUnknown methods shared by every class. Put these in slots 0..2.
void com_QueryInterface(Cpu *cpu);
void com_AddRef(Cpu *cpu);
void com_Release(Cpu *cpu);

// Declares a COM method that records itself in the import log, like
// WIN32_IMPORT, under the name "Interface::Method".
#define COM_METHOD(iface, method)                                             \
    static void impl_##iface##_##method(Cpu *cpu);                            \
    static void iface##_##method(Cpu *cpu) {                                  \
        uint32_t seq_ = RECOMP_TRACE_ENTER(#iface "::" #method, cpu);         \
        impl_##iface##_##method(cpu);                                         \
        RECOMP_TRACE_LEAVE(seq_, cpu);                                       \
    }                                                                         \
    static void impl_##iface##_##method(Cpu *cpu)

// Common HRESULTs.
#define S_OK            0x00000000u
#define S_FALSE         0x00000001u
#define E_NOTIMPL       0x80004001u
#define E_NOINTERFACE   0x80004002u
#define E_POINTER       0x80004003u
#define E_FAIL          0x80004005u
#define E_OUTOFMEMORY   0x8007000Eu
#define E_INVALIDARG    0x80070057u

#ifdef __cplusplus
}
#endif
#endif  // RECOMP_COM_H
