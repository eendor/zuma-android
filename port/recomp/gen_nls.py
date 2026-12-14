"""Snapshot the build host's Win32 NLS character masks for the Android guest.

GetStringTypeW returns a WORD per UTF-16 code unit, not host wchar_t or
Unicode scalar. Query its public API once at build time: Android's isw*
functions do not expose the three Windows flag sets (or surrogate masks).
The generated file contains only character classes, not game data.
"""
import argparse
import ctypes
from pathlib import Path


def case_tables(word):
    # These are non-linguistic LCMAP_LOWERCASE/UPPERCASE, NOT Unicode's
    # expanding str.upper()/lower(). Include supplementary characters.
    mapper = ctypes.WinDLL("kernel32", use_last_error=True).LCMapStringEx
    ptr = ctypes.POINTER(word)
    mapper.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ptr, ctypes.c_int,
                       ptr, ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p,
                       ctypes.c_ssize_t]
    mapper.restype = ctypes.c_int
    lines = ["typedef struct { uint32_t first, last; int32_t delta; } CaseRange;"]
    for name, flag in (("lower", 0x100), ("upper", 0x200)):
        ranges = []
        for start in range(0, 0x110000, 0x800):
            if start == 0xd800:  # isolated surrogate units map to themselves
                continue
            original = ''.join(map(chr, range(start, start + 0x800)))
            raw = original.encode('utf-16le')
            units = len(raw) // 2
            src = (word * units).from_buffer_copy(raw)
            dst = (word * units)()
            n = mapper("", flag, src, units, dst, units, None, None, 0)
            if n != units:
                raise RuntimeError(f"case mapping {name} at U+{start:04X} changed width: {n}")
            mapped = bytes(dst).decode('utf-16le')
            if len(mapped) != len(original):
                raise ValueError("non-simple Windows case mapping")
            for cp, result in enumerate(map(ord, mapped), start):
                delta = result - cp
                if not delta:
                    continue
                if ranges and ranges[-1][1] == cp - 1 and ranges[-1][2] == delta:
                    ranges[-1][1] = cp
                else:
                    ranges.append([cp, cp, delta])
        lines.append(f"static const CaseRange {name}[] = {{")
        for first, last, delta in ranges:
            lines.append(f"    {{{first:#x}, {last:#x}, {delta}}},")
        lines += ["};", ""]
    lines += ["uint32_t win32_nls_case(uint32_t cp, int to_upper) {",
              "    const CaseRange *r = to_upper ? upper : lower;",
              "    size_t lo = 0, hi = to_upper ? sizeof(upper)/sizeof(*r) : sizeof(lower)/sizeof(*r);",
              "    while (lo < hi) {", "        size_t mid = lo + (hi-lo)/2;",
              "        if (cp < r[mid].first) hi = mid;",
              "        else if (cp > r[mid].last) lo = mid + 1;",
              "        else return (uint32_t)((int32_t)cp + r[mid].delta);",
              "    }", "    return cp;", "}", ""]
    return lines


def locale_tables():
    info = ctypes.WinDLL("kernel32", use_last_error=True).GetLocaleInfoEx
    info.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_wchar_p, ctypes.c_int]
    info.restype = ctypes.c_int
    lines = ["typedef struct { uint16_t type; const uint16_t *text; } LocaleEntry;"]
    for name, tag in (("english", "en-US"), ("invariant", "")):
        lines.append(f"static const LocaleEntry {name}[] = {{")
        # Include regional settings, calendar patterns, day and month names,
        # and code pages. LOCALE_FONTSIGNATURE returns a binary structure.
        for kind in (*range(1, 0x100), *range(0x1000, 0x1020)):
            if kind == 0x58:
                continue
            length = info(tag, kind | 0x80000000, None, 0)  # LOCALE_NOUSEROVERRIDE
            if not length:
                continue
            buf = ctypes.create_unicode_buffer(length)
            if info(tag, kind | 0x80000000, buf, length) != length:
                raise ctypes.WinError(ctypes.get_last_error())
            units = (ctypes.c_uint16 * length).from_buffer(buf)
            values = ", ".join(f"{unit:#x}" for unit in units)
            lines.append(f"    {{{kind:#x}, (const uint16_t[]){{{values}}}}},")
        lines.append("};")
    lines += [
        "", "const uint16_t *win32_nls_locale_info(uint32_t type, int use_invariant) {",
        "    const LocaleEntry *entries = use_invariant ? invariant : english;",
        "    size_t n = use_invariant ? sizeof(invariant)/sizeof(*entries)",
        "                             : sizeof(english)/sizeof(*entries);",
        "    for (size_t i = 0; i < n; ++i)",
        "        if (entries[i].type == type) return entries[i].text;",
        "    return NULL;", "}", "",
    ]
    return lines


def render():
    word = ctypes.c_uint16
    classify = ctypes.WinDLL("kernel32", use_last_error=True).GetStringTypeW
    classify.argtypes = [ctypes.c_uint32, ctypes.POINTER(word), ctypes.c_int,
                         ctypes.POINTER(word)]
    classify.restype = ctypes.c_int
    units = (word * 65536)(*range(65536))
    types = [(word * len(units))() for _ in range(3)]
    for flag, result in zip((1, 2, 4), types):
        if not classify(flag, units, len(units), result):
            raise ctypes.WinError(ctypes.get_last_error())

    lines = ["// Generated by recomp/gen_nls.py. Do not edit.",
             "#include <stdint.h>", "#include <stddef.h>", "",
             "static const struct { uint16_t start, mask[3]; } ranges[] = {"]
    previous = None
    for start, masks in enumerate(zip(*types)):
        if masks != previous:
            lines.append("    {0x%04x, {0x%04x, 0x%04x, 0x%04x}}," % (start, *masks))
            previous = masks
    lines += ["};", "", "uint16_t win32_nls_mask(uint16_t unit, unsigned column) {",
              "    size_t lo = 0, hi = sizeof(ranges) / sizeof(ranges[0]);",
              "    while (lo + 1 < hi) {", "        size_t mid = lo + (hi - lo) / 2;",
              "        if (ranges[mid].start <= unit) lo = mid; else hi = mid;",
              "    }", "    return ranges[lo].mask[column];", "}", ""]
    lines.extend(case_tables(word))
    lines.extend(locale_tables())
    return "\n".join(lines)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    text = render()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text, encoding="utf-8")
