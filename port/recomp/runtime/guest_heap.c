// An allocator that hands out guest addresses.
//
// The guest stores returned pointers in its own 32-bit structures, so host
// malloc cannot be used: its addresses do not fit and are not inside the
// guest address space. Size-indexed free lists and boundary tags let the CRT
// allocate and release the archive indexes without scanning live blocks.
#include "recomp_runtime.h"
#include "recomp_profile.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define HEAP_LOGI(...) recomp_android_log(ANDROID_LOG_INFO, "recomp", __VA_ARGS__)
#else
#define HEAP_LOGI(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

// Partition the 1 GiB guest heap into:
//   0x10000000 .. 0x28000000 (384 MiB): main runtime heap
//   0x28000000 .. 0x3C000000 (320 MiB): snapshot arena 0 (fn_00606bb3 workbook)
//   0x3C000000 .. 0x50000000 (320 MiB): snapshot arena 1 (fn_005bf055 script commands)
#define HEAP_BASE       0x10000000u
// Zuma does not use Battle Realms' snapshot arenas (nothing calls
// guest_heap_snap_begin). Both games get the full non-overlapping heap
// reservation; pages remain committed on demand. Deluxe previously kept the
// 384 MiB Battle Realms layout, so long sessions could run out of heap.
#define HEAP_LIMIT      0x50000000u
#define SNAP0_BASE      0x50000000u
#define SNAP0_LIMIT     0x50000000u
#define SNAP1_BASE      0x50000000u
#define SNAP1_LIMIT     0x50000000u
#define SNAP_ARENA_COUNT 2u

#define ALIGNMENT       16u
#define EXACT_BINS      16u
#define BIN_COUNT       38u

typedef struct {
    uint32_t size;
    uint32_t previous;
    uint32_t magic;
    uint32_t in_use;
} BlockHeader;

typedef struct {
    uint32_t previous;
    uint32_t next;
} FreeLinks;

#define HEADER_SIZE  ((uint32_t)sizeof(BlockHeader))
#define BLOCK_MAGIC  0x48454150u   // 'HEAP'

typedef struct {
    uint32_t base;
    uint32_t limit;
    uint32_t committed_end;
    uint32_t heap_end;
    uint32_t last_block;
    uint32_t free_list[BIN_COUNT];
    uint64_t nonempty_bins;
    bool     frozen_after_capture;
} HeapArena;

#ifdef RECOMP_COMPACT
static HeapArena g_main_arena;

// Called once by recomp_reserve_address_space before any allocation.
void guest_heap_set_range(uint32_t base, uint32_t limit) {
    g_main_arena.base = g_main_arena.committed_end = g_main_arena.heap_end = base;
    g_main_arena.limit = limit;
}
#else
static HeapArena g_main_arena = {
    .base = HEAP_BASE,
    .limit = HEAP_LIMIT,
    .committed_end = HEAP_BASE,
    .heap_end = HEAP_BASE,
};
#endif

static HeapArena g_snap_arenas[SNAP_ARENA_COUNT] = {
    { .base = SNAP0_BASE, .limit = SNAP0_LIMIT, .committed_end = SNAP0_BASE, .heap_end = SNAP0_BASE },
    { .base = SNAP1_BASE, .limit = SNAP1_LIMIT, .committed_end = SNAP1_BASE, .heap_end = SNAP1_BASE },
};

static HeapArena *g_snap_capturing = NULL;
static pthread_t g_snap_owner;
static uint32_t g_snap_foreign_ops = 0;

static inline HeapArena *active_arena_locked(void) {
    if (g_snap_capturing && pthread_equal(pthread_self(), g_snap_owner)) {
        return g_snap_capturing;
    }
    return &g_main_arena;
}

static atomic_flag g_heap_lock = ATOMIC_FLAG_INIT;

static inline void heap_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_heap_lock, memory_order_acquire)) {
        sched_yield();
    }
}

static inline void heap_unlock(void) {
    atomic_flag_clear_explicit(&g_heap_lock, memory_order_release);
}

static uint32_t align_up(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static int commit_to(HeapArena *a, uint32_t end) {
    if (end <= a->committed_end) return 0;
    if (end > a->limit) return -1;
    uint32_t start = a->committed_end;
    uint32_t aligned = align_up(end, (uint32_t)getpagesize());
    void *p = mmap(recomp_mem_base + start, (size_t)(aligned - start),
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "guest_heap: commit %#x..%#x failed: %s\n",
                start, aligned, strerror(errno));
        return -1;
    }
    a->committed_end = aligned;
    return 0;
}

static BlockHeader *header(uint32_t block) {
    return recomp_ptr(block);
}

static FreeLinks *free_links(uint32_t block) {
    return recomp_ptr(block + HEADER_SIZE);
}

static unsigned size_bin(uint32_t size) {
    if (size <= EXACT_BINS * ALIGNMENT) return size / ALIGNMENT - 1;
    return EXACT_BINS + (31u - (unsigned)__builtin_clz(size)) - 8u;
}

static void remove_free(HeapArena *a, uint32_t block) {
    FreeLinks links = *free_links(block);
    if (links.previous) free_links(links.previous)->next = links.next;
    else {
        unsigned bin = size_bin(header(block)->size);
        a->free_list[bin] = links.next;
        if (!links.next) a->nonempty_bins &= ~(UINT64_C(1) << bin);
    }
    if (links.next) free_links(links.next)->previous = links.previous;
}

static void insert_free(HeapArena *a, uint32_t block) {
    unsigned bin = size_bin(header(block)->size);
    uint32_t next = a->free_list[bin];
    *free_links(block) = (FreeLinks){ .next = next };
    if (next) free_links(next)->previous = block;
    a->free_list[bin] = block;
    a->nonempty_bins |= UINT64_C(1) << bin;
}

static void update_successor(HeapArena *a, uint32_t block) {
    uint32_t next = block + HEADER_SIZE + header(block)->size;
    if (next < a->heap_end) header(next)->previous = block;
    else a->last_block = block;
}

static uint32_t alloc_locked(HeapArena *a, uint32_t size) {
    if (size > a->limit - a->base - HEADER_SIZE) return 0;
    size = size ? align_up(size, ALIGNMENT) : ALIGNMENT;
    uint64_t bins = a->nonempty_bins & (UINT64_MAX << size_bin(size));
    for (; bins; bins &= bins - 1) {
        unsigned bin = (unsigned)__builtin_ctzll(bins);
        for (uint32_t block = a->free_list[bin]; block; block = free_links(block)->next) {
            BlockHeader *h = header(block);
            if (h->size < size) continue;
            remove_free(a, block);
            if (h->size >= size + HEADER_SIZE + ALIGNMENT) {
                uint32_t rest = block + HEADER_SIZE + size;
                *header(rest) = (BlockHeader){
                    .size = h->size - size - HEADER_SIZE, .previous = block, .magic = BLOCK_MAGIC,
                };
                h->size = size;
                update_successor(a, rest);
                insert_free(a, rest);
            }
            h->in_use = 1;
            return block + HEADER_SIZE;
        }
    }

    uint32_t block = a->heap_end;
    uint32_t end = block + HEADER_SIZE + size;
    if (commit_to(a, end) != 0) return 0;
    *header(block) = (BlockHeader){
        .size = size, .previous = a->last_block, .magic = BLOCK_MAGIC, .in_use = 1,
    };
    a->heap_end = end;
    a->last_block = block;
    return block + HEADER_SIZE;
}

uint32_t guest_alloc(uint32_t size) {
    heap_lock();
    uint32_t result = alloc_locked(active_arena_locked(), size);
    heap_unlock();
    return result;
}

uint32_t guest_alloc_zeroed(uint32_t size) {
    uint32_t addr = guest_alloc(size);
    if (addr) memset(recomp_ptr(addr), 0, size);
    return addr;
}

static HeapArena *arena_for_addr(uint32_t addr) {
    if (addr >= g_main_arena.base + HEADER_SIZE && addr < g_main_arena.heap_end) {
        return &g_main_arena;
    }
    for (unsigned i = 0; i < SNAP_ARENA_COUNT; ++i) {
        if (addr >= g_snap_arenas[i].base + HEADER_SIZE && addr < g_snap_arenas[i].heap_end) {
            return &g_snap_arenas[i];
        }
    }
    return NULL;
}

static BlockHeader *live_header(uint32_t addr, HeapArena **out_arena) {
    if (addr % ALIGNMENT != 0) return NULL;
    HeapArena *a = arena_for_addr(addr);
    if (!a) return NULL;
    BlockHeader *h = header(addr - HEADER_SIZE);
    if (h->magic != BLOCK_MAGIC || h->in_use != 1u) return NULL;
    if (out_arena) *out_arena = a;
    return h;
}

uint32_t guest_block_size(uint32_t addr) {
    heap_lock();
    BlockHeader *h = live_header(addr, NULL);
    uint32_t size = h ? h->size : 0;
    heap_unlock();
    return size;
}

static void free_locked(HeapArena *a, uint32_t addr, BlockHeader *h) {
    if (a->frozen_after_capture) {
        h->in_use = 2u;
        return;
    }
    // During snapshot capture on the capturing thread, never mutate
    // g_main_arena's free lists so main heap allocator state stays identical.
    // Mark as 2 (unlisted-freed) instead of 0 so future neighbor coalescing
    // never calls remove_free() on a block that was never inserted in free_list.
    HeapArena *cur = active_arena_locked();
    if (cur != &g_main_arena && a != cur) {
        h->in_use = 2u;
        return;
    }
    uint32_t block = addr - HEADER_SIZE;
    h->in_use = 0;
    uint32_t previous = h->previous;
    uint32_t next = addr + h->size;
    if (previous && !header(previous)->in_use) {
        remove_free(a, previous);
        header(previous)->size += HEADER_SIZE + h->size;
        h->magic = 0;
        block = previous;
        h = header(previous);
    }
    if (next < a->heap_end && !header(next)->in_use) {
        remove_free(a, next);
        h->size += HEADER_SIZE + header(next)->size;
        header(next)->magic = 0;
    }
    if (block + HEADER_SIZE + h->size == a->heap_end) {
        a->heap_end = block;
        a->last_block = h->previous;
        h->magic = 0;
        return;
    }
    update_successor(a, block);
    insert_free(a, block);
}

int guest_free(uint32_t addr) {
    if (!addr) return 1;
    heap_lock();
    HeapArena *a = NULL;
    BlockHeader *h = live_header(addr, &a);
    if (h) {
        HeapArena *cur = active_arena_locked();
        if (cur != &g_main_arena && a != cur) {
            if (g_snap_foreign_ops < 8u) {
                HEAP_LOGI("Snapshot foreign free #%u: addr=%#x size=%u",
                          g_snap_foreign_ops, addr, h->size);
            }
            ++g_snap_foreign_ops;
        }
        free_locked(a, addr, h);
    }
    heap_unlock();
    return h != NULL;
}

uint32_t guest_realloc(uint32_t addr, uint32_t size) {
    if (addr == 0) return guest_alloc(size);
    heap_lock();
    HeapArena *a = NULL;
    BlockHeader *h = live_header(addr, &a);
    uint32_t fresh = 0;
    if (h) {
        HeapArena *cur = active_arena_locked();
        if (cur != &g_main_arena && a != cur) {
            if (g_snap_foreign_ops < 8u) {
                HEAP_LOGI("Snapshot foreign realloc #%u: addr=%#x old=%u new=%u",
                          g_snap_foreign_ops, addr, h->size, size);
            }
            ++g_snap_foreign_ops;
        }
        fresh = size <= h->size ? addr : alloc_locked(cur, size);
        if (fresh && fresh != addr) {
            memcpy(recomp_ptr(fresh), recomp_ptr(addr), h->size);
            free_locked(a, addr, h);
        }
    }
    heap_unlock();
    return fresh;
}

// Reserve-and-commit used by the VirtualAlloc implementation, which the guest
// uses for large regions it manages itself rather than through the heap.
uint32_t guest_reserve(uint32_t size) {
    return guest_alloc(size);
}

static void arena_stats(const HeapArena *a, uint32_t *committed, uint32_t *blocks, uint32_t *in_use) {
    for (uint32_t block = a->base; block < a->heap_end; ) {
        const BlockHeader *h = header(block);
        if (blocks) ++(*blocks);
        if (h->in_use == 1u && in_use) *in_use += h->size;
        block += HEADER_SIZE + h->size;
    }
    if (committed) *committed += a->committed_end - a->base;
}

void guest_heap_stats(uint32_t *committed, uint32_t *blocks, uint32_t *in_use) {
    heap_lock();
    uint32_t comm = 0, count = 0, used = 0;
    arena_stats(&g_main_arena, &comm, &count, &used);
    for (unsigned i = 0; i < SNAP_ARENA_COUNT; ++i) {
        arena_stats(&g_snap_arenas[i], &comm, &count, &used);
    }
    if (committed) *committed = comm;
    if (blocks) *blocks = count;
    if (in_use) *in_use = used;
    heap_unlock();
}

// -- Snapshot arena helpers -------------------------------------------------

void guest_heap_main_range(uint32_t *base, uint32_t *end) {
    heap_lock();
    if (base) *base = g_main_arena.base;
    if (end) *end = g_main_arena.heap_end;
    heap_unlock();
}

void guest_heap_snap_bounds(unsigned slot, uint32_t *base, uint32_t *limit) {
    if (slot >= SNAP_ARENA_COUNT) {
        if (base) *base = 0;
        if (limit) *limit = 0;
        return;
    }
    if (base) *base = g_snap_arenas[slot].base;
    if (limit) *limit = g_snap_arenas[slot].limit;
}

void guest_heap_snap_begin(unsigned slot) {
    if (slot >= SNAP_ARENA_COUNT) return;
    heap_lock();
    HeapArena *a = &g_snap_arenas[slot];
    uint32_t base = a->base, limit = a->limit;
    memset(a, 0, sizeof(*a));
    a->base = base;
    a->limit = limit;
    a->committed_end = base;
    a->heap_end = base;
    g_snap_foreign_ops = 0;
    g_snap_owner = pthread_self();
    g_snap_capturing = a;
    heap_unlock();
}

void guest_heap_snap_end(unsigned slot, uint32_t *out_base, uint32_t *out_end,
                         uint32_t *out_committed, uint32_t *out_foreign_ops,
                         uint32_t *out_live_blocks, uint32_t *out_live_bytes) {
    if (slot >= SNAP_ARENA_COUNT) return;
    heap_lock();
    HeapArena *a = &g_snap_arenas[slot];
    g_snap_capturing = NULL;
    a->frozen_after_capture = true;
    uint32_t page = (uint32_t)getpagesize();
    uint32_t trimmed_committed = align_up(a->heap_end, page);
    if (trimmed_committed < a->committed_end) {
        mmap(recomp_mem_base + trimmed_committed,
             (size_t)(a->committed_end - trimmed_committed),
             PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        a->committed_end = trimmed_committed;
    }
    uint32_t live_blocks = 0, live_bytes = 0;
    for (uint32_t block = a->base; block < a->heap_end; ) {
        const BlockHeader *h = header(block);
        if (h->in_use == 1u) {
            ++live_blocks;
            live_bytes += h->size;
        }
        block += HEADER_SIZE + h->size;
    }
    if (out_base) *out_base = a->base;
    if (out_end) *out_end = a->heap_end;
    if (out_committed) *out_committed = a->committed_end;
    if (out_foreign_ops) *out_foreign_ops = g_snap_foreign_ops;
    if (out_live_blocks) *out_live_blocks = live_blocks;
    if (out_live_bytes) *out_live_bytes = live_bytes;
    heap_unlock();
}

void guest_heap_snap_register_restored(unsigned slot, uint32_t base, uint32_t heap_end,
                                       uint32_t committed_end) {
    if (slot >= SNAP_ARENA_COUNT) return;
    heap_lock();
    HeapArena *a = &g_snap_arenas[slot];
    uint32_t limit = a->limit;
    memset(a, 0, sizeof(*a));
    a->base = base;
    a->limit = limit;
    a->heap_end = heap_end;
    a->committed_end = committed_end;
    a->frozen_after_capture = true;
    heap_unlock();
}

static int read_all_fd(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

typedef struct {
    uint32_t offset;
    uint32_t len;
} ArenaSpan;

int guest_heap_snap_write_compact(unsigned slot, int fd, uint32_t *out_span_count,
                                  uint64_t *out_data_bytes) {
    if (slot >= SNAP_ARENA_COUNT) return -1;
    heap_lock();
    HeapArena *a = &g_snap_arenas[slot];
    uint32_t base = a->base;
    uint32_t heap_end = a->heap_end;

    uint32_t cap = 1024u, count = 0;
    ArenaSpan *spans = (ArenaSpan *)malloc((size_t)cap * sizeof(ArenaSpan));
    if (!spans) {
        heap_unlock();
        return -1;
    }
    uint64_t total_bytes = 0;
    uint32_t run_start = 0, run_end = 0;
    bool has_run = false;
    for (uint32_t block = base; block < heap_end; ) {
        const BlockHeader *h = header(block);
        uint32_t block_end = block + HEADER_SIZE + h->size;
        uint32_t write_end = h->in_use ? block_end : (block + HEADER_SIZE);
        if (!has_run) {
            run_start = block;
            run_end = write_end;
            has_run = true;
        } else if (block - run_end <= 64u && (write_end - run_start) <= (1u << 20)) {
            run_end = write_end;
        } else {
            if (count == cap) {
                cap *= 2u;
                ArenaSpan *ns = (ArenaSpan *)realloc(spans, (size_t)cap * sizeof(ArenaSpan));
                if (!ns) { free(spans); heap_unlock(); return -1; }
                spans = ns;
            }
            spans[count++] = (ArenaSpan){ .offset = run_start - base, .len = run_end - run_start };
            total_bytes += run_end - run_start;
            run_start = block;
            run_end = write_end;
        }
        block = block_end;
    }
    if (has_run && run_end > run_start) {
        if (count == cap) {
            cap *= 2u;
            ArenaSpan *ns = (ArenaSpan *)realloc(spans, (size_t)cap * sizeof(ArenaSpan));
            if (!ns) { free(spans); heap_unlock(); return -1; }
            spans = ns;
        }
        spans[count++] = (ArenaSpan){ .offset = run_start - base, .len = run_end - run_start };
        total_bytes += run_end - run_start;
    }

    int rc = 0;
    if (count > 0 && write_all_fd(fd, spans, (size_t)count * sizeof(ArenaSpan)) != 0) rc = -1;
    for (uint32_t i = 0; rc == 0 && i < count; ++i) {
        if (write_all_fd(fd, recomp_ptr(base + spans[i].offset), spans[i].len) != 0) rc = -1;
    }
    free(spans);
    heap_unlock();
    if (rc == 0) {
        if (out_span_count) *out_span_count = count;
        if (out_data_bytes) *out_data_bytes = total_bytes;
    }
    return rc;
}

int guest_heap_snap_read_compact(unsigned slot, int fd, uint32_t base, uint32_t heap_end,
                                 uint32_t committed_end, uint32_t span_count) {
    if (slot >= SNAP_ARENA_COUNT) return -1;
    uint64_t arena_size = (uint64_t)(committed_end - base);
    if (arena_size > 0) {
        void *mapped = mmap(recomp_mem_base + base, (size_t)arena_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (mapped == MAP_FAILED) return -1;
    }
    if (span_count > 0) {
        size_t spans_bytes = (size_t)span_count * sizeof(ArenaSpan);
        ArenaSpan *spans = (ArenaSpan *)malloc(spans_bytes);
        if (!spans) return -1;
        if (read_all_fd(fd, spans, spans_bytes) != 0) {
            free(spans);
            return -1;
        }
        for (uint32_t i = 0; i < span_count; ++i) {
            if ((uint64_t)spans[i].offset + spans[i].len > arena_size) {
                free(spans);
                return -1;
            }
            if (read_all_fd(fd, recomp_ptr(base + spans[i].offset), spans[i].len) != 0) {
                free(spans);
                return -1;
            }
        }
        free(spans);
    }
    guest_heap_snap_register_restored(slot, base, heap_end, committed_end);
    return 0;
}
