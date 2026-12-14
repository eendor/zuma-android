// Win32 calendar data uses UTF-16 strings, eight WORDs for SYSTEMTIME, and
// 100 ns ticks since 1601 for FILETIME, regardless of the host libc layout.
#define _GNU_SOURCE
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define UNIX_EPOCH_SECONDS 11644473600ll
#define TICKS_PER_SECOND 10000000ull

static bool read_systemtime(uint32_t in, struct tm *parts, unsigned *millis) {
    if (!in) return false;
    *parts = (struct tm){
        .tm_year = (int)recomp_read16(in) - 1900,
        .tm_mon = (int)recomp_read16(in + 2) - 1,
        .tm_mday = recomp_read16(in + 6),
        .tm_hour = recomp_read16(in + 8),
        .tm_min = recomp_read16(in + 10),
        .tm_sec = recomp_read16(in + 12),
    };
    *millis = recomp_read16(in + 14);
    return *millis < 1000 && parts->tm_year >= 1601 - 1900 && parts->tm_mon >= 0 &&
           parts->tm_mon < 12 && parts->tm_mday >= 1 && parts->tm_mday <= 31 &&
           parts->tm_hour < 24 && parts->tm_min < 60 && parts->tm_sec < 60;
}

static void write_systemtime(uint32_t out, const struct tm *parts, unsigned millis) {
    uint16_t words[] = { parts->tm_year + 1900, parts->tm_mon + 1, parts->tm_wday,
                         parts->tm_mday, parts->tm_hour, parts->tm_min, parts->tm_sec, millis };
    memcpy(recomp_ptr(out), words, sizeof(words));
}

static time_t filetime_seconds(uint64_t ticks) {
    return (time_t)(ticks / TICKS_PER_SECOND) - UNIX_EPOCH_SECONDS;
}

static void calendar_error(Cpu *cpu, unsigned argc) {
    win32_set_last_error(ERROR_INVALID_PARAMETER);
    return_stdcall(cpu, 0, argc);
}

WIN32_IMPORT(kernel32, FileTimeToSystemTime) {
    uint32_t in = ARG32(0), out = ARG32(1);
    uint64_t ticks = in ? recomp_read64(in) : UINT64_MAX;
    time_t seconds = filetime_seconds(ticks);
    struct tm parts;
    if (!out || ticks >> 63 || !gmtime_r(&seconds, &parts)) {
        calendar_error(cpu, 2);
        return;
    }
    write_systemtime(out, &parts, (ticks % TICKS_PER_SECOND) / 10000u);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, SystemTimeToFileTime) {
    uint32_t out = ARG32(1);
    struct tm parts;
    unsigned millis;
    if (!out || !read_systemtime(ARG32(0), &parts, &millis)) {
        calendar_error(cpu, 2);
        return;
    }
    int day = parts.tm_mday;
    time_t seconds = timegm(&parts);
    uint64_t ticks = (uint64_t)(seconds + UNIX_EPOCH_SECONDS) * TICKS_PER_SECOND;
    if (parts.tm_mday != day || (ticks >> 63)) {
        calendar_error(cpu, 2);
        return;
    }
    recomp_write64(out, ticks + millis * 10000u);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, FileTimeToLocalFileTime) {
    uint32_t in = ARG32(0), out = ARG32(1);
    uint64_t ticks = in ? recomp_read64(in) : UINT64_MAX;
    time_t seconds = filetime_seconds(ticks);
    struct tm parts;
    if (!out || ticks >> 63 || !localtime_r(&seconds, &parts)) {
        calendar_error(cpu, 2);
        return;
    }
    recomp_write64(out, ticks + parts.tm_gmtoff * TICKS_PER_SECOND);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, SystemTimeToTzSpecificLocalTime) {
    uint32_t zone = ARG32(0), out = ARG32(2);
    struct tm parts;
    unsigned millis;
    if (!out || !read_systemtime(ARG32(1), &parts, &millis)) {
        calendar_error(cpu, 3);
        return;
    }
    time_t seconds = timegm(&parts);
    if (zone) {
        int64_t bias = (int32_t)recomp_read32(zone) + (int64_t)(int32_t)recomp_read32(zone + 84);
        seconds -= bias * 60;
    }
    if (!(zone ? gmtime_r(&seconds, &parts) : localtime_r(&seconds, &parts))) {
        calendar_error(cpu, 3);
        return;
    }
    write_systemtime(out, &parts, millis);
    return_stdcall(cpu, 1, 3);
}

static void time_zone(Cpu *cpu, bool dynamic) {
    uint32_t out = ARG32(0);
    time_t now = time(NULL);
    struct tm local;
    if (!out || !localtime_r(&now, &local)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, UINT32_MAX, 1);
        return;
    }
    // The supplied structure represents the currently active Android offset.
    // Callers passing NULL to the conversion API get the full IANA rules.
    memset(recomp_ptr(out), 0, dynamic ? 432 : 172);
    recomp_write32(out, (uint32_t)(-local.tm_gmtoff / 60));
    const char *name = local.tm_zone ? local.tm_zone : "Local";
    for (unsigned i = 0; i < 31 && name[i]; ++i) {
        recomp_write16(out + 4 + i * 2, (uint8_t)name[i]);
        if (dynamic) recomp_write16(out + 172 + i * 2, (uint8_t)name[i]);
    }
    if (dynamic) recomp_write8(out + 428, 1);
    return_stdcall(cpu, 0, 1); // TIME_ZONE_ID_UNKNOWN: fixed offset.
}

WIN32_IMPORT(kernel32, GetTimeZoneInformation) { time_zone(cpu, false); }
WIN32_IMPORT(kernel32, GetDynamicTimeZoneInformation) { time_zone(cpu, true); }

static void format_calendar(Cpu *cpu, bool date) {
    struct tm parts;
    unsigned millis;
    uint32_t flags = ARG32(1), in = ARG32(2), format = ARG32(3);
    uint32_t out = ARG32(4), capacity = ARG32(5);
    char text[128];
    if (in) {
        if (!read_systemtime(in, &parts, &millis)) { calendar_error(cpu, 6); return; }
        timegm(&parts);
    } else {
        time_t now = time(NULL);
        localtime_r(&now, &parts);
    }
    if (format) {
        char pattern[128];
        unsigned used = 0;
        bool literal = false;
        for (unsigned i = 0; used + 2 < sizeof(pattern);) {
            uint16_t unit = recomp_read16(format + i++ * 2);
            if (!unit) break;
            if (unit == '\'') { literal = !literal; continue; }
            const char *code = NULL;
            if (!literal) {
                unsigned n = 1;
                while (recomp_read16(format + (i + n - 1) * 2) == unit) ++n;
                switch (unit) {
                case 'd': if (date) code = n > 3 ? "%A" : n == 3 ? "%a" : n == 2 ? "%d" : "%e"; break;
                case 'M': code = date ? (n > 3 ? "%B" : n == 3 ? "%b" : "%m") : "%M"; break;
                case 'y': if (date) code = n > 2 ? "%Y" : "%y"; break;
                case 'H': if (!date) code = "%H"; break;
                case 'h': if (!date) code = "%I"; break;
                case 'm': if (!date) code = "%M"; break;
                case 's': if (!date) code = "%S"; break;
                case 't': if (!date) code = "%p"; break;
                }
                if (code) i += n - 1;
            }
            if (code) {
                pattern[used++] = code[0];
                pattern[used++] = code[1];
            } else {
                if (unit == '%') pattern[used++] = '%';
                pattern[used++] = unit < 128 ? (char)unit : '?';
            }
        }
        pattern[used] = '\0';
        if (!strftime(text, sizeof(text), pattern, &parts) && used) {
            calendar_error(cpu, 6);
            return;
        }
    } else if (date) {
        if (flags & 2u) strftime(text, sizeof(text), "%A, %B %d, %Y", &parts);
        else snprintf(text, sizeof(text), "%d/%d/%d", parts.tm_mon + 1, parts.tm_mday,
                      parts.tm_year + 1900);
    } else {
        unsigned hour = (unsigned)parts.tm_hour;
        unsigned display = (flags & 8u) ? hour : hour % 12 == 0 ? 12 : hour % 12;
        int offset = snprintf(text, sizeof(text), "%u", display);
        if (!(flags & 1u)) offset += snprintf(text + offset, sizeof(text) - offset, ":%02d", parts.tm_min);
        if (!(flags & 3u)) offset += snprintf(text + offset, sizeof(text) - offset, ":%02d", parts.tm_sec);
        if (!(flags & 12u)) snprintf(text + offset, sizeof(text) - offset, "%s", hour < 12 ? " AM" : " PM");
    }
    unsigned length = (unsigned)strlen(text) + 1;
    if (capacity && (!out || capacity < length)) {
        win32_set_last_error(out ? ERROR_INSUFFICIENT_BUFFER : ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 6);
        return;
    }
    if (capacity)
        for (unsigned i = 0; i < length; ++i) recomp_write16(out + i * 2, (uint8_t)text[i]);
    return_stdcall(cpu, length, 6);
}

WIN32_IMPORT(kernel32, GetDateFormatW) { format_calendar(cpu, true); }
WIN32_IMPORT(kernel32, GetTimeFormatW) { format_calendar(cpu, false); }
