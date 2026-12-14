// GetPrivateProfileString / GetPrivateProfileInt over the game's .ini files.
//
// Semantics follow the documented Win32 behaviour the guest relies on:
// section and key names compare case-insensitively, values are trimmed and
// lose one pair of surrounding quotes, a NULL section lists the sections, a
// NULL key lists the keys, and a missing key yields the default with its
// trailing blanks removed.
//
// One deliberate difference: a bare file name with no directory is resolved
// against the installation folder rather than the Windows directory, which
// does not exist here. Every .ini the game ships lives beside the executable.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int win32_translate_path(const char *guest, char *out, size_t out_size);

#define LINE_MAX_LEN 1024

static char *trim(char *text) {
    while (*text == ' ' || *text == '\t') ++text;
    size_t length = strlen(text);
    while (length && (text[length - 1] == ' ' || text[length - 1] == '\t' ||
                      text[length - 1] == '\r' || text[length - 1] == '\n')) {
        text[--length] = '\0';
    }
    return text;
}

// Appends a NUL-terminated item to a double-NUL list, truncating as Windows
// does when the buffer is too small. Returns the new used length.
static uint32_t append_item(uint32_t out, uint32_t size, uint32_t used,
                            const char *item) {
    if (size < 2) return used;
    for (const char *p = item; *p && used + 2 < size; ++p)
        recomp_write8(out + used++, (uint8_t)*p);
    recomp_write8(out + used++, 0);
    return used;
}

// Walks the file once. section == NULL lists sections; key == NULL lists keys
// of `section`; otherwise copies the value into `value`. Returns 1 if the
// requested key was found.
static int scan_profile(const char *path, const char *section, const char *key,
                        char *value, size_t value_size,
                        uint32_t list_out, uint32_t list_size, uint32_t *list_used) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0;

    char line[LINE_MAX_LEN];
    int in_section = 0, found = 0;
    while (fgets(line, sizeof(line), file)) {
        char *text = trim(line);
        if (!*text || *text == ';' || *text == '#') continue;

        if (*text == '[') {
            char *close = strchr(text, ']');
            if (!close) continue;
            *close = '\0';
            char *name = trim(text + 1);
            if (!section) {
                *list_used = append_item(list_out, list_size, *list_used, name);
            }
            in_section = section && strcasecmp(name, section) == 0;
            continue;
        }
        if (!in_section) continue;

        char *equals = strchr(text, '=');
        if (!equals) continue;
        *equals = '\0';
        char *name = trim(text);
        char *data = trim(equals + 1);

        if (!key) {
            *list_used = append_item(list_out, list_size, *list_used, name);
            continue;
        }
        if (strcasecmp(name, key) != 0) continue;

        // One pair of matching surrounding quotes is removed.
        size_t length = strlen(data);
        if (length >= 2 && (data[0] == '"' || data[0] == '\'') &&
            data[length - 1] == data[0]) {
            data[length - 1] = '\0';
            ++data;
        }
        snprintf(value, value_size, "%s", data);
        found = 1;
        break;
    }
    fclose(file);
    return found;
}

static void resolve_profile(uint32_t file_name, char *path, size_t path_size) {
    const char *guest = file_name ? (const char *)recomp_ptr(file_name) : "win.ini";
    win32_translate_path(guest, path, path_size);
}

// (lpAppName, lpKeyName, lpDefault, lpReturnedString, nSize, lpFileName)
WIN32_IMPORT(kernel32, GetPrivateProfileStringA) {
    uint32_t app = ARG32(0), key = ARG32(1), fallback = ARG32(2);
    uint32_t out = ARG32(3), size = ARG32(4), file_name = ARG32(5);

    char path[1024];
    resolve_profile(file_name, path, sizeof(path));

    const char *section = app ? (const char *)recomp_ptr(app) : NULL;
    const char *key_name = key ? (const char *)recomp_ptr(key) : NULL;

    if (!out || size == 0) { return_stdcall(cpu, 0, 6); return; }

    // List forms: sections, or the keys of one section.
    if (!section || !key_name) {
        uint32_t used = 0;
        scan_profile(path, section, NULL, NULL, 0, out, size, &used);
        if (used == 0) recomp_write8(out, 0);
        // Terminate the list with an extra NUL.
        if (used < size) recomp_write8(out + used, 0);
        else recomp_write8(out + size - 1, 0);
        return_stdcall(cpu, used ? used - 1 : 0, 6);
        return;
    }

    char value[LINE_MAX_LEN];
    if (!scan_profile(path, section, key_name, value, sizeof(value), 0, 0, NULL)) {
        // Missing: the default, with trailing blanks removed.
        snprintf(value, sizeof(value), "%s",
                 fallback ? (const char *)recomp_ptr(fallback) : "");
        size_t length = strlen(value);
        while (length && value[length - 1] == ' ') value[--length] = '\0';
    }

    uint32_t length = (uint32_t)strlen(value);
    uint32_t copy = length < size - 1 ? length : size - 1;
    memcpy(recomp_ptr(out), value, copy);
    recomp_write8(out + copy, 0);
    return_stdcall(cpu, copy, 6);
}

// (lpAppName, lpKeyName, nDefault, lpFileName)
WIN32_IMPORT(kernel32, GetPrivateProfileIntA) {
    uint32_t app = ARG32(0), key = ARG32(1), fallback = ARG32(2), file_name = ARG32(3);

    char path[1024];
    resolve_profile(file_name, path, sizeof(path));
    const char *section = app ? guest_ptr(app) : NULL;
    const char *name = key ? guest_ptr(key) : NULL;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char value[LINE_MAX_LEN];
    if (!section || !name || !scan_profile(path, section, name, value, sizeof(value), 0, 0, NULL)) {
        return_stdcall(cpu, fallback, 4);
        return;
    }
    // A present but non-numeric value reads as 0, not as the default.
    char *text = trim(value);
    long parsed = (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
                      ? strtol(text + 2, NULL, 16)
                      : strtol(text, NULL, 10);
    return_stdcall(cpu, (uint32_t)(int32_t)parsed, 4);
}
