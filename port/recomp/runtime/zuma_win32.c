// The imports of the game that the shared runtime does not provide: ANSI
// forms of what it has in wide form, a GDI that only keeps the game's
// bookkeeping consistent, and networking, registry and COM reported absent.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

int win32_translate_path(const char *guest, char *out, size_t out_size);
const char *win32_get_install_dir(void);
void win32_post_input(uint32_t message, uint32_t wparam, uint32_t lparam);
uint32_t win32_input_window(void);

#define RET(module, name, value, argc) \
    WIN32_IMPORT(module, name) { return_stdcall(cpu, (uint32_t)(value), argc); }

#define DESKTOP_DC  0x00050001u

static uint32_t guest_string(const char *text, size_t size) {
    uint32_t at = guest_alloc_zeroed((uint32_t)size + 2);
    if (at) memcpy(guest_ptr(at), text, size);
    return at;
}

static uint32_t copy_out(uint32_t buffer, uint32_t capacity, const char *text) {
    uint32_t length = (uint32_t)strlen(text);
    if (length >= capacity) return length + 1;
    memcpy(guest_ptr(buffer), text, length + 1);
    return length;
}

// ---------------------------------------------------------------------------
// kernel32
// ---------------------------------------------------------------------------
WIN32_IMPORT(kernel32, CompareStringA) {
    uint32_t flags = ARG32(1);
    const char *a = guest_ptr(ARG32(2)), *b = guest_ptr(ARG32(4));
    int na = (int)ARG32(3), nb = (int)ARG32(5);
    if (na < 0) na = (int)strlen(a);
    if (nb < 0) nb = (int)strlen(b);
    int result = 0;
    for (int i = 0; !result && i < na && i < nb; ++i) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (flags & 1u) { x = tolower(x); y = tolower(y); }
        result = x - y;
    }
    if (!result) result = na - nb;
    return_stdcall(cpu, result < 0 ? 1 : result > 0 ? 3 : 2, 6);
}

WIN32_IMPORT(kernel32, LCMapStringA) {
    uint32_t flags = ARG32(1), out = ARG32(4), capacity = ARG32(5);
    const unsigned char *in = guest_ptr(ARG32(2));
    int count = (int)ARG32(3);
    if (count < 0) count = (int)strlen((const char *)in) + 1;
    if (!capacity) { return_stdcall(cpu, count, 6); return; }
    if ((uint32_t)count > capacity) {
        win32_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return_stdcall(cpu, 0, 6);
        return;
    }
    unsigned char *to = guest_ptr(out);
    for (int i = 0; i < count; ++i)
        to[i] = (flags & 0x100u) ? tolower(in[i]) : (flags & 0x200u) ? toupper(in[i]) : in[i];
    return_stdcall(cpu, count, 6);
}

WIN32_IMPORT(kernel32, GetStringTypeA) {
    uint32_t type = ARG32(1), out = ARG32(4);
    const unsigned char *in = guest_ptr(ARG32(2));
    int count = (int)ARG32(3);
    if (count < 0) count = (int)strlen((const char *)in) + 1;
    for (int i = 0; i < count; ++i) {
        int c = in[i];
        uint16_t mask = 0;
        if (type == 1) {
            mask = 0x200;
            if (isupper(c)) mask |= 0x101;
            if (islower(c)) mask |= 0x102;
            if (isdigit(c)) mask |= 0x004;
            if (isspace(c)) mask |= 0x008;
            if (ispunct(c)) mask |= 0x010;
            if (iscntrl(c)) mask |= 0x020;
            if (c == ' ' || c == '\t') mask |= 0x040;
            if (isxdigit(c)) mask |= 0x080;
        }
        recomp_write16(out + 2 * i, mask);
    }
    return_stdcall(cpu, 1, 5);
}

WIN32_IMPORT(kernel32, EnumSystemLocalesA) {
    uint32_t callback = ARG32(0);
    uint32_t name = guest_string("00000409", 8);
    recomp_call_guest(cpu, callback, 1, &name);
    guest_free(name);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, GetEnvironmentStrings) {
    return_stdcall(cpu, guest_string("SystemDrive=C:\0", 15), 0);
}
WIN32_IMPORT(kernel32, FreeEnvironmentStringsA) {
    guest_free(ARG32(0));
    return_stdcall(cpu, 1, 1);
}
RET(kernel32, SetEnvironmentVariableA, 1, 2)

WIN32_IMPORT(kernel32, GetFullPathNameA) {
    uint32_t capacity = ARG32(1), buffer = ARG32(2), part = ARG32(3);
    char host[1024], full[1100];
    const char *root = win32_get_install_dir();
    if (!win32_translate_path(guest_ptr(ARG32(0)), host, sizeof(host))) {
        return_stdcall(cpu, 0, 4);
        return;
    }
    const char *rest = strncmp(host, root, strlen(root)) == 0 ? host + strlen(root) : host;
    while (*rest == '/') ++rest;
    snprintf(full, sizeof(full), "C:\\Zuma\\%s", rest);
    for (char *p = full; *p; ++p)
        if (*p == '/') *p = '\\';
    uint32_t length = copy_out(buffer, capacity, full);
    if (part && length < capacity) {
        char *last = strrchr(full, '\\');
        recomp_write32(part, buffer + (uint32_t)(last + 1 - full));
    }
    return_stdcall(cpu, length, 4);
}

WIN32_IMPORT(kernel32, RemoveDirectoryA) {
    char host[1024];
    int ok = win32_translate_path(guest_ptr(ARG32(0)), host, sizeof(host)) && rmdir(host) == 0;
    return_stdcall(cpu, ok, 1);
}

WIN32_IMPORT(kernel32, GetStartupInfoA) {
    uint32_t info = ARG32(0);
    memset(guest_ptr(info), 0, 68);
    recomp_write32(info, 68);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, GetSystemDirectoryA) {
    return_stdcall(cpu, copy_out(ARG32(0), ARG32(1), "C:\\Windows\\System32"), 2);
}
WIN32_IMPORT(kernel32, GetWindowsDirectoryA) {
    return_stdcall(cpu, copy_out(ARG32(0), ARG32(1), "C:\\Windows"), 2);
}

WIN32_IMPORT(kernel32, GetVersionExA) {
    uint32_t info = ARG32(0), size = recomp_read32(info);
    if (size < 148 || size > 156) { return_stdcall(cpu, 0, 1); return; }
    memset(guest_ptr(info + 4), 0, size - 4);
    recomp_write32(info + 4, 5);       // Windows XP
    recomp_write32(info + 8, 1);
    recomp_write32(info + 12, 2600);
    recomp_write32(info + 16, 2);
    return_stdcall(cpu, 1, 1);
}

RET(kernel32, HeapCreate, 0x00660000u, 3)
RET(kernel32, HeapDestroy, 1, 1)

WIN32_IMPORT(kernel32, InterlockedIncrement) {
    int32_t *target = guest_ptr(ARG32(0));
    return_stdcall(cpu, (uint32_t)__atomic_add_fetch(target, 1, __ATOMIC_SEQ_CST), 1);
}
WIN32_IMPORT(kernel32, InterlockedDecrement) {
    int32_t *target = guest_ptr(ARG32(0));
    return_stdcall(cpu, (uint32_t)__atomic_sub_fetch(target, 1, __ATOMIC_SEQ_CST), 1);
}
WIN32_IMPORT(kernel32, InterlockedExchange) {
    int32_t *target = guest_ptr(ARG32(0));
    return_stdcall(cpu, (uint32_t)__atomic_exchange_n(target, (int32_t)ARG32(1),
                                                      __ATOMIC_SEQ_CST), 2);
}

WIN32_IMPORT(kernel32, IsBadWritePtr) { return_stdcall(cpu, ARG32(0) == 0, 2); }
WIN32_IMPORT(kernel32, MulDiv) {
    int64_t product = (int64_t)(int32_t)ARG32(0) * (int32_t)ARG32(1);
    int32_t divisor = (int32_t)ARG32(2);
    int32_t result = -1;
    if (divisor) {
        int64_t half = (divisor < 0 ? -(int64_t)divisor : divisor) / 2;
        result = (int32_t)((product + (product < 0 ? -half : half)) / divisor);
    }
    return_stdcall(cpu, (uint32_t)result, 3);
}
RET(kernel32, SetHandleCount, ARG32(0), 1)
RET(kernel32, GetThreadPriority, 0, 1)
RET(kernel32, SetThreadPriority, 1, 2)
RET(kernel32, WriteConsoleA, 1, 5)

// Private sections and read-only archives. Snapshot file data while the
// source handle is open so a later CloseHandle cannot invalidate the view.
int win32_handle_fd(uint32_t handle);
#define MAPPING_BASE 0x00710000u
static uint32_t g_mapping_size[64], g_mapping_view[64], g_mappings;

WIN32_IMPORT(kernel32, CreateFileMappingA) {
    uint32_t size = ARG32(4), handle = 0;
    if (g_mappings < 64 && ARG32(0) != UINT32_MAX) {
        int fd = win32_handle_fd(ARG32(0));
        struct stat st;
        if (fd >= 0 && !ARG32(3) && !fstat(fd, &st) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
            if (!size) size = (uint32_t)st.st_size;
            uint32_t view = size <= st.st_size ? guest_alloc(size) : 0;
            uint32_t done = 0;
            while (view && done < size) {
                ssize_t n = pread(fd, guest_ptr(view + done), size - done, done);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                done += n;
            }
            if (done == size) {
                g_mapping_view[g_mappings] = view;
                g_mapping_size[g_mappings] = size;
                handle = MAPPING_BASE + 4 * g_mappings++;
            } else if (view) guest_free(view);
        }
    } else if (g_mappings < 64) {
        g_mapping_size[g_mappings] = size ? size : 65536;
        handle = MAPPING_BASE + 4 * g_mappings++;
    }
    return_stdcall(cpu, handle, 6);
}
WIN32_IMPORT(kernel32, MapViewOfFile) {
    uint32_t i = (ARG32(0) - MAPPING_BASE) / 4, view = 0;
    uint32_t offset = ARG32(3);
    if (i < g_mappings && !ARG32(2) && offset < g_mapping_size[i] &&
        ARG32(4) <= g_mapping_size[i] - offset) {
        if (!g_mapping_view[i]) g_mapping_view[i] = guest_alloc_zeroed(g_mapping_size[i]);
        if (g_mapping_view[i]) view = g_mapping_view[i] + offset;
    }
    return_stdcall(cpu, view, 5);
}
RET(kernel32, UnmapViewOfFile, 1, 1)

// ---------------------------------------------------------------------------
// user32
// ---------------------------------------------------------------------------
WIN32_IMPORT(user32, BeginPaint) {
    memset(guest_ptr(ARG32(1)), 0, 64);
    recomp_write32(ARG32(1), DESKTOP_DC);
    return_stdcall(cpu, DESKTOP_DC, 2);
}
RET(user32, EndPaint, 1, 2)
RET(user32, AdjustWindowRectEx, 1, 4)
RET(user32, ChangeDisplaySettingsA, 0, 2)
// A caret exists exactly while a text box has focus, so it drives the keyboard.
void zuma_text_focus(bool focused);
void zuma_caret_moved(int32_t y);
WIN32_IMPORT(user32, CreateCaret) {
    zuma_text_focus(true);
    return_stdcall(cpu, 1, 4);
}
WIN32_IMPORT(user32, DestroyCaret) {
    zuma_text_focus(false);
    return_stdcall(cpu, 1, 0);
}
WIN32_IMPORT(user32, SetCaretPos) {
    zuma_caret_moved((int32_t)ARG32(1));
    return_stdcall(cpu, 1, 2);
}
RET(user32, ShowCaret, 1, 1)
RET(user32, HideCaret, 1, 1)
RET(user32, CreateCursor, 0x00030002u, 7)
RET(user32, DestroyCursor, 1, 1)
RET(user32, SetCursor, 0x00030001u, 1)
RET(user32, DefWindowProcW, 0, 4)
RET(user32, DrawTextA, 12, 5)
RET(user32, DrawTextExA, 12, 6)
RET(user32, EndDialog, 1, 2)
RET(user32, EnumWindows, 1, 2)
RET(user32, FillRect, 1, 3)
RET(user32, GetDesktopWindow, 0x00010002u, 0)
RET(user32, GetDlgItem, 0, 2)
RET(user32, GetFocus, win32_input_window(), 0)
RET(user32, SetFocus, win32_input_window(), 1)
RET(user32, GetSysColor, 0x00c0c0c0u, 1)
RET(user32, GetSysColorBrush, 0x00060001u, 1)
RET(user32, GetWindowTextA, 0, 3)
RET(user32, SetWindowTextA, 1, 2)
RET(user32, IsDialogMessageA, 0, 2)
RET(user32, IsIconic, 0, 1)
RET(user32, IsWindowVisible, 1, 1)
RET(user32, MoveWindow, 1, 6)
RET(user32, ReleaseCapture, 1, 0)
RET(user32, SetCapture, 0, 1)
RET(user32, SetTimer, ARG32(1) ? ARG32(1) : 1, 4)
RET(user32, PostThreadMessageA, 1, 4)
RET(user32, WindowFromPoint, win32_input_window(), 2)


WIN32_IMPORT(user32, OffsetRect) {
    uint32_t rect = ARG32(0);
    for (int i = 0; i < 4; ++i)
        recomp_write32(rect + 4 * i, recomp_read32(rect + 4 * i) + ARG32(1 + (i & 1)));
    return_stdcall(cpu, 1, 3);
}

static void screen_rect(uint32_t at) {
    recomp_write32(at, 0);
    recomp_write32(at + 4, 0);
    recomp_write32(at + 8, DESKTOP_WIDTH);
    recomp_write32(at + 12, DESKTOP_HEIGHT);
}

WIN32_IMPORT(user32, GetWindowInfo) {
    uint32_t info = ARG32(1);
    memset(guest_ptr(info + 4), 0, 56);
    screen_rect(info + 4);
    screen_rect(info + 20);
    recomp_write32(info + 44, 1);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(user32, GetWindowPlacement) {
    uint32_t placement = ARG32(1);
    memset(guest_ptr(placement + 4), 0, 40);
    recomp_write32(placement + 8, 1);   // SW_SHOWNORMAL
    screen_rect(placement + 28);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(user32, DialogBoxIndirectParamA) {
    fprintf(stderr, "guest opened a dialog box; answering OK\n");
    return_stdcall(cpu, 1, 5);
}

WIN32_IMPORT(user32, MessageBoxW) {
    char text[256];
    uint32_t at = ARG32(1);
    size_t i = 0;
    for (; at && i + 1 < sizeof(text) && recomp_read16(at + 2 * i); ++i)
        text[i] = (char)recomp_read16(at + 2 * i);
    text[i] = 0;
    fprintf(stderr, "guest MessageBox: %s\n", text);
    return_stdcall(cpu, 1, 4);
}

// ---------------------------------------------------------------------------
// gdi32: the game draws its own fonts and images; these keep GDI callers sane.
// ---------------------------------------------------------------------------
RET(gdi32, CreateCompatibleDC, 0x00050003u, 1)
RET(gdi32, DeleteDC, 1, 1)
RET(gdi32, CreateFontA, 0x00070001u, 14)
RET(gdi32, CreateFontIndirectA, 0x00070001u, 1)
RET(gdi32, CreateSolidBrush, 0x00060001u, 1)
RET(gdi32, SelectObject, 0x00070001u, 2)
RET(gdi32, SetBkMode, 1, 2)
RET(gdi32, SetTextColor, 0, 2)
RET(gdi32, IntersectClipRect, 2, 5)
RET(gdi32, TextOutA, 1, 5)
RET(gdi32, GetObjectA, 0, 3)

WIN32_IMPORT(gdi32, CreateDIBSection) {
    uint32_t info = ARG32(1), bits_out = ARG32(3);
    int32_t width = (int32_t)recomp_read32(info + 4), height = (int32_t)recomp_read32(info + 8);
    uint32_t bpp = recomp_read16(info + 14);
    if (height < 0) height = -height;
    uint32_t bits = width > 0 && width <= 4096 && height <= 4096
        ? guest_alloc_zeroed((((uint32_t)width * bpp + 31) / 32) * 4 * (uint32_t)height) : 0;
    if (bits_out) recomp_write32(bits_out, bits);
    return_stdcall(cpu, bits ? 0x00080001u : 0, 6);
}

WIN32_IMPORT(gdi32, GetDeviceCaps) {
    uint32_t value = 0;
    switch (ARG32(1)) {
        case 8:  value = DESKTOP_WIDTH; break;
        case 10: value = DESKTOP_HEIGHT; break;
        case 12: value = 32; break;
        case 14: value = 1; break;
        case 88: case 90: value = 96; break;
        case 116: value = 60; break;
    }
    return_stdcall(cpu, value, 2);
}

WIN32_IMPORT(gdi32, GetTextMetricsA) {
    uint32_t metrics = ARG32(1);
    memset(guest_ptr(metrics), 0, 56);
    recomp_write32(metrics, 16);
    recomp_write32(metrics + 4, 13);
    recomp_write32(metrics + 8, 3);
    recomp_write32(metrics + 20, 8);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(gdi32, GetTextExtentPoint32A) {
    recomp_write32(ARG32(3), ARG32(2) * 8);
    recomp_write32(ARG32(3) + 4, 16);
    return_stdcall(cpu, 1, 4);
}

// ---------------------------------------------------------------------------
// winmm: no mixer device, so the game keeps volume in its own BASS calls.
// ---------------------------------------------------------------------------
#define MMSYSERR_NODRIVER 6u
RET(winmm, PlaySoundA, 1, 3)
RET(winmm, mixerOpen, MMSYSERR_NODRIVER, 5)
RET(winmm, mixerClose, 0, 1)
RET(winmm, mixerGetDevCapsA, MMSYSERR_NODRIVER, 3)
RET(winmm, mixerGetLineInfoA, MMSYSERR_NODRIVER, 3)
RET(winmm, mixerGetLineControlsA, MMSYSERR_NODRIVER, 3)
RET(winmm, mixerGetControlDetailsA, MMSYSERR_NODRIVER, 3)
RET(winmm, mixerSetControlDetails, MMSYSERR_NODRIVER, 3)

// ---------------------------------------------------------------------------
// advapi32, ole32, oleaut32
// ---------------------------------------------------------------------------
RET(advapi32, RegOpenKeyA, ERROR_FILE_NOT_FOUND, 3)
RET(advapi32, RegDeleteValueA, ERROR_FILE_NOT_FOUND, 2)
RET(ole32, CoInitialize, 0, 1)
WIN32_IMPORT(ole32, CoCreateInstance) {
    recomp_write32(ARG32(4), 0);
    return_stdcall(cpu, 0x80040154u, 5);   // REGDB_E_CLASSNOTREG
}

WIN32_IMPORT(oleaut32, SysAllocString) {
    uint32_t source = ARG32(0), length = 0, result = 0;
    if (source) {
        while (recomp_read16(source + length)) length += 2;
        uint32_t block = guest_alloc_zeroed(length + 6);
        if (block) {
            recomp_write32(block, length);
            memcpy(guest_ptr(block + 4), guest_ptr(source), length);
            result = block + 4;
        }
    }
    return_stdcall(cpu, result, 1);
}
WIN32_IMPORT(oleaut32, SysFreeString) {
    if (ARG32(0)) guest_free(ARG32(0) - 4);
    return_stdcall_void(cpu, 1);
}
WIN32_IMPORT(oleaut32, VariantClear) {
    memset(guest_ptr(ARG32(0)), 0, 16);
    return_stdcall(cpu, 0, 1);
}

// ---------------------------------------------------------------------------
// wsock32: offline. The game only uses it for update and score servers.
// ---------------------------------------------------------------------------
RET(wsock32, WSAStartup, 10091, 2)
RET(wsock32, WSACleanup, 0, 0)
RET(wsock32, WSAGetLastError, 10093, 0)
RET(wsock32, socket, -1, 3)
RET(wsock32, connect, -1, 3)
RET(wsock32, send, -1, 4)
RET(wsock32, recv, -1, 4)
RET(wsock32, select, -1, 5)
RET(wsock32, closesocket, 0, 1)
RET(wsock32, ioctlsocket, -1, 3)
RET(wsock32, gethostbyname, 0, 1)
RET(wsock32, inet_addr, -1, 1)
RET(wsock32, htons, __builtin_bswap16((uint16_t)ARG32(0)), 1)
RET(wsock32, __WSAFDIsSet, 0, 2)

// version.dll is loaded dynamically; the image carries no version resource
// the game depends on.
RET(version, GetFileVersionInfoSizeA, 0, 2)
RET(version, GetFileVersionInfoA, 0, 4)
RET(version, VerQueryValueA, 0, 4)

RET(kernel32, GetConsoleCP, 437, 0)
