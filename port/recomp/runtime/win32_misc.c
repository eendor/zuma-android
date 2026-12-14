// The small system modules: GDI, multimedia timers, registry, IME, shell,
// RPC UUIDs, and the Steam and Discord SDKs.
//
// Win32 modules here are stdcall. The Steam and Discord SDK exports are cdecl,
// so those return with return_cdecl and leave their arguments for the caller.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <android/log.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

uint32_t guest_alloc_zeroed(uint32_t size);
const char *win32_get_install_dir(void);
const char *win32_get_runtime_dir(void);

// ---------------------------------------------------------------------------
// GDI32
// ---------------------------------------------------------------------------
// Stock objects are only ever handed back to GDI or stored in a window class;
// the game draws everything through Direct3D. Distinct non-zero handles are
// all it needs.
WIN32_IMPORT(gdi32, GetStockObject) {
    return_stdcall(cpu, 0x00060000u | ((ARG32(0) & 0xFFu) + 1u), 1);
}

WIN32_IMPORT(gdi32, DeleteObject) {
    return_stdcall(cpu, 1, 1);
}

// The renderer has no gamma stage; reporting failure makes the game skip it.
WIN32_IMPORT(gdi32, SetDeviceGammaRamp) {
    return_stdcall(cpu, 0, 2);
}

// ---------------------------------------------------------------------------
// WINMM timers
// ---------------------------------------------------------------------------
WIN32_IMPORT(winmm, timeGetTime) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return_stdcall(cpu, (uint32_t)((uint64_t)ts.tv_sec * 1000ull +
                                   (uint64_t)ts.tv_nsec / 1000000ull), 0);
}

// The monotonic clock already has millisecond resolution or better.
WIN32_IMPORT(winmm, timeBeginPeriod) { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(winmm, timeEndPeriod)   { return_stdcall(cpu, 0, 1); }

// ---------------------------------------------------------------------------
// ADVAPI32 registry
// ---------------------------------------------------------------------------
// An in-memory registry, saved to registry.txt in the runtime's private
// directory whenever the game changes it and restored at the next launch.
// The game keeps its options there: GameSpeed, Difficulty, GlobalLOD,
// ScrollSpeed, Maturity, the volumes and mute switches, and others.
// Without the file, every launch started from the defaults.
#define MAX_REG_VALUES 256
#define HKEY_BASE      0x00070000u

typedef struct {
    char     key[256];
    char     name[128];
    uint32_t type;
    uint32_t size;
    uint8_t  data[512];
} RegValue;

static RegValue g_reg[MAX_REG_VALUES];
static uint32_t g_reg_count = 0;

#define MAX_REG_KEYS 64
static char     g_reg_keys[MAX_REG_KEYS][256];
static uint32_t g_reg_key_count = 0;

static uint32_t reg_key_handle(const char *path) {
    for (uint32_t i = 0; i < g_reg_key_count; ++i)
        if (strcasecmp(g_reg_keys[i], path) == 0) return HKEY_BASE | (i + 1);
    if (g_reg_key_count >= MAX_REG_KEYS) return 0;
    snprintf(g_reg_keys[g_reg_key_count], sizeof(g_reg_keys[0]), "%s", path);
    return HKEY_BASE | ++g_reg_key_count;
}

static const char *reg_key_path(uint32_t handle) {
    if ((handle & 0xFFFF0000u) != HKEY_BASE) return NULL;
    uint32_t index = (handle & 0xFFFFu);
    return (index && index <= g_reg_key_count) ? g_reg_keys[index - 1] : NULL;
}

static int reg_key_exists(const char *path) {
    for (uint32_t i = 0; i < g_reg_key_count; ++i)
        if (strcasecmp(g_reg_keys[i], path) == 0) return 1;
    return 0;
}

// Predefined roots (HKEY_CLASSES_ROOT = 0x80000000 ...) or an opened key.
static void reg_full_path(uint32_t parent, uint32_t subkey, char *out, size_t size) {
    const char *base = reg_key_path(parent);
    char root[32];
    if (!base) { snprintf(root, sizeof(root), "%08x", parent); base = root; }
    const char *sub = subkey ? (const char *)recomp_ptr(subkey) : "";
    if (*sub) snprintf(out, size, "%s\\%s", base, sub);
    else      snprintf(out, size, "%s", base);
}

static RegValue *reg_find(const char *key, const char *name) {
    for (uint32_t i = 0; i < g_reg_count; ++i)
        if (strcasecmp(g_reg[i].key, key) == 0 && strcasecmp(g_reg[i].name, name) == 0)
            return &g_reg[i];
    return NULL;
}

// registry.txt: a "BRREG 1" header, then one line per key and per value:
//   K<TAB>key path
//   V<TAB>key path<TAB>value name<TAB>type<TAB>data as hex
static pthread_once_t g_reg_loaded = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_reg_save_lock = PTHREAD_MUTEX_INITIALIZER;

static bool reg_file(char *out, size_t size, const char *suffix) {
    const char *dir = win32_get_runtime_dir();
    if (!dir || !dir[0]) dir = win32_get_install_dir();
    if (!dir || !dir[0]) return false;
    int n = snprintf(out, size, "%s/registry.txt%s", dir, suffix);
    return n > 0 && (size_t)n < size;
}

static bool reg_storable(const char *text) {
    return !strpbrk(text, "\t\r\n");
}

// Values kept for the session only. Engine start-up (fn_004c1246) copies
// LastProfileName into two heap strings before the workbook loads, so
// restoring it changes the heap that workbook.cache was captured on and turns
// the next launch into a minute-long workbook rebuild. Without it, start-up
// takes the same path as it always has, and the options are all numbers.
static bool reg_session_only(const char *name) {
    return strcasecmp(name, "LastProfileName") == 0;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void reg_load(void) {
    char path[512];
    if (!reg_file(path, sizeof(path), "")) return;
    FILE *f = fopen(path, "re");
    if (!f) return;
    char line[2048];
    unsigned values = 0;
    if (!fgets(line, sizeof(line), f) || strncmp(line, "BRREG 1", 7) != 0) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *field[5];
        int n = 0;
        for (char *p = line; p && n < 5;) {
            field[n++] = p;
            p = strchr(p, '\t');
            if (p) *p++ = 0;
        }
        if (n == 2 && strcmp(field[0], "K") == 0) {
            if (strlen(field[1]) < sizeof(g_reg_keys[0])) reg_key_handle(field[1]);
            continue;
        }
        if (n != 5 || strcmp(field[0], "V") != 0 || reg_session_only(field[2])) continue;
        size_t hex_len = strlen(field[4]);
        if (hex_len % 2 || hex_len / 2 > sizeof(g_reg[0].data) ||
            strlen(field[1]) >= sizeof(g_reg[0].key) ||
            strlen(field[2]) >= sizeof(g_reg[0].name)) continue;
        uint8_t data[sizeof(g_reg[0].data)];
        bool ok = true;
        for (size_t i = 0; i < hex_len / 2 && ok; ++i) {
            int hi = hex_digit(field[4][2 * i]), lo = hex_digit(field[4][2 * i + 1]);
            ok = hi >= 0 && lo >= 0;
            data[i] = (uint8_t)(hi << 4 | lo);
        }
        if (!ok) continue;
        RegValue *value = reg_find(field[1], field[2]);
        if (!value) {
            if (g_reg_count >= MAX_REG_VALUES) continue;
            value = &g_reg[g_reg_count++];
            snprintf(value->key, sizeof(value->key), "%s", field[1]);
            snprintf(value->name, sizeof(value->name), "%s", field[2]);
        }
        reg_key_handle(field[1]);
        value->type = (uint32_t)strtoul(field[3], NULL, 10);
        value->size = (uint32_t)(hex_len / 2);
        memcpy(value->data, data, value->size);
        ++values;
    }
    fclose(f);
    __android_log_print(ANDROID_LOG_INFO, "recomp", "Registry: restored %u keys and %u values from %s",
                        g_reg_key_count, values, path);
}

static void reg_ensure_loaded(void) {
    pthread_once(&g_reg_loaded, reg_load);
}

// Writes a temporary file and renames it over the old one, so a crash or a
// swipe-away mid-write leaves the previous settings intact.
static void reg_save(void) {
    char path[512], temp[520];
    if (!reg_file(path, sizeof(path), "") || !reg_file(temp, sizeof(temp), ".tmp")) return;
    pthread_mutex_lock(&g_reg_save_lock);
    FILE *f = fopen(temp, "we");
    bool ok = f != NULL;
    if (f) {
        fputs("BRREG 1\n", f);
        for (uint32_t i = 0; i < g_reg_key_count; ++i)
            if (reg_storable(g_reg_keys[i])) fprintf(f, "K\t%s\n", g_reg_keys[i]);
        for (uint32_t i = 0; i < g_reg_count; ++i) {
            const RegValue *value = &g_reg[i];
            if (!reg_storable(value->key) || !reg_storable(value->name) ||
                reg_session_only(value->name)) continue;
            fprintf(f, "V\t%s\t%s\t%u\t", value->key, value->name, value->type);
            for (uint32_t b = 0; b < value->size; ++b) fprintf(f, "%02x", value->data[b]);
            fputc('\n', f);
        }
        ok = fflush(f) == 0 && !ferror(f);
        ok = fclose(f) == 0 && ok;
        ok = ok && rename(temp, path) == 0;
        if (!ok) unlink(temp);
    }
    static bool reported;
    if (!ok && !reported) {
        reported = true;
        __android_log_print(ANDROID_LOG_WARN, "recomp", "Registry: cannot save %s (errno %d)", path, errno);
    }
    pthread_mutex_unlock(&g_reg_save_lock);
}

// (hKey, lpSubKey, ulOptions, samDesired, phkResult)
WIN32_IMPORT(advapi32, RegOpenKeyExA) {
    reg_ensure_loaded();
    char path[512];
    reg_full_path(ARG32(0), ARG32(1), path, sizeof(path));
    uint32_t out = ARG32(4);
    if (!reg_key_exists(path)) {
        if (out) recomp_write32(out, 0);
        return_stdcall(cpu, ERROR_FILE_NOT_FOUND, 5);
        return;
    }
    if (out) recomp_write32(out, reg_key_handle(path));
    return_stdcall(cpu, ERROR_SUCCESS, 5);
}

// (hKey, lpSubKey, Reserved, lpClass, dwOptions, samDesired, lpSecurityAttributes,
//  phkResult, lpdwDisposition)
WIN32_IMPORT(advapi32, RegCreateKeyExA) {
    reg_ensure_loaded();
    char path[512];
    reg_full_path(ARG32(0), ARG32(1), path, sizeof(path));
    int existed = reg_key_exists(path);
    uint32_t handle = reg_key_handle(path);
    if (handle && !existed) reg_save();
    if (ARG32(7)) recomp_write32(ARG32(7), handle);
    // REG_CREATED_NEW_KEY = 1, REG_OPENED_EXISTING_KEY = 2
    if (ARG32(8)) recomp_write32(ARG32(8), existed ? 2u : 1u);
    return_stdcall(cpu, handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY, 9);
}

WIN32_IMPORT(advapi32, RegCloseKey) {
    return_stdcall(cpu, ERROR_SUCCESS, 1);
}

// (hKey, lpValueName, Reserved, lpType, lpData, lpcbData)
static void query_registry(Cpu *cpu, bool wide) {
    reg_ensure_loaded();
    const char *key = reg_key_path(ARG32(0));
    uint32_t input = ARG32(1);
    const char *name = input ? guest_ptr(input) : "";
    char narrow[sizeof(g_reg[0].name)] = "";
    if (wide && input) {
        unsigned i = 0;
        while (i + 1 < sizeof(narrow)) {
            uint16_t unit = recomp_read16(input + 2 * i);
            if (!unit) break;
            narrow[i++] = unit < 256 ? (char)unit : '?';
        }
        name = narrow;
    }
    uint32_t type_out = ARG32(3), data_out = ARG32(4), size_ptr = ARG32(5);
    RegValue *value = key ? reg_find(key, name) : NULL;
#ifdef ZUMA_REVENGE
    // Android delivers touch coordinates directly. Hide the PC pointer sprite.
    RegValue cursor = {.type=4,.size=4};
    if (key && !strcasecmp(name,"CustomCursors")) value=&cursor;
#endif
    if (!value) { return_stdcall(cpu, ERROR_FILE_NOT_FOUND, 6); return; }

    if (type_out) recomp_write32(type_out, value->type);
    if (size_ptr) {
        uint32_t capacity = recomp_read32(size_ptr);
        bool string = value->type == 1 || value->type == 2 || value->type == 7;  // SZ, EXPAND_SZ, MULTI_SZ
        bool text = wide && string;
        uint32_t size = value->size * (text ? 2 : 1);
        recomp_write32(size_ptr, size);
        if (data_out) {
            // ERROR_MORE_DATA (234) when the buffer is too small.
            if (capacity < size) { return_stdcall(cpu, 234u, 6); return; }
            if (text) {
                for (unsigned i = 0; i < value->size; ++i)
                    recomp_write16(data_out + 2 * i, value->data[i]);
            } else memcpy(recomp_ptr(data_out), value->data, size);
            // The game stores strings without their terminator and reads them
            // into an uninitialised buffer. Like Windows, append one when it
            // fits; the reported size stays the stored size.
            bool terminated = value->size && !value->data[value->size - 1];
            uint32_t terminator = text ? 2 : 1;
            if (string && !terminated && capacity - size >= terminator) {
                if (text) recomp_write16(data_out + size, 0);
                else recomp_write8(data_out + size, 0);
            }
        }
    }
    return_stdcall(cpu, ERROR_SUCCESS, 6);
}

WIN32_IMPORT(advapi32, RegQueryValueExA) { query_registry(cpu, false); }
WIN32_IMPORT(advapi32, RegQueryValueExW) { query_registry(cpu, true); }

// (hKey, lpValueName, Reserved, dwType, lpData, cbData)
static void set_registry_value(Cpu *cpu, bool wide) {
    reg_ensure_loaded();
    const char *key = reg_key_path(ARG32(0));
    const char *name = ARG32(1) ? (const char *)recomp_ptr(ARG32(1)) : "";
    uint32_t size = ARG32(5);
    if (!key) { return_stdcall(cpu, ERROR_INVALID_HANDLE, 6); return; }
    if (size > sizeof(g_reg[0].data)) { return_stdcall(cpu, ERROR_NOT_ENOUGH_MEMORY, 6); return; }

    const uint8_t *data = size ? (const uint8_t *)recomp_ptr(ARG32(4)) : NULL;
    char narrow_name[sizeof(g_reg[0].name)] = {0};
    uint8_t narrow_data[sizeof(g_reg[0].data)];
    if (wide && ARG32(1)) {
        for (size_t i = 0; i + 1 < sizeof(narrow_name); ++i) {
            uint16_t c = recomp_read16(ARG32(1) + 2*i);
            if (!c) break;
            narrow_name[i] = c < 256 ? (char)c : '?';
        }
        name = narrow_name;
    }
    if (wide && (ARG32(3) == 1 || ARG32(3) == 2 || ARG32(3) == 7)) {
        size /= 2;
        for (uint32_t i = 0; i < size; ++i) {
            uint16_t c = recomp_read16(ARG32(4) + 2*i);
            narrow_data[i] = c < 256 ? (uint8_t)c : '?';
        }
        data = narrow_data;
    }
    RegValue *value = reg_find(key, name);
    if (value && value->type == ARG32(3) && value->size == size &&
        (!size || memcmp(value->data, data, size) == 0)) {
        return_stdcall(cpu, ERROR_SUCCESS, 6);  // unchanged: nothing to save
        return;
    }
    if (!value) {
        if (g_reg_count >= MAX_REG_VALUES) {
            return_stdcall(cpu, ERROR_NOT_ENOUGH_MEMORY, 6);
            return;
        }
        value = &g_reg[g_reg_count++];
        snprintf(value->key, sizeof(value->key), "%s", key);
        snprintf(value->name, sizeof(value->name), "%s", name);
    }
    value->type = ARG32(3);
    value->size = size;
    if (size) memcpy(value->data, data, size);
    if (!reg_session_only(name)) reg_save();
    return_stdcall(cpu, ERROR_SUCCESS, 6);
}

WIN32_IMPORT(advapi32, RegSetValueExA) { set_registry_value(cpu, false); }
WIN32_IMPORT(advapi32, RegSetValueExW) { set_registry_value(cpu, true); }

// (hKey, lpSubKey, lpData, lpcbData): the key's unnamed default value.
WIN32_IMPORT(advapi32, RegQueryValueA) {
    return_stdcall(cpu, ERROR_FILE_NOT_FOUND, 4);
}

// ---------------------------------------------------------------------------
// IMM32
// ---------------------------------------------------------------------------
// No input method editor is attached: the game's text entry on Android goes
// through the native touch layer. A NULL context is the documented "no IME"
// answer, and every other call is then a harmless no-op.
WIN32_IMPORT(imm32, ImmGetContext)            { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(imm32, ImmReleaseContext)        { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(imm32, ImmGetOpenStatus)         { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(imm32, ImmSetOpenStatus)         { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(imm32, ImmNotifyIME)             { return_stdcall(cpu, 1, 4); }
WIN32_IMPORT(imm32, ImmSetCandidateWindow)    { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(imm32, ImmSetCompositionWindow)  { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(imm32, ImmGetCompositionStringA) { return_stdcall(cpu, 0, 4); }

// ---------------------------------------------------------------------------
// SHELL32 / RPCRT4
// ---------------------------------------------------------------------------
// (hwnd, lpOperation, lpFile, lpParameters, lpDirectory, nShowCmd). Used to
// open external documents and web pages. A value of 32 or less is failure;
// 2 is "file not found", which callers already handle.
WIN32_IMPORT(shell32, ShellExecuteA) {
    return_stdcall(cpu, 2u, 6);
}

static const char *shell_folder(uint32_t id) {
    switch (id) {
    case 0x05: return "Documents";
    case 0x1a: return "AppData\\Roaming";
    case 0x1c: return "AppData\\Local";
    case 0x23: return "ProgramData";
    case 0x28: return "";
    default: return NULL;
    }
}

static uint32_t shell_folder_path(uint32_t id, bool create, char text[260]) {
    const char *folder = shell_folder(id);
    if (!folder) return 0x80070057u; // E_INVALIDARG
    const char *win32_guest_root(void);
    int win32_translate_path(const char *, char *, size_t);
    snprintf(text, 260, "%s%s%s", win32_guest_root(), *folder ? "\\" : "", folder);
    if (create && *folder) {
        char host[1024];
        size_t start = strlen(win32_guest_root()) + 1;
        for (char *p = text + start; ; ++p) {
            if (*p && *p != '\\') continue;
            char saved = *p;
            *p = 0;
            int exists = win32_translate_path(text, host, sizeof(host));
            *p = saved;
            if (!exists && mkdir(host, 0755) && errno != EEXIST) return 0x80070005u;
            if (!saved) break;
        }
    }
    return 0;
}

static void write_folder(uint32_t out, const char *text) {
    unsigned i = 0;
    for (; text[i]; ++i) recomp_write16(out + 2 * i, (uint8_t)text[i]);
    recomp_write16(out + 2 * i, 0);
}

#ifdef ZUMA_REVENGE
WIN32_IMPORT(shell32, SHGetSpecialFolderPathA) {
    char text[260];
    uint32_t out = ARG32(1);
    bool ok = out && !shell_folder_path(ARG32(2) & 0xffu, ARG32(3) != 0, text);
    if (ok) strcpy(guest_ptr(out), text);
    return_stdcall(cpu, ok, 4);
}
#endif

WIN32_IMPORT(shell32, SHGetFolderPathW) {
    char text[260];
    uint32_t arg = ARG32(1), out = ARG32(4);
    uint32_t error = out ? shell_folder_path(arg & 0xffu, (arg & 0x8000u) != 0, text) : 0x80070057u;
    if (!error) write_folder(out, text);
    else if (out) recomp_write16(out, 0);
    return_stdcall(cpu, error, 5);
}

WIN32_IMPORT(shell32, SHGetKnownFolderPath) {
    static const struct {
        uint32_t id, guid[4];
    } folders[] = {
        {0x05, {0xfdd39ad0, 0x46af238f, 0x6c8584ad, 0xc7693880}}, // Documents
        {0x1a, {0x3eb685db, 0x4cf965f9, 0xe33aceaa, 0xf4e548a6}}, // RoamingAppData
        {0x1c, {0xf1b32785, 0x4fcf6fba, 0x7b89399d, 0x6a90ee71}}, // LocalAppData
        {0x23, {0x62ab5d82, 0x4dc3fdc1, 0x0d0779a9, 0xe9d75d1d}}, // ProgramData
        {0x28, {0x5e6c858f, 0x476022be, 0x133f95ba, 0x26eaa9ae}}, // Profile
    };
    uint32_t id = UINT32_MAX, guid = ARG32(0), out = ARG32(3);
    char text[260];
    if (out) recomp_write32(out, 0);
    if (guid && out) {
        for (unsigned i = 0; i < sizeof(folders) / sizeof(folders[0]); ++i)
            if (!memcmp(recomp_ptr(guid), folders[i].guid, sizeof(folders[i].guid))) id = folders[i].id;
    }
    uint32_t error = shell_folder_path(id, (ARG32(1) & 0x8000u) != 0, text);
    if (!error) {
        uint32_t data = guest_alloc(2 * (strlen(text) + 1));
        if (data) {
            write_folder(data, text);
            recomp_write32(out, data);
        } else error = 0x8007000eu;
    }
    return_stdcall(cpu, error, 4);
}

WIN32_IMPORT(ole32, CoTaskMemFree) {
    guest_free(ARG32(0));
    return_stdcall_void(cpu, 1);
}

// A random (version 4) UUID.
WIN32_IMPORT(rpcrt4, UuidCreate) {
    uint32_t out = ARG32(0);
    uint8_t bytes[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, bytes, sizeof(bytes)) != (ssize_t)sizeof(bytes)) {
        for (int i = 0; i < 16; ++i) bytes[i] = (uint8_t)rand();
    }
    if (fd >= 0) close(fd);
    bytes[7] = (uint8_t)((bytes[7] & 0x0F) | 0x40);   // version 4
    bytes[8] = (uint8_t)((bytes[8] & 0x3F) | 0x80);   // RFC 4122 variant
    if (out) memcpy(recomp_ptr(out), bytes, sizeof(bytes));
    return_stdcall(cpu, 0, 1);   // RPC_S_OK
}

// Steam: steam_api.dll is the user's Goldberg (gbe_fork) build, recompiled
// as a guest module like the executable. The game's imports from it are bound
// to its lifted exports by the generated recomp_modules.c; see pe_loader.c.

// ---------------------------------------------------------------------------
// Discord Game SDK (cdecl)
// ---------------------------------------------------------------------------
// (version, params, result). Rich presence is optional. Reporting the Discord
// client as not installed (EDiscordResult 26) makes the game skip it.
WIN32_IMPORT(discord_game_sdk, DiscordCreate) {
    uint32_t out = ARG32(2);
    if (out) recomp_write32(out, 0);
    return_cdecl(cpu, 26u);
}
