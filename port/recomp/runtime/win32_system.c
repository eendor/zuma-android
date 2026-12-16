// System queries and private address ranges used by the Win32 CRTs.
#define _GNU_SOURCE
#include "recomp_runtime.h"
#include "win32_abi.h"
#include "recomp_profile.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint32_t processors(void) {
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count < 1 ? 1u : count > 32 ? 32u : (uint32_t)count;
}

WIN32_IMPORT(kernel32, GetSystemInfo) {
    uint32_t count = processors();
    uint32_t info[] = {
        0, (uint32_t)getpagesize(), 0x10000u, 0x7ffeffffu,
        UINT32_MAX >> (32 - count), count, 686u, 0x10000u, 6,
    };
    memcpy(recomp_ptr(ARG32(0)), info, sizeof(info));
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, GetLogicalProcessorInformation) {
    uint32_t out = ARG32(0), size_ptr = ARG32(1), count = processors();
    uint32_t size = 24u * count;
    uint32_t available = recomp_read32(size_ptr);
    recomp_write32(size_ptr, size);
    if (!out || available < size) {
        win32_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return_stdcall(cpu, 0, 2);
        return;
    }
    memset(recomp_ptr(out), 0, size);
    for (uint32_t i = 0; i < count; ++i) recomp_write32(out + 24u * i, 1u << i);
    return_stdcall(cpu, 1, 2);
}

// MEM_RESERVE granularity is 64 KiB. This range is separate from the heap,
// module images and worker stacks. Decommitting restores a PROT_NONE page.
#ifdef RECOMP_COMPACT
#define VM_START recomp_layout.vm_start
#define VM_LIMIT recomp_layout.vm_limit
#else
#define VM_START 0x58000000u
#define VM_LIMIT 0x60000000u
#endif
#define VM_RESERVE 0x2000u
#define VM_COMMIT  0x1000u
#define VM_RELEASE 0x8000u
#define VM_DECOMMIT 0x4000u

typedef struct { uint32_t start, end; } Reservation;
static Reservation g_reservations[256];
static unsigned g_reservation_count;
static pthread_mutex_t g_virtual_lock = PTHREAD_MUTEX_INITIALIZER;

static bool decommit(uint32_t start, uint32_t end) {
    return mmap(recomp_ptr(start), end - start, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
}

static unsigned find_reservation(uint32_t address) {
    unsigned i = 0;
    while (i < g_reservation_count && g_reservations[i].end <= address) ++i;
    return i;
}

static uint32_t virtual_alloc(uint32_t address, uint32_t size, uint32_t type, uint32_t protect) {
    uint32_t page_mask = (uint32_t)getpagesize() - 1;
    bool reserve = !address || (type & VM_RESERVE);
    uint32_t start = address & ~(reserve ? 0xffffu : page_mask);
    uint64_t requested_end = ((uint64_t)address + size + page_mask) & ~(uint64_t)page_mask;
    uint64_t length = requested_end - start;
    if (!size || !(type & (VM_COMMIT | VM_RESERVE)) || length > VM_LIMIT - VM_START ||
        (address && (start < VM_START || requested_end > VM_LIMIT)))
        return 0;

    unsigned index = find_reservation(address ? start : VM_START);
    if (!address) {
        start = VM_START;
        while (index < g_reservation_count && start + length > g_reservations[index].start)
            start = (g_reservations[index++].end + 0xffffu) & ~0xffffu;
    }
    uint32_t end = start + (uint32_t)length;
    if (end > VM_LIMIT) return 0;
    if (reserve) {
        if (g_reservation_count == sizeof(g_reservations) / sizeof(g_reservations[0]) ||
            (index < g_reservation_count && end > g_reservations[index].start))
            return 0;
    } else if (index == g_reservation_count || start < g_reservations[index].start ||
               end > g_reservations[index].end) {
        return 0;
    }

    if (type & VM_COMMIT) {
        // None of the guest's pages execute native instructions.
        int prot = protect == 1 ? PROT_NONE : PROT_READ;
        if (protect & (0x04u | 0x08u | 0x40u | 0x80u)) prot |= PROT_WRITE;
        if (mprotect(recomp_ptr(start), end - start, prot) != 0) return 0;
    }
    if (reserve) {
        memmove(g_reservations + index + 1, g_reservations + index,
                (g_reservation_count - index) * sizeof(g_reservations[0]));
        g_reservations[index] = (Reservation){ start, end };
        ++g_reservation_count;
    }
    return start;
}

WIN32_IMPORT(kernel32, VirtualAlloc) {
    uint32_t address = ARG32(0);
    pthread_mutex_lock(&g_virtual_lock);
    uint32_t result = virtual_alloc(address, ARG32(1), ARG32(2), ARG32(3));
    pthread_mutex_unlock(&g_virtual_lock);
    if (!result) win32_set_last_error(address ? 487u : ERROR_NOT_ENOUGH_MEMORY);
    return_stdcall(cpu, result, 4);
}

WIN32_IMPORT(kernel32, VirtualFree) {
    uint32_t address = ARG32(0), size = ARG32(1), type = ARG32(2);
    bool success = false;
    pthread_mutex_lock(&g_virtual_lock);
    unsigned index = find_reservation(address);
    if (index < g_reservation_count && address >= g_reservations[index].start) {
        Reservation range = g_reservations[index];
        if (type == VM_RELEASE && !size && address == range.start) {
            success = decommit(range.start, range.end);
            if (success) {
                --g_reservation_count;
                memmove(g_reservations + index, g_reservations + index + 1,
                        (g_reservation_count - index) * sizeof(g_reservations[0]));
            }
        } else if (type == VM_DECOMMIT && (size || address == range.start)) {
            uint32_t mask = (uint32_t)getpagesize() - 1;
            uint64_t end = size ? ((uint64_t)address + size + mask) & ~(uint64_t)mask : range.end;
            if (end <= range.end) success = decommit(address & ~mask, (uint32_t)end);
        }
    }
    pthread_mutex_unlock(&g_virtual_lock);
    if (!success) win32_set_last_error(ERROR_INVALID_PARAMETER);
    return_stdcall(cpu, success, 3);
}

WIN32_IMPORT(kernel32, LocalAlloc) {
    uint32_t memory = ARG32(0) & 0x40u ? guest_alloc_zeroed(ARG32(1)) : guest_alloc(ARG32(1));
    if (!memory) win32_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    return_stdcall(cpu, memory, 2);
}

WIN32_IMPORT(kernel32, LocalFree) {
    uint32_t address = ARG32(0);
    bool ok = guest_free(address);
    if (!ok) win32_set_last_error(ERROR_INVALID_HANDLE);
    return_stdcall(cpu, ok ? 0 : address, 1);
}

WIN32_IMPORT(kernel32, RtlCaptureStackBackTrace) {
    uint32_t skip = ARG32(0), count = ARG32(1), out = ARG32(2), hash_out = ARG32(3);
    uint32_t site = recomp_read32(cpu->esp), ebp = cpu->ebp, hash = 0, copied = 0;
    uint32_t low = recomp_read32(cpu->fs_base + 8), high = recomp_read32(cpu->fs_base + 4);
    while (copied < count && site) {
        if (skip) --skip;
        else {
            recomp_write32(out + 4 * copied++, site);
            hash += site;
        }
        if (ebp < low || ebp > high - 8 || (ebp & 3u)) break;
        site = recomp_read32(ebp + 4);
        uint32_t next = recomp_read32(ebp);
        if (next <= ebp) break;
        ebp = next;
    }
    if (hash_out) recomp_write32(hash_out, hash);
    return_stdcall(cpu, copied, 4);
}

WIN32_IMPORT(kernel32, InterlockedFlushSList) {
    uint64_t *header = guest_ptr(ARG32(0));
    uint64_t old = __atomic_load_n(header, __ATOMIC_ACQUIRE);
    while ((uint32_t)old) {
        uint64_t replacement = (old + (1ull << 48)) & (0xffffull << 48);
        if (__atomic_compare_exchange_n(header, &old, replacement, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    }
    return_stdcall(cpu, (uint32_t)old, 1);
}

WIN32_IMPORT(kernel32, InterlockedPushEntrySList) {
    uint64_t *header = guest_ptr(ARG32(0));
    uint32_t entry = ARG32(1);
    uint64_t old = __atomic_load_n(header, __ATOMIC_ACQUIRE);
    for (;;) {
        recomp_write32(entry, (uint32_t)old);
        uint64_t replacement = ((old + (1ull << 32)) & 0xffffffff00000000ull) | entry;
        if (__atomic_compare_exchange_n(header, &old, replacement, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    }
    return_stdcall(cpu, (uint32_t)old, 2);
}

WIN32_IMPORT(bcrypt, BCryptGenRandom) {
    uint32_t algorithm = ARG32(0), buffer = ARG32(1), length = ARG32(2), flags = ARG32(3);
    uint32_t status = 0xc000000du;  // STATUS_INVALID_PARAMETER
    if (!algorithm && (flags & 2u) && !(flags & ~3u) && (buffer || !length)) {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            while (length) {
                ssize_t n = read(fd, recomp_ptr(buffer), length);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                buffer += (uint32_t)n;
                length -= (uint32_t)n;
            }
            close(fd);
        }
        status = length ? 0xc0000001u : 0;
    }
    return_stdcall(cpu, status, 4);
}

WIN32_IMPORT(kernel32, OutputDebugStringA) {
    recomp_boot_count(BOOT_GUEST_DEBUG, 1);
    if (recomp_trace_imports) {
        const char *text = guest_ptr(ARG32(0));
        if (text) fprintf(stderr, "%s", text);
    }
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, OutputDebugStringW) {
    recomp_boot_count(BOOT_GUEST_DEBUG, 1);
    if (!recomp_trace_imports) { return_stdcall_void(cpu, 1); return; }
    uint32_t address = ARG32(0);
    char text[512];
    unsigned i = 0;
    if (address) {
        for (; i + 1 < sizeof(text); ++i) {
            uint16_t c = recomp_read16(address + 2 * i);
            if (!c) break;
            text[i] = c < 0x80 ? (char)c : '?';
        }
    }
    text[i] = '\0';
    fprintf(stderr, "%s", text);
    return_stdcall_void(cpu, 1);
}
