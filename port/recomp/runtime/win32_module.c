// Module loading and symbol resolution.
//
// The CRT and the game both probe for optional APIs at run time: load a DLL,
// ask for a function, and take a fallback path if it is absent. That makes
// this file a policy surface, not just plumbing. Resolving a name commits the
// guest to the modern path; failing it sends the guest down the legacy path.
// Only functions the port actually implements are resolvable, so the guest
// never selects a path that would hit an unimplemented call later.
//
// A resolved function has to be callable by the guest, which means it needs a
// guest address. Host functions get one from the COM thunk registry, and the
// guest's `call eax` on that address lands back in the host.
#include "recomp_runtime.h"
#include "recomp_modules.h"
#include "guest_thread.h"
#include "win32_abi.h"

#include <stdio.h>
#include <string.h>

RecompFn win32_find_export(const char *module, const char *name);
extern uint32_t recomp_image_base;

#define MAX_MODULES 32
#define MODULE_HANDLE_BASE 0x50000000u

typedef struct {
    char name[64];
} LoadedModule;

static LoadedModule g_modules[MAX_MODULES];
static uint32_t     g_module_count = 0;

// Modules whose exports this port can supply. A request for anything else
// fails, which is accurate: those DLLs genuinely are not present.
static const char *kKnownModules[] = {
#ifdef ZUMA_REVENGE
    "d3d8.dll",
#endif
    "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll",
    "winmm.dll", "ws2_32.dll", "msacm32.dll", "imm32.dll", "rpcrt4.dll",
    "version.dll", "ddraw.dll", "bass.dll", "wsock32.dll", "dinput8.dll", "dsound.dll",  "discord_game_sdk.dll",
    // Imported by the recompiled steam_api.dll (gbe_fork).
    "ntdll.dll", "ole32.dll", "bcrypt.dll", "iphlpapi.dll", "dbghelp.dll",
    "setupapi.dll", "xinput1_4.dll",
    // steam_api.dll itself is guest code: see recomp_modules.h.
};

static void normalize(const char *path, char *out, size_t out_size) {
    // Keep only the file name, lowercased, and add .dll when absent, so that
    // "KERNEL32", "kernel32.dll" and a full path all resolve alike.
    const char *base = path;
    for (const char *p = path; *p; ++p)
        if (*p == '\\' || *p == '/') base = p + 1;

    size_t i = 0;
    for (; base[i] && i + 1 < out_size; ++i) {
        char c = base[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    out[i] = '\0';

    size_t length = strlen(out);
    if (length < 4 || (strcmp(out + length - 4, ".dll") != 0 &&
                       strcmp(out + length - 4, ".exe") != 0)) {
        snprintf(out + length, out_size - length, ".dll");
    }
}

static int module_known(const char *normalized) {
    // A recompiled guest DLL is real guest code, not a host stand-in.
    if (recomp_guest_module_handle(normalized)) return 1;
    for (size_t i = 0; i < sizeof(kKnownModules) / sizeof(kKnownModules[0]); ++i)
        if (strcmp(kKnownModules[i], normalized) == 0) return 1;
    return 0;
}

// Host-provided system DLLs get a pseudo handle in the module region's first
// page. A guest DLL's handle is its real base, as on Windows, because its CRT
// reads its own headers through it (&__ImageBase).
static uint32_t module_handle(const char *normalized) {
    uint32_t guest = recomp_guest_module_handle(normalized);
    if (guest) return guest;
    for (uint32_t i = 0; i < g_module_count; ++i)
        if (strcmp(g_modules[i].name, normalized) == 0)
            return MODULE_HANDLE_BASE | i;

    if (g_module_count >= MAX_MODULES) return 0;
    uint32_t index = g_module_count++;
    snprintf(g_modules[index].name, sizeof(g_modules[index].name), "%s", normalized);
    return MODULE_HANDLE_BASE | index;
}

static const char *module_name(uint32_t handle) {
    const GuestModuleInfo *guest = recomp_loaded_module(handle);
    if (guest) return guest->name;
    if ((handle & 0xFFFF0000u) != MODULE_HANDLE_BASE) return NULL;
    uint32_t index = handle & 0xFFFFu;
    return index < g_module_count ? g_modules[index].name : NULL;
}

// The guest-visible path of a module: the executable and recompiled DLLs live
// in the install folder, system DLLs in the system folder. NULL if the handle
// names no module.
const char *win32_guest_root(void);
bool win32_module_path(uint32_t handle, char *out, size_t out_size) {
    extern const char *win32_exe_guest_path(void);
    if (handle == 0 || handle == recomp_image_base) {
        snprintf(out, out_size, "%s", win32_exe_guest_path());
        return true;
    }
    const GuestModuleInfo *guest = recomp_loaded_module(handle);
    if (guest) {
        snprintf(out, out_size, "%s\\%s", win32_guest_root(), guest->path);
        return true;
    }
    const char *name = module_name(handle);
    if (!name || !name[0]) return false;
    snprintf(out, out_size, "C:\\Windows\\System32\\%s", name);
    return true;
}

// GetModuleHandle semantics: the handle of a module this port provides (the
// system DLLs are always "loaded" on Windows) or 0.
uint32_t win32_lookup_module(const char *path) {
    char normalized[64];
    normalize(path, normalized, sizeof(normalized));
    return module_known(normalized) ? module_handle(normalized) : 0;
}

static void read_wide(uint32_t addr, char *out, size_t out_size) {
    size_t i = 0;
    for (; i + 1 < out_size; ++i) {
        uint16_t unit = recomp_read16(addr + (uint32_t)i * 2);
        if (!unit) break;
        out[i] = unit < 0x100 ? (char)unit : '?';
    }
    out[i] = '\0';
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
static void load_module(Cpu *cpu, const char *path, unsigned argc) {
    char normalized[64];
    normalize(path, normalized, sizeof(normalized));
    uint32_t handle;
    if (recomp_load_guest_module(cpu, normalized, &handle)) {
        return_stdcall(cpu, handle, argc);
        return;
    }

    if (!module_known(normalized)) {
        win32_set_last_error(ERROR_FILE_NOT_FOUND);
        return_stdcall(cpu, 0, argc);
        return;
    }
    handle = module_handle(normalized);
    if (!handle) {
        win32_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return_stdcall(cpu, 0, argc);
        return;
    }
    win32_set_last_error(ERROR_SUCCESS);
    return_stdcall(cpu, handle, argc);
}

WIN32_IMPORT(kernel32, LoadLibraryA) {
    uint32_t name = ARG32(0);
    load_module(cpu, name ? (const char *)recomp_ptr(name) : "", 1);
}

WIN32_IMPORT(kernel32, LoadLibraryW) {
    uint32_t name = ARG32(0);
    char path[512] = "";
    if (name) read_wide(name, path, sizeof(path));
    load_module(cpu, path, 1);
}

WIN32_IMPORT(kernel32, LoadLibraryExA) {
    load_module(cpu, ARG32(0) ? guest_ptr(ARG32(0)) : "", 3);
}

WIN32_IMPORT(kernel32, LoadLibraryExW) {
    uint32_t name = ARG32(0);
    char path[512] = "";
    if (name) read_wide(name, path, sizeof(path));
    load_module(cpu, path, 3);
}

WIN32_IMPORT(kernel32, FreeLibrary) {
    uint32_t handle = ARG32(0);
    bool ok = recomp_free_guest_module(cpu, handle) || module_name(handle);
    if (!ok) win32_set_last_error(ERROR_INVALID_HANDLE);
    return_stdcall(cpu, ok, 1);
}

WIN32_IMPORT(kernel32, FreeLibraryAndExitThread) {
    const uint32_t code = ARG32(1);
    imp_kernel32__FreeLibrary(cpu);
    recomp_exit_thread(code);
}

// (dwFlags, lpModuleName, phModule). GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
// (4) makes lpModuleName an address inside the module: that is how gbe_fork
// finds its own file, and from it the steam_settings folder beside it.
static void module_handle_ex(Cpu *cpu, bool wide) {
    uint32_t flags = ARG32(0), name = ARG32(1), out = ARG32(2);
    if (!out || (flags & ~7u) || (flags & 3u) == 3u) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        if (out) recomp_write32(out, 0);
        return_stdcall(cpu, 0, 3);
        return;
    }
    uint32_t handle;
    if (flags & 4u) {
        handle = recomp_image_containing(name);
    } else if (!name) {
        handle = recomp_image_base;
    } else {
        char path[512];
        if (wide) read_wide(name, path, sizeof(path));
        else snprintf(path, sizeof(path), "%s", (const char *)recomp_ptr(name));
        handle = win32_lookup_module(path);
    }
    if (handle && !(flags & 2u)) recomp_retain_guest_module(handle, (flags & 1u) != 0);
    recomp_write32(out, handle);
    win32_set_last_error(handle ? ERROR_SUCCESS : ERROR_MOD_NOT_FOUND);
    return_stdcall(cpu, handle != 0, 3);
}

WIN32_IMPORT(kernel32, GetModuleHandleExA) { module_handle_ex(cpu, false); }
WIN32_IMPORT(kernel32, GetModuleHandleExW) { module_handle_ex(cpu, true); }

// ---------------------------------------------------------------------------
// Symbol resolution
// ---------------------------------------------------------------------------
WIN32_IMPORT(kernel32, GetProcAddress) {
    uint32_t handle = ARG32(0), name_ptr = ARG32(1);

    const char *module = module_name(handle);
    if (!module) {
        win32_set_last_error(ERROR_MOD_NOT_FOUND);
        return_stdcall(cpu, 0, 2);
        return;
    }

    // A recompiled DLL exports guest code: the answer is the export's own
    // guest address, by name or by ordinal, exactly as on Windows.
    if (recomp_loaded_module(handle)) {
        uint32_t address = name_ptr < 0x10000u
            ? recomp_guest_export_ordinal(handle, name_ptr)
            : recomp_guest_export(handle, (const char *)recomp_ptr(name_ptr));
        win32_set_last_error(address ? ERROR_SUCCESS : ERROR_PROC_NOT_FOUND);
        return_stdcall(cpu, address, 2);
        return;
    }

    // An ordinal import is a bare integer below 0x10000 in the name slot. Host
    // DLLs resolve by name only, so an ordinal request fails rather than
    // guessing which export was meant.
    if (name_ptr < 0x10000u) {
        win32_set_last_error(ERROR_PROC_NOT_FOUND);
        return_stdcall(cpu, 0, 2);
        return;
    }

    const char *name = (const char *)recomp_ptr(name_ptr);

    RecompFn fn = win32_find_export(module, name);
    if (!fn) {
        // Not implemented here. Failing is the honest answer and sends the
        // caller to its fallback, which is why this is not an error.
        win32_set_last_error(ERROR_PROC_NOT_FOUND);
        return_stdcall(cpu, 0, 2);
        return;
    }

    uint32_t address = recomp_host_thunk(fn);
    win32_set_last_error(address ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return_stdcall(cpu, address, 2);
}
