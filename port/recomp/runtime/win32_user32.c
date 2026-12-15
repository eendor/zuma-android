// Host implementations of the USER32 imports.
//
// On Android there is exactly one window: the activity's surface, always
// fullscreen. So window creation, sizing, z-order and activation collapse to
// bookkeeping on a single record, and the functions that would move or restack
// a desktop window succeed without doing anything, which is accurate here.
//
// Touch arrives as mouse messages (win32_post_input), and the cursor stays
// where the last finger was.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>

uint32_t guest_alloc_zeroed(uint32_t size);
uint32_t win32_input_window(void);

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------
#define MAIN_WINDOW 0x00010001u
#define WM_ACTIVATEAPP 0x001cu

typedef struct {
    uint32_t width;
    uint32_t height;
    bool     created;
} Window;

static Window g_window = { DESKTOP_WIDTH, DESKTOP_HEIGHT, 0 };

// The desktop is the game's own resolution: the renderer scales it to the
// screen, so window and screen coordinates always coincide.
static void desktop_size(uint32_t *width, uint32_t *height) {
    *width = DESKTOP_WIDTH;
    *height = DESKTOP_HEIGHT;
}
static _Atomic bool g_active = true;
static _Atomic int32_t g_cursor_x = 320;
static _Atomic int32_t g_cursor_y = 240;

void win32_set_cursor_pos(int32_t x, int32_t y) {
    atomic_store(&g_cursor_x, x);
    atomic_store(&g_cursor_y, y);
}

static pthread_mutex_t g_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_queue_ready = PTHREAD_COND_INITIALIZER;
static bool post_message(uint32_t hwnd, uint32_t message, uint32_t wparam, uint32_t lparam);
static uint32_t guest_tid(const Cpu *cpu) { return recomp_read32(cpu->fs_base + 0x24); }
static void discard_window_messages(uint32_t hwnd);

// Classes and windows are real records: each window has its own procedure and
// its own window longs (the game keeps its application pointer in one).
#define MAX_WINDOWS 16
typedef struct {
    char     name[64];
    uint32_t wndproc;
} WindowClass;
typedef struct {
    bool     used;
    uint32_t wndproc, userdata, style, exstyle, id, owner_tid;
    uint32_t extra[8];
} WindowRecord;

static WindowClass  g_classes[MAX_WINDOWS];
static unsigned     g_class_count;
static WindowRecord g_windows[MAX_WINDOWS];
static _Atomic uint32_t g_input_window = MAIN_WINDOW;

static WindowRecord *window_of(uint32_t hwnd) {
    uint32_t i = hwnd - MAIN_WINDOW;
    return i < MAX_WINDOWS && g_windows[i].used ? &g_windows[i] : NULL;
}

uint32_t win32_input_window(void) { return atomic_load(&g_input_window); }

void win32_set_input_window(uint32_t hwnd) {
    if (window_of(hwnd)) atomic_store(&g_input_window, hwnd);
}

static void class_name(uint32_t at, bool wide, char out[64]) {
    unsigned i = 0;
    for (; at >= 0x10000u && i < 63; ++i) {
        out[i] = wide ? (char)recomp_read16(at + 2 * i) : (char)recomp_read8(at + i);
        if (!out[i]) break;
    }
    out[i] = 0;
}

static void register_class(Cpu *cpu, bool wide) {
    uint32_t wndclass = ARG32(0);
    if (g_class_count == MAX_WINDOWS) { return_stdcall(cpu, 0, 1); return; }
    WindowClass *cls = &g_classes[g_class_count++];
    cls->wndproc = recomp_read32(wndclass + 4);
    class_name(recomp_read32(wndclass + 36), wide, cls->name);
    return_stdcall(cpu, 0xC100u + g_class_count - 1, 1);
}
WIN32_IMPORT(user32, RegisterClassA) { register_class(cpu, false); }
WIN32_IMPORT(user32, RegisterClassW) { register_class(cpu, true); }

static void create_window(Cpu *cpu, bool wide) {
    uint32_t class_ptr = ARG32(1);
    char name[64];
    class_name(class_ptr, wide, name);
    uint32_t wndproc = 0;
    for (unsigned i = 0; i < g_class_count; ++i)
        if (class_ptr < 0x10000u ? class_ptr == 0xC100u + i : !strcasecmp(g_classes[i].name, name))
            wndproc = g_classes[i].wndproc;
    pthread_mutex_lock(&g_queue_lock);
    unsigned slot = 0;
    while (slot < MAX_WINDOWS && g_windows[slot].used) ++slot;
    if (slot == MAX_WINDOWS) { pthread_mutex_unlock(&g_queue_lock); return_stdcall(cpu, 0, 12); return; }
    g_windows[slot] = (WindowRecord){ .used = true, .wndproc = wndproc,
        .exstyle = ARG32(0), .style = ARG32(3), .id = ARG32(9), .owner_tid = guest_tid(cpu) };
    pthread_mutex_unlock(&g_queue_lock);
    uint32_t hwnd = MAIN_WINDOW + slot;
    int32_t width = ARG32(6), height = ARG32(7);
#ifdef ZUMA_REVENGE
    fprintf(stderr,"created window %x %s %dx%d proc %x\n",hwnd,name,width,height,wndproc);
    if (strcasecmp(name, "MainWindow") != 0) {
        return_stdcall(cpu,hwnd,12);
        return;
    }
#endif
    if (width > 0) g_window.width = width;
    if (height > 0) g_window.height = height;
    g_window.created = true;
    atomic_store(&g_input_window, hwnd);
    post_message(hwnd, WM_ACTIVATEAPP, atomic_load(&g_active), 0);
    return_stdcall(cpu, hwnd, 12);
}
WIN32_IMPORT(user32, CreateWindowExA) { create_window(cpu, false); }
WIN32_IMPORT(user32, CreateWindowExW) { create_window(cpu, true); }

WIN32_IMPORT(user32, DestroyWindow) {
    pthread_mutex_lock(&g_queue_lock);
    WindowRecord *w = window_of(ARG32(0));
    bool valid = w && w->owner_tid == guest_tid(cpu);
    if (valid) { w->used = false; discard_window_messages(ARG32(0)); }
    pthread_mutex_unlock(&g_queue_lock);
    return_stdcall(cpu, valid, 1);
}

static uint32_t *window_long(uint32_t hwnd, int32_t index) {
    WindowRecord *w = window_of(hwnd);
    if (!w) return NULL;
    switch (index) {
        case -4:  return &w->wndproc;
        case -12: return &w->id;
        case -16: return &w->style;
        case -20: return &w->exstyle;
        case -21: return &w->userdata;
        default:
            return index >= 0 && index / 4 < 8 ? &w->extra[index / 4] : NULL;
    }
}

WIN32_IMPORT(user32, FindWindowA) {
    // Reporting no existing window is what a first launch sees, and is what
    // the guest's single-instance check expects.
    return_stdcall(cpu, 0, 2);
}

WIN32_IMPORT(user32, GetActiveWindow) {
    return_stdcall(cpu, g_window.created && atomic_load(&g_active) ? win32_input_window() : 0, 0);
}
WIN32_IMPORT(user32, GetForegroundWindow) {
    return_stdcall(cpu, g_window.created && atomic_load(&g_active) ? win32_input_window() : 0, 0);
}
WIN32_IMPORT(user32, SetActiveWindow)     { return_stdcall(cpu, MAIN_WINDOW, 1); }
WIN32_IMPORT(user32, SetForegroundWindow) { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, BringWindowToTop)    { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, ShowWindow)          { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(user32, UpdateWindow)        { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, EnableWindow)        { return_stdcall(cpu, 0, 2); }
WIN32_IMPORT(user32, SetWindowPos) {
    if (ARG32(0) != win32_input_window()) { return_stdcall(cpu, 0, 7); return; }
    if (!(ARG32(6) & 1u)) {  // SWP_NOSIZE
        g_window.width = (int32_t)ARG32(4) > 0 ? ARG32(4) : 0;
        g_window.height = (int32_t)ARG32(5) > 0 ? ARG32(5) : 0;
    }
    return_stdcall(cpu, 1, 7);
}
WIN32_IMPORT(user32, FlashWindow)         { return_stdcall(cpu, 0, 2); }
WIN32_IMPORT(user32, DrawMenuBar)         { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, RedrawWindow)        { return_stdcall(cpu, 1, 4); }
WIN32_IMPORT(user32, GetWindow)           { return_stdcall(cpu, 0, 2); }

static void write_rect(uint32_t rect, int32_t left, int32_t top,
                       int32_t right, int32_t bottom) {
    recomp_write32(rect + 0,  (uint32_t)left);
    recomp_write32(rect + 4,  (uint32_t)top);
    recomp_write32(rect + 8,  (uint32_t)right);
    recomp_write32(rect + 12, (uint32_t)bottom);
}

WIN32_IMPORT(user32, GetClientRect) {
    write_rect(ARG32(1), 0, 0, (int32_t)g_window.width, (int32_t)g_window.height);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(user32, GetWindowRect) {
    write_rect(ARG32(1), 0, 0, (int32_t)g_window.width, (int32_t)g_window.height);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(user32, SetRect) {
    write_rect(ARG32(0), (int32_t)ARG32(1), (int32_t)ARG32(2),
               (int32_t)ARG32(3), (int32_t)ARG32(4));
    return_stdcall(cpu, 1, 5);
}

// The window is borderless and fullscreen, so the client area already equals
// the window area and the requested rectangle needs no adjustment.
WIN32_IMPORT(user32, AdjustWindowRect) {
    return_stdcall(cpu, 1, 3);
}

// Client and screen coordinates coincide for a fullscreen window at the origin.
WIN32_IMPORT(user32, ClientToScreen) { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(user32, ScreenToClient) { return_stdcall(cpu, 1, 2); }

WIN32_IMPORT(user32, GetWindowLongA) {
    uint32_t *value = window_long(ARG32(0), (int32_t)ARG32(1));
    return_stdcall(cpu, value ? *value : 0, 2);
}
WIN32_IMPORT(user32, SetWindowLongA) {
    uint32_t *value = window_long(ARG32(0), (int32_t)ARG32(1));
    uint32_t previous = value ? *value : 0;
    if (value) *value = ARG32(2);
    return_stdcall(cpu, previous, 3);
}

// ---------------------------------------------------------------------------
// Monitors and metrics
// ---------------------------------------------------------------------------
#define MAIN_MONITOR 0x00020001u

WIN32_IMPORT(user32, MonitorFromWindow) {
    return_stdcall(cpu, MAIN_MONITOR, 2);
}

// MONITORINFO: cbSize, rcMonitor, rcWork, dwFlags
WIN32_IMPORT(user32, GetMonitorInfoA) {
    uint32_t info = ARG32(1);
    if (!info || recomp_read32(info) < 40) { return_stdcall(cpu, 0, 2); return; }
    uint32_t width, height;
    desktop_size(&width, &height);
    write_rect(info + 4,  0, 0, (int32_t)width, (int32_t)height);
    write_rect(info + 20, 0, 0, (int32_t)width, (int32_t)height);
    recomp_write32(info + 36, 1u);   // MONITORINFOF_PRIMARY
    if (recomp_read32(info) >= 72) {
        memset(guest_ptr(info + 40), 0, 32);
        memcpy(guest_ptr(info + 40), "\\\\.\\DISPLAY1", sizeof("\\\\.\\DISPLAY1"));
    }
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(user32, EnumDisplayMonitors) {
    uint32_t callback = ARG32(2);
    if (!callback) { return_stdcall(cpu, 0, 4); return; }
    uint32_t width, height;
    desktop_size(&width, &height);
    int32_t left = 0, top = 0, right = (int32_t)width, bottom = (int32_t)height;
    uint32_t clip = ARG32(1);
    if (clip) {
        int32_t rect[4];
        memcpy(rect, guest_ptr(clip), sizeof(rect));
        if (rect[0] > left) left = rect[0];
        if (rect[1] > top) top = rect[1];
        if (rect[2] < right) right = rect[2];
        if (rect[3] < bottom) bottom = rect[3];
    }
    if (right <= left || bottom <= top) { return_stdcall(cpu, 1, 4); return; }
    uint32_t args[] = { MAIN_MONITOR, ARG32(0), cpu->esp - 16, ARG32(3) };
    cpu->esp -= 16;
    write_rect(args[2], left, top, right, bottom);
    uint32_t result = recomp_call_guest(cpu, callback, 4, args);
    cpu->esp += 16;
    return_stdcall(cpu, result != 0, 4);
}

// DEVMODEA is 156 bytes; only the fields describing the current mode matter.
WIN32_IMPORT(user32, EnumDisplaySettingsA) {
    uint32_t mode_index = ARG32(1), devmode = ARG32(2);
    if (!devmode || (mode_index != 0xFFFFFFFFu && mode_index != 0xfffffffeu && mode_index > 0)) {
        return_stdcall(cpu, 0, 3);   // only one mode is offered
        return;
    }
    uint32_t width, height;
    desktop_size(&width, &height);
    recomp_write32(devmode + 40, 0x5c0000u);        // dmFields
    recomp_write32(devmode + 104, 32u);             // dmBitsPerPel
    recomp_write32(devmode + 108, width);           // dmPelsWidth
    recomp_write32(devmode + 112, height);          // dmPelsHeight
    recomp_write32(devmode + 120, 60u);             // dmDisplayFrequency
    return_stdcall(cpu, 1, 3);
}

WIN32_IMPORT(user32, GetSystemMetrics) {
    uint32_t width, height;
    desktop_size(&width, &height);
    uint32_t index = ARG32(0);
    uint32_t value;
    switch (index) {
        case 0:  value = width;  break;           // SM_CXSCREEN
        case 1:  value = height; break;           // SM_CYSCREEN
        case 4:  value = 0;  break;               // SM_CYCAPTION: borderless
        case 7:  case 8: value = 0; break;        // SM_CXBORDER/SM_CYBORDER
        case 32: case 33: value = 0; break;       // SM_CXDRAG/SM_CYDRAG
        case 43: value = 3;  break;               // SM_CMOUSEBUTTONS
        case 80: value = 1;  break;               // SM_CMONITORS
        // SM_TABLETPC: makes the game raise a caret in focused text boxes,
        // which opens the on-screen keyboard.
        case 86: value = 1;  break;
        default: value = 0;  break;
    }
    return_stdcall(cpu, value, 1);
}

WIN32_IMPORT(user32, SystemParametersInfoA) {
    return_stdcall(cpu, 1, 4);
}

// ---------------------------------------------------------------------------
// Message pump
// ---------------------------------------------------------------------------
// Fed by the Android side with window lifecycle events and touch input.
#define MSG_QUEUE_SIZE 256

typedef struct {
    uint32_t hwnd, message, wparam, lparam, owner_tid;
} GuestMessage;

typedef struct SentMessage {
    struct SentMessage *next;
    GuestMessage msg;
    uint32_t result;
    bool done;
} SentMessage;

static GuestMessage g_queue[MSG_QUEUE_SIZE];
static unsigned g_queue_count;
static SentMessage *g_sent_head, *g_sent_tail;
#define WM_QUIT 0x0012u

// Revenge's PopDRM worker has its own GetMessage loop. It must never
// drain or dispatch gameplay messages from the main thread's queue.
static bool enqueue_locked(GuestMessage msg) {
    if (g_queue_count == MSG_QUEUE_SIZE) return false;
    g_queue[g_queue_count++] = msg;
    pthread_cond_broadcast(&g_queue_ready);
    return true;
}

static bool post_thread_message(uint32_t tid, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_queue_lock);
    bool ok = tid && enqueue_locked((GuestMessage){0, msg, wp, lp, tid});
    pthread_mutex_unlock(&g_queue_lock);
    return ok;
}

static bool post_message(uint32_t hwnd, uint32_t message, uint32_t wparam, uint32_t lparam) {
    pthread_mutex_lock(&g_queue_lock);
    WindowRecord *window = window_of(hwnd);
    bool ok = window && enqueue_locked((GuestMessage){hwnd, message, wparam, lparam, window->owner_tid});
    pthread_mutex_unlock(&g_queue_lock);
    return ok;
}

// Caller holds g_queue_lock. Cancel pending synchronous requests before
// reusing a window slot; senders must not outlive their target window.
static void discard_window_messages(uint32_t hwnd) {
    unsigned n = 0;
    for (unsigned i = 0; i < g_queue_count; ++i)
        if (g_queue[i].hwnd != hwnd) g_queue[n++] = g_queue[i];
    g_queue_count = n;
    SentMessage **link = &g_sent_head;
    g_sent_tail = NULL;
    while (*link) {
        SentMessage *request = *link;
        if (request->msg.hwnd == hwnd) {
            *link = request->next;
            request->result = 0;
            request->done = true;
        } else { g_sent_tail = request; link = &request->next; }
    }
    pthread_cond_broadcast(&g_queue_ready);
}

void win32_post_input(uint32_t message, uint32_t wparam, uint32_t lparam) {
    post_message(win32_input_window(), message, wparam, lparam);
}

WIN32_IMPORT(user32, IsWindow) { return_stdcall(cpu, window_of(ARG32(0)) != NULL, 1); }
WIN32_IMPORT(user32, PostMessageA) {
    uint32_t hwnd = ARG32(0);
    bool ok = hwnd ? post_message(hwnd, ARG32(1), ARG32(2), ARG32(3))
                   : post_thread_message(guest_tid(cpu), ARG32(1), ARG32(2), ARG32(3));
    if (!ok) win32_set_last_error(1816u);
    return_stdcall(cpu, ok, 4);
}
WIN32_IMPORT(user32, PostThreadMessageA) {
    bool ok = post_thread_message(ARG32(0), ARG32(1), ARG32(2), ARG32(3));
    if (!ok) win32_set_last_error(1444u);
    return_stdcall(cpu, ok, 4);
}

// Sent messages execute only on the receiving thread, before retrieval
// of a posted message. Never run guest WndProc with the queue lock held.
static bool dispatch_sent_locked(Cpu *cpu) {
    uint32_t tid = guest_tid(cpu);
    SentMessage **link = &g_sent_head, *prev = NULL;
    while (*link && (*link)->msg.owner_tid != tid) { prev = *link; link = &(*link)->next; }
    SentMessage *request = *link;
    if (!request) return false;
    *link = request->next;
    if (g_sent_tail == request) g_sent_tail = prev;
    GuestMessage msg = request->msg;
    WindowRecord *w = window_of(msg.hwnd);
    uint32_t proc = w && w->owner_tid == tid ? w->wndproc : 0;
    pthread_mutex_unlock(&g_queue_lock);
    uint32_t args[] = {msg.hwnd, msg.message, msg.wparam, msg.lparam};
    uint32_t result = proc ? recomp_call_guest(cpu, proc, 4, args) : 0;
    pthread_mutex_lock(&g_queue_lock);
    request->result = result;
    request->done = true;
    pthread_cond_broadcast(&g_queue_ready);
    return true;
}

void win32_set_window_active(bool active) {
    if (atomic_exchange(&g_active, active) != active)
        post_message(win32_input_window(), WM_ACTIVATEAPP, active, 0);
}

// Caller holds g_queue_lock. WM_QUIT bypasses the message filters.
static bool queue_read(GuestMessage *out, uint32_t tid, uint32_t hwnd, uint32_t low, uint32_t high,
                       bool remove) {
    for (unsigned i = 0; i < g_queue_count; ++i) {
        GuestMessage item = g_queue[i];
        if (item.owner_tid != tid) continue;
        if (item.message != WM_QUIT &&
            ((hwnd && item.hwnd != (hwnd == UINT32_MAX ? 0 : hwnd)) ||
             ((low || high) && (item.message < low || item.message > high)))) continue;
        *out = item;
        if (remove) {
            --g_queue_count;
            memmove(g_queue + i, g_queue + i + 1, (g_queue_count - i) * sizeof(item));
        }
        return true;
    }
    return false;
}

// MSG on x86: hwnd, message, wParam, lParam, time, pt.x, pt.y
static void write_message(uint32_t msg, const GuestMessage *source) {
    recomp_write32(msg + 0,  source->hwnd);
    recomp_write32(msg + 4,  source->message);
    recomp_write32(msg + 8,  source->wparam);
    recomp_write32(msg + 12, source->lparam);
    recomp_write32(msg + 16, 0);
    recomp_write32(msg + 20, 0);
    recomp_write32(msg + 24, 0);
}

WIN32_IMPORT(user32, PeekMessageA) {
    uint32_t msg = ARG32(0), remove_flag = ARG32(4);
    if (!msg) { return_stdcall(cpu, 0, 5); return; }
    GuestMessage message;
    uint32_t hwnd = ARG32(1), low = ARG32(2), high = ARG32(3);
    pthread_mutex_lock(&g_queue_lock);
    while (dispatch_sent_locked(cpu)) {}
    bool available = queue_read(&message, guest_tid(cpu), hwnd, low, high, remove_flag & 1u);
    pthread_mutex_unlock(&g_queue_lock);
    if (available) write_message(msg, &message);
    return_stdcall(cpu, available, 5);
}

WIN32_IMPORT(user32, GetMessageA) {
    uint32_t msg = ARG32(0);
    if (!msg) { return_stdcall(cpu, UINT32_MAX, 4); return; }
    uint32_t hwnd = ARG32(1), low = ARG32(2), high = ARG32(3);
    GuestMessage message;
    pthread_mutex_lock(&g_queue_lock);
    for (;;) {
        while (dispatch_sent_locked(cpu)) {}
        if (queue_read(&message, guest_tid(cpu), hwnd, low, high, true)) break;
        pthread_cond_wait(&g_queue_ready, &g_queue_lock);
    }
    pthread_mutex_unlock(&g_queue_lock);
    write_message(msg, &message);
    // Zero tells the guest loop to exit, which is correct only for WM_QUIT.
    return_stdcall(cpu, message.message == WM_QUIT ? 0u : 1u, 4);
}

WIN32_IMPORT(user32, TranslateMessage) {
    return_stdcall(cpu, 0, 1);
}

// Dispatching means calling the guest's own window procedure, which is
// recompiled code. This is the host calling back into the guest, and it uses
// the same stack discipline the guest would: push the arguments, push a
// return address, then run the procedure.
int zuma_save_only;

#define WM_ZUMA_SAVE   0x8A51u       // posted by the Android side on pause
#define ZUMA_LEAVE_LEVEL 0x512150u   // thiscall on the application object

static void save_game(Cpu *cpu, uint32_t app) {
    if (!app) return;
    cpu->ecx = app;
    zuma_save_only = 1;
    recomp_call_guest(cpu, ZUMA_LEAVE_LEVEL, 0, NULL);
    zuma_save_only = 0;
    fprintf(stderr, "game saved\n");
}

WIN32_IMPORT(user32, DispatchMessageA) {
    uint32_t msg = ARG32(0);
    uint32_t args[4];
    WindowRecord *window = msg ? window_of(recomp_read32(msg)) : NULL;
    if (!window || !window->wndproc || window->owner_tid != guest_tid(cpu)) {
        return_stdcall(cpu, 0, 1);
        return;
    }
    memcpy(args, guest_ptr(msg), sizeof(args));
#ifdef ZUMA_REVENGE
    if (args[1] == 0x201 || args[1] == 0x202)
        fprintf(stderr, "touch %x window %x proc %x at %u,%u\n", args[1],args[0],window->wndproc,args[3]&65535,args[3]>>16);
#endif
    if (args[1] == WM_ZUMA_SAVE) {
        save_game(cpu, window->userdata);
        return_stdcall(cpu, 0, 1);
        return;
    }
    return_stdcall(cpu, recomp_call_guest(cpu, window->wndproc, 4, args), 1);
}

WIN32_IMPORT(user32, DefWindowProcA) {
    return_stdcall(cpu, 0, 4);
}

WIN32_IMPORT(user32, SendMessageA) {
    uint32_t args[] = { ARG32(0), ARG32(1), ARG32(2), ARG32(3) };
    uint32_t result = 0, tid = guest_tid(cpu);
    pthread_mutex_lock(&g_queue_lock);
    WindowRecord *window = window_of(args[0]);
    if (window && window->wndproc) {
        if (window->owner_tid == tid) {
            uint32_t proc = window->wndproc;
            pthread_mutex_unlock(&g_queue_lock);
            result = recomp_call_guest(cpu, proc, 4, args);
            return_stdcall(cpu, result, 4);
            return;
        }
        SentMessage request = {.msg = {args[0],args[1],args[2],args[3],window->owner_tid}};
        if (g_sent_tail) g_sent_tail->next = &request;
        else g_sent_head = &request;
        g_sent_tail = &request;
        pthread_cond_broadcast(&g_queue_ready);
        while (!request.done) {
            // A receiving thread may synchronously send a message back.
            if (!dispatch_sent_locked(cpu)) pthread_cond_wait(&g_queue_ready, &g_queue_lock);
        }
        result = request.result;
    }
    pthread_mutex_unlock(&g_queue_lock);
    return_stdcall(cpu, result, 4);
}

WIN32_IMPORT(user32, PostQuitMessage) {
    post_thread_message(guest_tid(cpu), WM_QUIT, ARG32(0), 0);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(user32, RegisterWindowMessageA) {
    // Private message ids live at or above 0xC000.
    static uint32_t next = 0xC000u;
    return_stdcall(cpu, next++, 1);
}

#ifdef ZUMA_REVENGE
WIN32_IMPORT(user32, RegisterWindowMessageW) { impl_user32__RegisterWindowMessageA(cpu); }
#endif

// ---------------------------------------------------------------------------
// Cursor and key state
// ---------------------------------------------------------------------------
WIN32_IMPORT(user32, GetCursorPos) {
    uint32_t point = ARG32(0);
    recomp_write32(point, (uint32_t)atomic_load(&g_cursor_x));
    recomp_write32(point + 4, (uint32_t)atomic_load(&g_cursor_y));
    return_stdcall(cpu, 1, 1);
}

WIN32_IMPORT(user32, SetCursorPos)   { return_stdcall(cpu, 1, 2); }
WIN32_IMPORT(user32, ClipCursor)     { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, ShowCursor)     { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(user32, LoadCursorA)    { return_stdcall(cpu, 0x00030001u, 2); }
WIN32_IMPORT(user32, LoadIconA)      { return_stdcall(cpu, 0x00040001u, 2); }
WIN32_IMPORT(user32, GetKeyState)      { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(user32, GetAsyncKeyState) { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(user32, GetKeyboardLayout) {
    return_stdcall(cpu, 0x04090409u, 1);   // en-US
}

// ---------------------------------------------------------------------------
// Device contexts, clipboard, dialogs
// ---------------------------------------------------------------------------
WIN32_IMPORT(user32, GetDC)      { return_stdcall(cpu, 0x00050001u, 1); }
WIN32_IMPORT(user32, ReleaseDC)  { return_stdcall(cpu, 1, 2); }

WIN32_IMPORT(user32, OpenClipboard)  { return_stdcall(cpu, 1, 1); }
WIN32_IMPORT(user32, CloseClipboard) { return_stdcall(cpu, 1, 0); }
WIN32_IMPORT(user32, EmptyClipboard) { return_stdcall(cpu, 1, 0); }
WIN32_IMPORT(user32, IsClipboardFormatAvailable) { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(user32, GetClipboardData) { return_stdcall(cpu, 0, 1); }
WIN32_IMPORT(user32, SetClipboardData) { return_stdcall(cpu, ARG32(1), 2); }

// A message box has no equivalent during startup on Android, and silently
// swallowing one would hide a fatal error the guest is trying to report, so
// the text is logged where it can be seen.
WIN32_IMPORT(user32, MessageBoxA) {
    uint32_t text = ARG32(1), caption = ARG32(2);
    fprintf(stderr, "guest MessageBox: [%s] %s\n",
            caption ? (const char *)recomp_ptr(caption) : "",
            text ? (const char *)recomp_ptr(text) : "");
    return_stdcall(cpu, 1, 4);   // IDOK
}
