// The CRT builds its ctype tables through this API before game initialization.
// Do not consult the Android process locale; the output is Windows WORD masks.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <string.h>

static const uint32_t kEnglish = 0x0409u;
static const uint32_t kInvariant = 0x007fu;

uint16_t win32_nls_mask(uint16_t unit, unsigned column);
const uint16_t *win32_nls_locale_info(uint32_t type, int invariant);

WIN32_IMPORT(kernel32, GetStringTypeW) {
    uint32_t type = ARG32(0), src = ARG32(1), dst = ARG32(3);
    int32_t count = (int32_t)ARG32(2);
    if (!src || !dst || src == dst || !count) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 4);
        return;
    }
    unsigned column;
    switch (type) {
        case 1: column = 0; break; // CT_CTYPE1
        case 2: column = 1; break; // CT_CTYPE2
        case 4: column = 2; break; // CT_CTYPE3
        default:
            win32_set_last_error(1004u); // ERROR_INVALID_FLAGS
            return_stdcall(cpu, 0, 4);
            return;
    }
    // Negative lengths include the terminating NUL. Explicit counts can
    // contain embedded NULs. Return one mask per unit, including surrogates.
    for (uint32_t i = 0; count < 0 || i < (uint32_t)count; ++i) {
        uint16_t unit = recomp_read16(src + 2u * i);
        recomp_write16(dst + 2u * i, win32_nls_mask(unit, column));
        if (count < 0 && !unit) break;
    }
    return_stdcall(cpu, 1, 4);
}

uint32_t win32_nls_case(uint32_t cp, int to_upper);

// Guest default: en-US, Windows-1252. The plain case flags are deliberately
// not a sort key or linguistic case conversion. Never claim to produce one.
static uint32_t locale_named(uint32_t name) {
    if (!name) return kEnglish;
    if (!recomp_read16(name)) return kInvariant;
    const char tag[] = "en-us";
    for (unsigned i = 0; i < sizeof(tag); ++i) {
        uint16_t c = recomp_read16(name + 2 * i);
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned)tag[i]) return 0;
    }
    return kEnglish;
}

static uint32_t locale_id(uint32_t id) {
    if (id == 0x400 || id == 0x800 || id == 9) return kEnglish;
    return id == kEnglish || id == kInvariant ? id : 0;
}

static void map_case(Cpu *cpu, uint32_t locale, unsigned argc) {
    uint32_t flags = ARG32(1) & ~0x80000000u, src = ARG32(2), dst = ARG32(4);
    int32_t n = (int32_t)ARG32(3), cap = (int32_t)ARG32(5);
    // LCMapStringW has six arguments. Only LCMapStringEx validates
    // its three additional arguments, in its own wrapper.
    if (!src || !n || cap < 0 || (cap && !dst)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, argc);
        return;
    }
    if ((flags != 0x100 && flags != 0x200) || !locale) {
        win32_set_last_error(ERROR_CALL_NOT_IMPLEMENTED);
        return_stdcall(cpu, 0, argc);
        return;
    }
    if (n < 0) {
        n = 0;
        do {
            if (n == INT32_MAX) {
                win32_set_last_error(ERROR_INVALID_PARAMETER);
                return_stdcall(cpu, 0, argc);
                return;
            }
            ++n;
        } while (recomp_read16(src + 2u * ((uint32_t)n - 1u)));
    }
    if (!cap) { return_stdcall(cpu, (uint32_t)n, argc); return; }
    if (cap < n) {
        win32_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return_stdcall(cpu, 0, argc);
        return;
    }
    for (int32_t i = 0; i < n; ++i) {
        uint32_t off = 2u * (uint32_t)i, cp = recomp_read16(src + off);
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < n) {
            uint32_t low = recomp_read16(src + off + 2);
            if (low >= 0xdc00 && low <= 0xdfff) {
                cp = win32_nls_case(0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00,
                                    flags == 0x200) - 0x10000;
                recomp_write16(dst + off, (uint16_t)(0xd800 + (cp >> 10)));
                recomp_write16(dst + off + 2, (uint16_t)(0xdc00 + (cp & 0x3ff)));
                ++i;
                continue;
            }
        }
        recomp_write16(dst + off, (uint16_t)win32_nls_case(cp, flags == 0x200));
    }
    return_stdcall(cpu, (uint32_t)n, argc);
}

WIN32_IMPORT(kernel32, LCMapStringEx) {
    if (ARG32(6) || ARG32(7) || ARG32(8)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 9);
        return;
    }
    map_case(cpu, locale_named(ARG32(0)), 9);
}

WIN32_IMPORT(kernel32, LCMapStringW) {
    map_case(cpu, locale_id(ARG32(0)), 6);
}

WIN32_IMPORT(kernel32, GetUserDefaultLCID) {
    return_stdcall(cpu, kEnglish, 0);
}

WIN32_IMPORT(kernel32, IsValidLocale) {
    return_stdcall(cpu, locale_id(ARG32(0)) != 0, 2);
}

WIN32_IMPORT(kernel32, IsDBCSLeadByteEx) {
    uint32_t page = ARG32(0);
    uint8_t byte = ARG8(1);
    bool lead = false;
    switch (page) {
        case 932: lead = (byte >= 0x81 && byte <= 0x9f) || (byte >= 0xe0 && byte <= 0xfc); break;
        case 936: case 949: case 950: lead = byte >= 0x81 && byte <= 0xfe; break;
        case 1361: lead = (byte >= 0x84 && byte <= 0xd3) ||
                          (byte >= 0xd8 && byte <= 0xde) || (byte >= 0xe0 && byte <= 0xf9); break;
    }
    return_stdcall(cpu, lead, 2);
}

static void locale_info(Cpu *cpu, uint32_t locale, bool wide) {
    uint32_t type = ARG32(1), dst = ARG32(2);
    int32_t cap = (int32_t)ARG32(3);
    bool numeric = (type & 0x20000000u) != 0;
    const uint16_t *text = locale
        ? win32_nls_locale_info(type & 0xffffu, locale == kInvariant) : NULL;
    uint32_t error = ERROR_INVALID_PARAMETER;
    if (!text || cap < 0 || (cap && !dst)) goto fail;

    int32_t count = 1;
    while (text[count - 1]) ++count;
    int32_t needed = numeric ? (wide ? 2 : 4) : count;
    if (!cap) { return_stdcall(cpu, needed, 4); return; }
    if (cap < needed) { error = ERROR_INSUFFICIENT_BUFFER; goto fail; }
    if (numeric) {
        unsigned base = (type & 0xffffu) == 1 ? 16 : 10; // LOCALE_ILANGUAGE is hex
        uint32_t value = 0;
        for (int32_t i = 0; i < count - 1; ++i) {
            unsigned digit = text[i] >= 'A' ? (text[i] | 32u) - 'a' + 10u : text[i] - '0';
            if (digit >= base) goto fail;
            value = value * base + digit;
        }
        recomp_write32(dst, value);
    } else if (wide) {
        memcpy(guest_ptr(dst), text, (size_t)count * 2);
    } else {
        for (int32_t i = 0; i < count; ++i)
            recomp_write8(dst + i, text[i] < 256 ? text[i] : '?');
    }
    return_stdcall(cpu, needed, 4);
    return;
fail:
    win32_set_last_error(error);
    return_stdcall(cpu, 0, 4);
}

WIN32_IMPORT(kernel32, GetLocaleInfoA) { locale_info(cpu, locale_id(ARG32(0)), false); }
WIN32_IMPORT(kernel32, GetLocaleInfoW) { locale_info(cpu, locale_id(ARG32(0)), true); }
WIN32_IMPORT(kernel32, GetLocaleInfoEx) { locale_info(cpu, locale_named(ARG32(0)), true); }

WIN32_IMPORT(kernel32, EnumSystemLocalesW) {
    uint32_t callback = ARG32(0), flags = ARG32(1);
    if (!callback || (flags != 1 && flags != 2)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 2);
        return;
    }
    static const uint16_t english[] = {'0', '0', '0', '0', '0', '4', '0', '9', 0};
    cpu->esp -= 20;
    uint32_t args[] = { cpu->esp };
    memcpy(guest_ptr(cpu->esp), english, sizeof(english));
    recomp_call_guest(cpu, callback, 1, args);
    cpu->esp += 20;
    return_stdcall(cpu, 1, 2);
}

static uint16_t next_compare_unit(uint32_t *p, int32_t *length, uint32_t flags) {
    while (*length != 0) {
        uint16_t ch = recomp_read16(*p);
        if (!ch) return 0;
        *p += 2;
        if (*length > 0) --*length;
        if ((flags & 4) && (win32_nls_mask(ch, 0) & (0x8 | 0x10))) continue;
        return ch;
    }
    return 0;
}

static void compare_strings(Cpu *cpu, uint32_t locale, unsigned argc) {
    uint32_t flags = ARG32(1), a = ARG32(2), b = ARG32(4);
    int32_t na = (int32_t)ARG32(3), nb = (int32_t)ARG32(5);
    if (!locale || !a || !b) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, argc);
        return;
    }
    // en-US/invariant: compare letter weights first, and preserve a case
    // tie-break unless NORM_IGNORECASE is set.
    int tie = 0;
    for (;;) {
        uint16_t ca = next_compare_unit(&a, &na, flags);
        uint16_t cb = next_compare_unit(&b, &nb, flags);
        uint32_t la = win32_nls_case(ca, 0), lb = win32_nls_case(cb, 0);
        if (la != lb) { return_stdcall(cpu, la < lb ? 1 : 3, argc); return; }
        if (!ca) break;
        if (!tie && ca != cb && !(flags & 1)) tie = ca > cb ? -1 : 1;
    }
    return_stdcall(cpu, 2 + tie, argc);
}

WIN32_IMPORT(kernel32, CompareStringW) { compare_strings(cpu, locale_id(ARG32(0)), 6); }
WIN32_IMPORT(kernel32, CompareStringEx) {
    if (ARG32(6) || ARG32(7) || ARG32(8)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 9);
        return;
    }
    compare_strings(cpu, locale_named(ARG32(0)), 9);
}
