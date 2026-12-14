#ifdef ZUMA_REVENGE
#include "recomp_runtime.h"
#include "win32_abi.h"
#include <string.h>
#include <strings.h>
#include <ctype.h>

// PE resources are indexed by type, name, then language. Directory offsets
// are relative to the resource root, while data RVAs use the module base.
static uint32_t resource_entry(uint32_t root, uint32_t dir, uint32_t id, bool first) {
    uint32_t count = recomp_read16(dir + 12) + recomp_read16(dir + 14);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t entry = dir + 16 + i * 8, key = recomp_read32(entry);
        if (!first && (key & 0x80000000u)) {
            if (id <= 65535) continue;
            uint32_t str = root + (key & 0x7fffffffu), n = recomp_read16(str);
            const unsigned char *text = guest_ptr(id);
            if (strlen((const char *)text) != n) continue;
            uint32_t j = 0;
            while (j < n && toupper(text[j]) == recomp_read16(str + 2 + j*2)) ++j;
            if (j != n) continue;
        } else if (!first && key != id) continue;
        return root + (recomp_read32(entry + 4) & 0x7fffffffu);
    }
    return 0;
}
WIN32_IMPORT(kernel32, FindResourceA) {
    uint32_t base = ARG32(0) ? ARG32(0) : 0x400000u, item = 0;
    if (base == 0x400000u || base == 0x51000000u) {
        uint32_t pe = base + recomp_read32(base + 0x3c);
        uint32_t rva = recomp_read32(pe + 0x88), root = base + rva;
        if (rva) item = resource_entry(root, root, ARG32(2), false);
        if (item) item = resource_entry(root, item, ARG32(1), false);
        if (item) item = resource_entry(root, item, 0, true);
    }
    return_stdcall(cpu, item, 3);
}
WIN32_IMPORT(kernel32, LoadResource) {
    uint32_t base = ARG32(0) ? ARG32(0) : 0x400000u;
    return_stdcall(cpu, ARG32(1) ? base + recomp_read32(ARG32(1)) : 0, 2);
}
WIN32_IMPORT(kernel32, SizeofResource) {
    return_stdcall(cpu, ARG32(1) ? recomp_read32(ARG32(1)+4) : 0, 2);
}
WIN32_IMPORT(kernel32, LockResource) { return_stdcall(cpu, ARG32(0), 1); }

// No Steam client on Android. Report the unavailable service to the guest.
#define NO_CLIENT(name) WIN32_IMPORT(steam_api, name) { return_cdecl(cpu, 0); }
NO_CLIENT(SteamAPI_Init)
NO_CLIENT(SteamAPI_RegisterCallback)
NO_CLIENT(SteamAPI_UnregisterCallback)
NO_CLIENT(SteamAPI_RunCallbacks)
NO_CLIENT(SteamUser)
NO_CLIENT(SteamUtils)

// The level-complete path invokes SetStat and StoreStats even when Steam
// initialization failed. Return an offline interface. Thiscall passes this
// in ECX and pops only the explicit arguments. No remote stats are submitted.
static void offline0(Cpu *cpu) { return_stdcall(cpu,0,0); }
static void offline1(Cpu *cpu) { return_stdcall(cpu,0,1); }
static void offline2(Cpu *cpu) { return_stdcall(cpu,0,2); }
static void offline4(Cpu *cpu) { return_stdcall(cpu,0,4); }
static void offline_get(Cpu *cpu) {
    if (ARG32(1)) recomp_write32(ARG32(1),0);
    return_stdcall(cpu,0,2);
}
WIN32_IMPORT(steam_api, SteamUserStats) {
    static uint32_t object;
    if (!object) {
        static const RecompFn methods[] = {
            offline0, offline_get, offline_get, offline2, offline2, offline4,
            offline_get, offline1, offline1, offline0, offline1, offline2,
            offline2, offline1, offline2, offline2, offline2, offline1
        };
        object = guest_alloc_zeroed(4 + sizeof(methods)/sizeof(methods[0])*4);
        if (object) {
            recomp_write32(object,object+4);
            for (unsigned i=0; i<sizeof(methods)/sizeof(methods[0]); ++i)
                recomp_write32(object+4+i*4,recomp_host_thunk(methods[i]));
        }
    }
    return_cdecl(cpu,object);
}

WIN32_IMPORT(kernel32, lstrlenW) {
    uint32_t p = ARG32(0), n = 0;
    while (p && recomp_read16(p + 2*n)) ++n;
    return_stdcall(cpu, n, 1);
}
WIN32_IMPORT(kernel32, InterlockedCompareExchange) {
    uint32_t expected = ARG32(2);
    __atomic_compare_exchange_n((uint32_t *)guest_ptr(ARG32(0)), &expected,
                                ARG32(1), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return_stdcall(cpu, expected, 3);
}
WIN32_IMPORT(oleaut32, VariantInit) {
    recomp_write16(ARG32(0), 0);
    return_stdcall_void(cpu, 1);
}
WIN32_IMPORT(oleaut32, SysStringLen) {
    uint32_t p = ARG32(0);
    return_stdcall(cpu, p ? recomp_read32(p - 4) / 2 : 0, 1);
}
WIN32_IMPORT(kernel32, GlobalMemoryStatus) {
    const uint32_t mb = 1u << 20;
    uint32_t status[] = {32, 50, 1024*mb, 512*mb, 1024*mb, 512*mb, 2048*mb, 1024*mb};
    memcpy(guest_ptr(ARG32(0)), status, sizeof(status));
    return_stdcall_void(cpu, 1);
}
static void get_name(Cpu *cpu, const char *name, int include_null) {
    uint32_t buf = ARG32(0), size = ARG32(1), n = strlen(name);
    int ok = buf && recomp_read32(size) > n;
    if (ok) memcpy(guest_ptr(buf), name, n+1);
    recomp_write32(size, n + (!ok || include_null));
    return_stdcall(cpu, ok, 2);
}
WIN32_IMPORT(kernel32, GetComputerNameA) { get_name(cpu, "Android", 0); }
WIN32_IMPORT(advapi32, GetUserNameA) { get_name(cpu, "Player", 1); }
#define RESULT(mod, fn, value, count) WIN32_IMPORT(mod, fn) { return_stdcall(cpu, value, count); }
RESULT(kernel32, OpenFileMappingA, 0, 3)
RESULT(kernel32, SetConsoleCtrlHandler, 0, 2)
RESULT(kernel32, Beep, 0, 2)
RESULT(user32, UnregisterClassA, 1, 2)
RESULT(user32, EnumDisplayDevicesA, 0, 4)
RESULT(user32, InvalidateRect, 1, 3)
RESULT(user32, EnumChildWindows, 1, 3)
RESULT(advapi32, RegEnumKeyA, 259, 4)
RESULT(shell32, ShellExecuteExA, 0, 1)
RESULT(ole32, CoUninitialize, 0, 0)
RESULT(wininet, InternetOpenA, 0, 5)
RESULT(wininet, InternetCloseHandle, 0, 1)
RESULT(gdi32, GdiFlush, 1, 0)

// JPEG2000 DLL uses the 32-bit Microsoft C runtime.
static _Thread_local uint32_t crt_seed = 1;
WIN32_IMPORT(msvcrt, srand) {
    crt_seed = ARG32(0);
    return_cdecl(cpu, 0);
}
WIN32_IMPORT(msvcrt, rand) {
    crt_seed = crt_seed * 214013u + 2531011u;
    return_cdecl(cpu, (crt_seed >> 16) & 0x7fffu);
}
uint32_t guest_block_size(uint32_t addr);
uint32_t guest_realloc(uint32_t addr, uint32_t size);
WIN32_IMPORT(msvcrt, __dllonexit) {
    uint32_t fn = ARG32(0), first = ARG32(1), last = ARG32(2);
    uint32_t table = recomp_read32(first), used = recomp_read32(last) - table;
    uint32_t capacity = guest_block_size(table);
    if (used > capacity || used > UINT32_MAX - 128) { return_cdecl(cpu, 0); return; }
    if (capacity - used < 4) {
        table = guest_realloc(table, used + 128);
        if (!table) { return_cdecl(cpu, 0); return; }
        recomp_write32(first, table);
    }
    recomp_write32(table + used, fn);
    recomp_write32(last, table + used + 4);
    return_cdecl(cpu, fn);
}
WIN32_IMPORT(msvcrt, malloc) { return_cdecl(cpu, guest_alloc(ARG32(0))); }
WIN32_IMPORT(msvcrt, free) { guest_free(ARG32(0)); return_cdecl(cpu, 0); }
WIN32_IMPORT(msvcrt, __2_YAPAXI_Z) { imp_msvcrt__malloc(cpu); }
WIN32_IMPORT(msvcrt, __3_YAXPAX_Z) { imp_msvcrt__free(cpu); }
WIN32_IMPORT(msvcrt, _initterm) {
    uint32_t start = ARG32(0), end = ARG32(1);
    for (uint32_t p = start; p < end; p += 4) {
        uint32_t fn = recomp_read32(p);
        if (fn) recomp_call_guest(cpu, fn, 0, NULL);
    }
    return_cdecl(cpu, 0);
}
WIN32_IMPORT(msvcrt, _strnicmp) {
    return_cdecl(cpu, strncasecmp(guest_ptr(ARG32(0)), guest_ptr(ARG32(1)), ARG32(2)));
}
WIN32_IMPORT(msvcrt, _ftol) {
    int64_t value = (int64_t)cpu->st[cpu->st_top];
    cpu->st_top = (cpu->st_top + 1) & 7;
    cpu->edx = (uint64_t)value >> 32;
    return_cdecl(cpu, (uint32_t)value);
}
#endif
