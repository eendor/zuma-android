// DirectInput 8 entry points.
//
// DirectInput: the game receives genuine keyboard and mouse device objects
// that always report an idle device. Input on Android is delivered by the
// native touch layer calling the game's own command functions (see
// docs/TOUCH_UX.md), so these devices must exist for initialisation to
// succeed but must never invent input.
#include "recomp_runtime.h"
#include "win32_abi.h"
#include "hardware_input.h"

#include <string.h>

uint32_t com_build_vtable(const RecompFn *methods, uint32_t count);
uint32_t com_create_object(uint32_t vtable, uint32_t context, uint32_t extra);
uint32_t com_context(uint32_t object);
uint32_t com_alloc_context(void);
void     com_legacy_query_interface(Cpu *cpu);
void     com_legacy_add_ref(Cpu *cpu);
void     com_legacy_release(Cpu *cpu);

#define DI_OK               0x00000000u
#define DIERR_DEVICENOTREG  0x80040154u
#define DIERR_UNSUPPORTED   0x80004001u

// Device kinds, kept in the object's extra field at +8.
#define DEVICE_MOUSE    1u
#define DEVICE_KEYBOARD 2u

#define DI8DEVTYPE_MOUSE    0x12u
#define DI8DEVTYPE_KEYBOARD 0x13u

static void ok(Cpu *cpu, unsigned argc) { return_stdcall(cpu, DI_OK, argc); }

// ---------------------------------------------------------------------------
// IDirectInputDevice8A
// ---------------------------------------------------------------------------
static uint32_t device_kind(Cpu *cpu) { return recomp_read32(ARG32(0) + 8); }

// (this, lpDIDevCaps)
static void Dev_GetCapabilities(Cpu *cpu) {
    uint32_t caps = ARG32(1);
    if (caps) {
        uint32_t size = recomp_read32(caps);
        if (size >= 24) memset((uint8_t *)recomp_ptr(caps) + 4, 0, size - 4);
        int mouse = device_kind(cpu) == DEVICE_MOUSE;
        recomp_write32(caps + 4, 1u);   // DIDC_ATTACHED
        recomp_write32(caps + 8, mouse ? DI8DEVTYPE_MOUSE : DI8DEVTYPE_KEYBOARD);
        recomp_write32(caps + 12, mouse ? 3u : 0u);    // axes
        recomp_write32(caps + 16, mouse ? 4u : 128u);  // buttons
    }
    ok(cpu, 2);
}

// (this, cbData, lpvData): a 256-byte keyboard report is the live DIK state
// that the Android key layer maintains. The mouse stays idle.
static void Dev_GetDeviceState(Cpu *cpu) {
    uint32_t size = ARG32(1), data = ARG32(2);
    if (data && size) {
        memset(recomp_ptr(data), 0, size);
        if (device_kind(cpu) == DEVICE_KEYBOARD && size >= 256)
            recomp_hardware_keyboard_state((uint8_t *)recomp_ptr(data));
    }
    ok(cpu, 3);
}

// (this, cbObjectData, rgdod, pdwInOut, dwFlags). Each DIDEVICEOBJECTDATA is
// {dwOfs, dwData, dwTimeStamp, dwSequence}; dwOfs is the DIK code.
#define DIGDD_PEEK 0x00000001u
static void Dev_GetDeviceData(Cpu *cpu) {
    uint32_t stride = ARG32(1), out = ARG32(2), count_ptr = ARG32(3), flags = ARG32(4);
    uint32_t wanted = count_ptr ? recomp_read32(count_ptr) : 0;
    uint32_t delivered = 0;
    if (device_kind(cpu) == DEVICE_KEYBOARD && out && wanted && stride == 16) {
        RecompInputEvent events[64];
        if (wanted > 64) wanted = 64;
        delivered = recomp_hardware_read(RECOMP_INPUT_KEYBOARD, wanted,
                                         (flags & DIGDD_PEEK) != 0, events);
        for (uint32_t i = 0; i < delivered; ++i) {
            uint32_t record[4] = { events[i].offset, events[i].value,
                                   events[i].time_ms, events[i].sequence };
            memcpy(recomp_ptr(out + i * 16), record, sizeof(record));
        }
    }
    if (count_ptr) recomp_write32(count_ptr, delivered);
    ok(cpu, 5);
}

static void Dev_EnumObjects(Cpu *cpu)        { ok(cpu, 4); }
static void Dev_GetProperty(Cpu *cpu)        { return_stdcall(cpu, DIERR_UNSUPPORTED, 3); }
static void Dev_SetProperty(Cpu *cpu)        { ok(cpu, 3); }
static void Dev_Acquire(Cpu *cpu)            { ok(cpu, 1); }
static void Dev_Unacquire(Cpu *cpu)          { ok(cpu, 1); }
static void Dev_SetDataFormat(Cpu *cpu)      { ok(cpu, 2); }
static void Dev_SetEventNotification(Cpu *cpu) { ok(cpu, 2); }
static void Dev_SetCooperativeLevel(Cpu *cpu)  { ok(cpu, 3); }
static void Dev_GetObjectInfo(Cpu *cpu)      { return_stdcall(cpu, DIERR_UNSUPPORTED, 4); }
static void Dev_GetDeviceInfo(Cpu *cpu)      { return_stdcall(cpu, DIERR_UNSUPPORTED, 2); }
static void Dev_RunControlPanel(Cpu *cpu)    { ok(cpu, 3); }
static void Dev_Initialize(Cpu *cpu)         { ok(cpu, 4); }
// Force feedback and action mapping are not offered.
static void Dev_CreateEffect(Cpu *cpu)       { return_stdcall(cpu, DIERR_UNSUPPORTED, 5); }
static void Dev_EnumEffects(Cpu *cpu)        { ok(cpu, 4); }
static void Dev_GetEffectInfo(Cpu *cpu)      { return_stdcall(cpu, DIERR_UNSUPPORTED, 3); }
static void Dev_GetForceFeedbackState(Cpu *cpu) { return_stdcall(cpu, DIERR_UNSUPPORTED, 2); }
static void Dev_SendForceFeedbackCommand(Cpu *cpu) { return_stdcall(cpu, DIERR_UNSUPPORTED, 2); }
static void Dev_EnumCreatedEffectObjects(Cpu *cpu) { ok(cpu, 4); }
static void Dev_Escape(Cpu *cpu)             { return_stdcall(cpu, DIERR_UNSUPPORTED, 2); }
static void Dev_Poll(Cpu *cpu)               { ok(cpu, 1); }
static void Dev_SendDeviceData(Cpu *cpu)     { ok(cpu, 5); }
static void Dev_EnumEffectsInFile(Cpu *cpu)  { ok(cpu, 5); }
static void Dev_WriteEffectToFile(Cpu *cpu)  { return_stdcall(cpu, DIERR_UNSUPPORTED, 5); }
static void Dev_BuildActionMap(Cpu *cpu)     { return_stdcall(cpu, DIERR_UNSUPPORTED, 4); }
static void Dev_SetActionMap(Cpu *cpu)       { return_stdcall(cpu, DIERR_UNSUPPORTED, 4); }
static void Dev_GetImageInfo(Cpu *cpu)       { return_stdcall(cpu, DIERR_UNSUPPORTED, 2); }

// IDirectInputDevice8A vtable order. Slot number is the ABI.
static const RecompFn kDeviceVtable[] = {
    com_legacy_query_interface, com_legacy_add_ref, com_legacy_release,
    Dev_GetCapabilities, Dev_EnumObjects, Dev_GetProperty, Dev_SetProperty,
    Dev_Acquire, Dev_Unacquire, Dev_GetDeviceState, Dev_GetDeviceData,
    Dev_SetDataFormat, Dev_SetEventNotification, Dev_SetCooperativeLevel,
    Dev_GetObjectInfo, Dev_GetDeviceInfo, Dev_RunControlPanel, Dev_Initialize,
    Dev_CreateEffect, Dev_EnumEffects, Dev_GetEffectInfo,
    Dev_GetForceFeedbackState, Dev_SendForceFeedbackCommand,
    Dev_EnumCreatedEffectObjects, Dev_Escape, Dev_Poll, Dev_SendDeviceData,
    Dev_EnumEffectsInFile, Dev_WriteEffectToFile, Dev_BuildActionMap,
    Dev_SetActionMap, Dev_GetImageInfo,
};

static uint32_t g_device_vtable = 0;

// ---------------------------------------------------------------------------
// IDirectInput8A
// ---------------------------------------------------------------------------
// GUID_SysMouse and GUID_SysKeyboard differ only in Data1.
#define GUID_SYSMOUSE_DATA1    0x6F1D2B60u
#define GUID_SYSKEYBOARD_DATA1 0x6F1D2B61u

// (this, rguid, lplpDirectInputDevice, pUnkOuter)
static void DI_CreateDevice(Cpu *cpu) {
    uint32_t guid = ARG32(1), out = ARG32(2);
    uint32_t data1 = guid ? recomp_read32(guid) : 0;
    uint32_t kind = data1 == GUID_SYSMOUSE_DATA1 ? DEVICE_MOUSE
                  : data1 == GUID_SYSKEYBOARD_DATA1 ? DEVICE_KEYBOARD : 0;
    if (!out) { return_stdcall(cpu, DIERR_UNSUPPORTED, 4); return; }
    if (!kind) {
        // Joysticks and other devices are not present.
        recomp_write32(out, 0);
        return_stdcall(cpu, DIERR_DEVICENOTREG, 4);
        return;
    }
    if (!g_device_vtable)
        g_device_vtable = com_build_vtable(kDeviceVtable,
                                           sizeof(kDeviceVtable) / sizeof(kDeviceVtable[0]));
    uint32_t device = com_create_object(g_device_vtable, com_alloc_context(), 4);
    recomp_write32(device + 8, kind);
    recomp_write32(out, device);
    ok(cpu, 4);
}

// (this, dwDevType, lpCallback, pvRef, dwFlags). Enumerating nothing is valid
// and avoids calling back into the guest for devices it would ignore.
static void DI_EnumDevices(Cpu *cpu)         { ok(cpu, 5); }
static void DI_GetDeviceStatus(Cpu *cpu)     { ok(cpu, 2); }
static void DI_RunControlPanel(Cpu *cpu)     { ok(cpu, 3); }
static void DI_Initialize(Cpu *cpu)          { ok(cpu, 3); }
static void DI_FindDevice(Cpu *cpu)          { return_stdcall(cpu, DIERR_DEVICENOTREG, 4); }
static void DI_EnumDevicesBySemantics(Cpu *cpu) { ok(cpu, 6); }
static void DI_ConfigureDevices(Cpu *cpu)    { return_stdcall(cpu, DIERR_UNSUPPORTED, 5); }

static const RecompFn kDirectInputVtable[] = {
    com_legacy_query_interface, com_legacy_add_ref, com_legacy_release,
    DI_CreateDevice, DI_EnumDevices, DI_GetDeviceStatus, DI_RunControlPanel,
    DI_Initialize, DI_FindDevice, DI_EnumDevicesBySemantics, DI_ConfigureDevices,
};

// (hinst, dwVersion, riidltf, ppvOut, punkOuter)
WIN32_IMPORT(dinput8, DirectInput8Create) {
    static uint32_t object = 0;
    uint32_t out = ARG32(3);
    if (!object) {
        uint32_t vtable = com_build_vtable(kDirectInputVtable,
            sizeof(kDirectInputVtable) / sizeof(kDirectInputVtable[0]));
        object = com_create_object(vtable, com_alloc_context(), 0);
    }
    if (out) recomp_write32(out, object);
    return_stdcall(cpu, object ? DI_OK : 0x8007000Eu, 5);
}
