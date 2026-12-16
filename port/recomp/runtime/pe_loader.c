// Map the original PE image into the guest address space and prepare it to run.
//
// The recompiled code is native ARM64, but it still reads the guest's own data
// sections, string literals, vtables, relocated pointers and import address
// table out of guest memory, so the real image must be present and relocated
// exactly as Windows would have loaded it.
#include "recomp_runtime.h"
#include "recomp_modules.h"
#include "guest_thread.h"
#include "win32_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uint16_t machine;
    uint32_t image_base;
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint32_t entry_point;
    uint16_t section_count;
    uint32_t section_table_offset;
    uint32_t reloc_rva;
    uint32_t reloc_size;
    uint32_t import_rva;
    uint32_t import_size;
    uint32_t tls_rva;
} PeInfo;

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static char g_pe_last_error[384];
const char *recomp_pe_last_error(void) { return g_pe_last_error; }

// ---------------------------------------------------------------------------
// Address space
// ---------------------------------------------------------------------------
// One 4 GiB PROT_NONE reservation. Guest pointers are 32-bit, so every access
// is `base + addr` with no bounds check, and a wild guest pointer lands on an
// unmapped page and faults here instead of corrupting the host.
#ifdef RECOMP_COMPACT
#define MAIN_STACK_SIZE (8u << 20)
#define WORKER_COUNT_COMPACT 16u
#define TIB_SIZE_COMPACT 0x10000u
RecompLayout recomp_layout;
void guest_heap_set_range(uint32_t base, uint32_t limit);

// Images sit below this (Zuma.exe ends well under 32 MiB). Guest fixed-base
// modules above the span (Revenge's j2k-codec.dll) get their own host range
// at base + address, so base is chosen where both ranges are free.
#define COMPACT_IMAGE_END 0x02000000u
typedef struct { uint32_t addr, size; } FixedRegion;
static const FixedRegion k_fixed_regions[] = {
#ifdef ZUMA_REVENGE
    { 0x51000000u, 0x00100000u },
#endif
    { 0, 0 },
};

static void compact_layout(uint32_t heap) {
    RecompLayout *l = &recomp_layout;
    l->heap_base = COMPACT_IMAGE_END;
    l->heap_limit = l->heap_base + heap;
    l->vm_start = l->heap_limit;
    l->vm_limit = l->vm_start + (64u << 20);
    l->worker_stride = 4u << 20;
    l->worker_stack = 2u << 20;
    l->worker_base = l->vm_limit;
    uint32_t workers_end = l->worker_base + WORKER_COUNT_COMPACT * l->worker_stride;
    l->stack_top = workers_end + 0x10000u + MAIN_STACK_SIZE;
    l->peb = l->stack_top + 0x10000u;
    l->tib = l->peb + TIB_SIZE_COMPACT;
    l->span = l->tib + TIB_SIZE_COMPACT;
}

typedef struct { uint64_t start, end; } Gap;

static unsigned free_gaps(Gap *gaps, unsigned max) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    unsigned n = 0;
    uint64_t prev = 0x10000u;
    char line[512];
    while (n < max && fgets(line, sizeof(line), f)) {
        unsigned long long s, e;
        if (sscanf(line, "%llx-%llx", &s, &e) != 2) continue;
        if (s > prev) gaps[n++] = (Gap){ prev, s };
        if (e > prev) prev = e;
    }
    fclose(f);
    if (n < max && prev < 0xFFFF0000u) gaps[n++] = (Gap){ prev, 0xFFFF0000u };
    return n;
}

static int map_exact(uint64_t host, uint32_t size) {
    void *want = (void *)(uintptr_t)host;
    void *p = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return -1;
    if (p != want) { munmap(p, size); return -1; }
    return 0;
}

static int compact_try(void) {
    uint32_t span = recomp_layout.span;
    unsigned fixed = sizeof(k_fixed_regions) / sizeof(k_fixed_regions[0]) - 1;
    if (!fixed) {
        void *p = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return -1;
        recomp_mem_base = (uint8_t *)p;
        return 0;
    }
    Gap gaps[256];
    unsigned n = free_gaps(gaps, 256);
    const uint64_t align = 0x10000u;
    // Only one fixed region is needed today; pick a base that places the
    // span in one gap and that region in another (or the same) gap.
    const FixedRegion *r = &k_fixed_regions[0];
    for (unsigned i = 0; i < n; ++i) {
        uint64_t lo1 = (gaps[i].start + align - 1) & ~(align - 1);
        if (gaps[i].end < lo1 + span) continue;
        uint64_t hi1 = gaps[i].end - span;
        for (unsigned j = 0; j < n; ++j) {
            for (int wrap = 0; wrap < 2; ++wrap) {
                // host(region) = base + addr (mod 2^32)
                int64_t lo2 = (int64_t)gaps[j].start - r->addr + (wrap ? ((int64_t)1 << 32) : 0);
                int64_t hi2 = (int64_t)gaps[j].end - r->size - r->addr + (wrap ? ((int64_t)1 << 32) : 0);
                int64_t lo = lo2 > (int64_t)lo1 ? lo2 : (int64_t)lo1;
                int64_t hi = hi2 < (int64_t)hi1 ? hi2 : (int64_t)hi1;
                lo = (lo + (int64_t)align - 1) & ~(int64_t)(align - 1);
                if (lo > hi || lo < 0) continue;
                uint64_t base = (uint64_t)lo;
                uint64_t region = (base + r->addr) & 0xFFFFFFFFu;
                if (region < base + span && region + r->size > base) continue;
                if (map_exact(base, span) != 0) continue;
                if (map_exact(region, r->size) != 0) { munmap((void *)(uintptr_t)base, span); continue; }
                recomp_mem_base = (uint8_t *)(uintptr_t)base;
                return 0;
            }
        }
    }
    return -1;
}

int recomp_guest_mapped(uint32_t start, uint64_t end) {
    if (end <= recomp_layout.span) return 1;
    for (const FixedRegion *r = k_fixed_regions; r->size; ++r)
        if (start >= r->addr && end <= (uint64_t)r->addr + r->size) return 1;
    return 0;
}

int recomp_reserve_address_space(void) {
    if (recomp_mem_base) return 0;
    static const uint32_t heaps_mib[] = { 768, 640, 512, 384, 320, 256, 192 };
    for (unsigned i = 0; i < sizeof(heaps_mib) / sizeof(heaps_mib[0]); ++i) {
        compact_layout(heaps_mib[i] << 20);
        if (compact_try() == 0) {
            guest_heap_set_range(recomp_layout.heap_base, recomp_layout.heap_limit);
            fprintf(stderr, "recomp: compact guest space %u MiB (heap %u MiB) at %p\n",
                    recomp_layout.span >> 20, heaps_mib[i], (void *)recomp_mem_base);
            return 0;
        }
    }
    fprintf(stderr, "recomp: cannot reserve a compact guest space: %s\n", strerror(errno));
    return -1;
}
#else
int recomp_reserve_address_space(void) {
    if (recomp_mem_base) return 0;
    void *base = mmap(NULL, RECOMP_GUEST_SIZE, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "recomp: cannot reserve 4 GiB guest space: %s\n",
                strerror(errno));
        return -1;
    }
    recomp_mem_base = (uint8_t *)base;
    return 0;
}
#endif

static int commit(uint32_t addr, uint32_t size, int prot) {
    uint64_t mask = (uint32_t)getpagesize() - 1u;
    uint32_t start = addr & ~mask;
    uint64_t end = ((uint64_t)addr + size + mask) & ~mask;
#ifdef RECOMP_COMPACT
    if (!size || !recomp_guest_mapped(start, end)) return -1;
#else
    if (!size || end > RECOMP_GUEST_SIZE) return -1;
#endif
    void *p = mmap(recomp_mem_base + start, (size_t)(end - start),
                   prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "recomp: cannot commit %#x..%#llx: %s\n",
                start, (unsigned long long)end, strerror(errno));
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Headers
// ---------------------------------------------------------------------------
static int parse_headers(const uint8_t *file, size_t size, PeInfo *out) {
    if (size < 0x40 || rd16(file) != 0x5A4D) {
        fprintf(stderr, "recomp: not an MZ image\n");
        return -1;
    }
    uint32_t pe = rd32(file + 0x3C);
    if ((uint64_t)pe + 0xF8 > size || rd32(file + pe) != 0x00004550) {
        fprintf(stderr, "recomp: bad PE signature\n");
        return -1;
    }
    const uint8_t *coff = file + pe + 4;
    out->machine = rd16(coff);
    out->section_count = rd16(coff + 2);
    uint16_t optional_size = rd16(coff + 16);
    if (optional_size < 0xE0 || (uint64_t)pe + 24 + optional_size +
        out->section_count * 40u > size) return -1;

    const uint8_t *opt = coff + 20;
    if (rd16(opt) != 0x010B) {
        fprintf(stderr, "recomp: expected a PE32 optional header\n");
        return -1;
    }
    out->entry_point = rd32(opt + 16);
    out->image_base = rd32(opt + 28);
    out->size_of_image = rd32(opt + 56);
    out->size_of_headers = rd32(opt + 60);
    if (out->size_of_headers > size || out->size_of_headers > out->size_of_image ||
        out->size_of_headers < pe + 0xF8) return -1;
    // PE data directories: imports, base relocations, and static TLS.
    out->import_rva = rd32(opt + 96 + 1 * 8);
    out->import_size = rd32(opt + 96 + 1 * 8 + 4);
    out->reloc_rva = rd32(opt + 96 + 5 * 8);
    out->reloc_size = rd32(opt + 96 + 5 * 8 + 4);
    out->tls_rva = rd32(opt + 92) > 9 && optional_size >= 96 + 10 * 8
        ? rd32(opt + 96 + 9 * 8) : 0;
    out->section_table_offset = (uint32_t)(opt - file) + optional_size;

    if (out->machine != 0x014C) {
        fprintf(stderr, "recomp: expected an i386 image, got machine %#x\n",
                out->machine);
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Relocations
// ---------------------------------------------------------------------------
// The image is loaded at its preferred base, so the delta is normally zero and
// this is a no-op. It is implemented anyway because the loader must not depend
// on the 0x400000..0x4FFFFF range being free in every Android process.
static int apply_relocations(const PeInfo *info, uint32_t load_base) {
    int32_t delta = (int32_t)(load_base - info->image_base);
    if (delta == 0 || info->reloc_size == 0) return 0;

    uint32_t offset = 0;
    while (offset + 8 <= info->reloc_size) {
        uint32_t block = load_base + info->reloc_rva + offset;
        uint32_t page_rva = recomp_read32(block);
        uint32_t block_size = recomp_read32(block + 4);
        if (block_size < 8 || offset + block_size > info->reloc_size) break;

        uint32_t count = (block_size - 8) / 2;
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t item = recomp_read16(block + 8 + i * 2);
            uint32_t type = item >> 12;
            uint32_t where = load_base + page_rva + (item & 0x0FFF);
            if (type == 0) continue;            // padding
            if (type == 3) {                    // HIGHLOW: 32-bit field
                recomp_write32(where, recomp_read32(where) + (uint32_t)delta);
            } else {
                fprintf(stderr, "recomp: unsupported relocation type %u\n", type);
                return -1;
            }
        }
        offset += block_size;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Imports
// ---------------------------------------------------------------------------
// On Windows the loader overwrites every import address table slot with the
// resolved function address. Nothing had been doing that here, so the slots
// still held the file's unbound contents: RVAs pointing at name hints. Code
// that calls an import as `call [slot]` happened to work because the lifter
// recognises that pattern statically, but an import thunk compiled as
// `jmp [slot]` read the slot at run time and jumped into .rdata.
//
// Filling the table removes the whole class of problem: direct calls,
// thunk jumps, and guest code that copies a slot into a variable all work,
// because the slot genuinely contains a callable guest address.
RecompFn win32_find_export(const char *module, const char *name);
void     recomp_missing_import(const char *module, const char *name);
uint32_t recomp_unresolved_import_thunk(const char *module, const char *name);

// Exports some system DLLs are imported by ordinal. The ordinals are fixed by
// the DLLs' .def files and have not changed since they shipped.
typedef struct { const char *module; uint32_t ordinal; const char *name; } OrdinalName;
static const OrdinalName kOrdinals[] = {
    { "dsound.dll", 1, "DirectSoundCreate" },
    { "dsound.dll", 2, "DirectSoundEnumerateA" },
    { "dsound.dll", 3, "DirectSoundEnumerateW" },
    { "dsound.dll", 6, "DirectSoundCaptureCreate" },
    { "dsound.dll", 7, "DirectSoundCaptureEnumerateA" },
    { "dsound.dll", 8, "DirectSoundCaptureEnumerateW" },
    { "dsound.dll", 9, "GetDeviceID" },
    { "dsound.dll", 10, "DirectSoundFullDuplexCreate" },
    { "dsound.dll", 11, "DirectSoundCreate8" },
    { "dsound.dll", 12, "DirectSoundCaptureCreate8" },
    { "ws2_32.dll", 1, "accept" },       { "ws2_32.dll", 2, "bind" },
    { "ws2_32.dll", 3, "closesocket" },  { "ws2_32.dll", 4, "connect" },
    { "ws2_32.dll", 5, "getpeername" },  { "ws2_32.dll", 6, "getsockname" },
    { "ws2_32.dll", 7, "getsockopt" },   { "ws2_32.dll", 8, "htonl" },
    { "ws2_32.dll", 9, "htons" },        { "ws2_32.dll", 10, "ioctlsocket" },
    { "ws2_32.dll", 11, "inet_addr" },   { "ws2_32.dll", 12, "inet_ntoa" },
    { "ws2_32.dll", 13, "listen" },      { "ws2_32.dll", 14, "ntohl" },
    { "ws2_32.dll", 15, "ntohs" },       { "ws2_32.dll", 16, "recv" },
    { "ws2_32.dll", 17, "recvfrom" },    { "ws2_32.dll", 18, "select" },
    { "ws2_32.dll", 19, "send" },        { "ws2_32.dll", 20, "sendto" },
    { "ws2_32.dll", 21, "setsockopt" },  { "ws2_32.dll", 22, "shutdown" },
    { "ws2_32.dll", 23, "socket" },      { "ws2_32.dll", 51, "gethostbyaddr" },
    { "ws2_32.dll", 52, "gethostbyname" }, { "ws2_32.dll", 57, "gethostname" },
    { "ws2_32.dll", 111, "WSAGetLastError" }, { "ws2_32.dll", 112, "WSASetLastError" },
    { "ws2_32.dll", 115, "WSAStartup" }, { "ws2_32.dll", 116, "WSACleanup" },
    { "ws2_32.dll", 151, "__WSAFDIsSet" },
    { "wsock32.dll", 1, "accept" },
    { "wsock32.dll", 2, "bind" },
    { "wsock32.dll", 3, "closesocket" },
    { "wsock32.dll", 4, "connect" },
    { "wsock32.dll", 9, "htons" },
    { "wsock32.dll", 10, "inet_addr" },
    { "wsock32.dll", 11, "inet_ntoa" },
    { "wsock32.dll", 12, "ioctlsocket" },
    { "wsock32.dll", 16, "recv" },
    { "wsock32.dll", 18, "select" },
    { "wsock32.dll", 19, "send" },
    { "wsock32.dll", 23, "socket" },
    { "wsock32.dll", 52, "gethostbyname" },
    { "wsock32.dll", 111, "WSAGetLastError" },
    { "wsock32.dll", 115, "WSAStartup" },
    { "wsock32.dll", 116, "WSACleanup" },
    { "wsock32.dll", 151, "__WSAFDIsSet" },
    { "oleaut32.dll", 2, "SysAllocString" },
    { "oleaut32.dll", 6, "SysFreeString" },
    { "oleaut32.dll", 9, "VariantClear" },
    { "xinput1_4.dll", 2, "XInputGetState" },
    { "xinput1_4.dll", 3, "XInputSetState" },
    { "xinput1_4.dll", 4, "XInputGetCapabilities" },
    { "xinput1_4.dll", 5, "XInputEnable" },
};

static const char *ordinal_name(const char *module, uint32_t ordinal) {
    for (size_t i = 0; i < sizeof(kOrdinals) / sizeof(kOrdinals[0]); ++i)
        if (kOrdinals[i].ordinal == ordinal && strcasecmp(kOrdinals[i].module, module) == 0)
            return kOrdinals[i].name;
    return NULL;
}

// A guest module's export, from the generated table. Binding needs only the
// table, not the mapped module, so the executable can be bound first.
static const GuestModuleInfo *guest_module_info(const char *module) {
    if (strcasecmp(kGuestExecutable.name, module) == 0) return &kGuestExecutable;
    for (size_t i = 0; i < kGuestModuleCount; ++i)
        if (strcasecmp(kGuestModules[i].name, module) == 0) return &kGuestModules[i];
    return NULL;
}

static uint32_t info_export(const GuestModuleInfo *m, const char *name) {
    // Named exports are sorted by byte value, as the PE export directory is.
    uint32_t low = 0, high = m->named_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        int order = strcmp(m->exports[mid].name, name);
        if (order == 0) return m->exports[mid].address;
        if (order < 0) low = mid + 1; else high = mid;
    }
    return 0;
}

static uint32_t info_export_ordinal(const GuestModuleInfo *m, uint32_t ordinal) {
    for (uint32_t i = 0; i < m->export_count; ++i)
        if (m->exports[i].ordinal == ordinal) return m->exports[i].address;
    return 0;
}

static uint32_t bind_imports(const PeInfo *info, uint32_t load_base) {
    if (info->import_rva == 0) return 0;

    uint32_t bound = 0, unresolved = 0;
    // IMAGE_IMPORT_DESCRIPTOR: OriginalFirstThunk, TimeDateStamp, ForwarderChain,
    // Name, FirstThunk. A descriptor of all zeros ends the array.
    for (uint32_t offset = 0; ; offset += 20) {
        uint32_t descriptor = load_base + info->import_rva + offset;
        uint32_t lookup_rva = recomp_read32(descriptor + 0);
        uint32_t name_rva = recomp_read32(descriptor + 12);
        uint32_t thunk_rva = recomp_read32(descriptor + 16);
        if (lookup_rva == 0 && name_rva == 0 && thunk_rva == 0) break;

        const char *module = (const char *)recomp_ptr(load_base + name_rva);
        // Prefer the original lookup table for names: the IAT may already have
        // been overwritten in a bound image.
        uint32_t names = lookup_rva ? lookup_rva : thunk_rva;
        const GuestModuleInfo *guest = guest_module_info(module);

        for (uint32_t i = 0; ; ++i) {
            uint32_t name_entry = recomp_read32(load_base + names + i * 4);
            uint32_t slot = load_base + thunk_rva + i * 4;
            if (name_entry == 0) break;

            if (guest) {
                // A recompiled DLL: the slot holds the export's real guest
                // address, exactly as the Windows loader would write it.
                uint32_t address = name_entry & 0x80000000u
                    ? info_export_ordinal(guest, name_entry & 0xFFFFu)
                    : info_export(guest, (const char *)recomp_ptr(load_base + name_entry + 2));
                if (address) {
                    recomp_write32(slot, address);
                    ++bound;
                    continue;
                }
            }

            RecompFn fn = NULL;
            char label[32];
            const char *name;
            if (name_entry & 0x80000000u) {
                // Imported by ordinal: translate through the fixed table.
                uint32_t ordinal = name_entry & 0xFFFFu;
                name = ordinal_name(module, ordinal);
                if (!name) {
                    snprintf(label, sizeof(label), "#%u", ordinal);
                    name = label;
                }
            } else {
                // IMAGE_IMPORT_BY_NAME: a u16 hint then the ASCII name.
                name = (const char *)recomp_ptr(load_base + name_entry + 2);
            }
            // MSVCRT exports this Pentium FDIV workaround flag as an int.
            // DLL startup reads its value through the IAT before calling malloc.
            if (!strcasecmp(module, "msvcrt.dll") && !strcmp(name, "_adjust_fdiv")) {
                uint32_t flag = guest_alloc_zeroed(4);
                if (!flag) recomp_unresolved(slot, "MSVCRT data allocation");
                recomp_write32(slot, flag);
                ++bound;
                continue;
            }
            if (name != label) fn = win32_find_export(module, name);

            if (fn) {
                recomp_write32(slot, recomp_host_thunk(fn));
                ++bound;
            } else {
                // A thunk that reports this exact import when called, rather
                // than a value that would jump somewhere arbitrary.
                recomp_write32(slot, recomp_unresolved_import_thunk(module, name));
                ++unresolved;
                printf("  unresolved import %s!%s\n", module, name);
            }
        }
    }
    printf("bound %u imports, %u left unresolved\n", bound, unresolved);
    return bound;
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
uint32_t recomp_image_base = 0;
uint32_t recomp_entry_point = 0;
static uint32_t g_exe_size = 0;

// Static TLS, one record per image with a TLS directory, numbered the way the
// Windows loader numbers them: the executable first, then each DLL in load
// order. Every thread gets its own copy of each image's template, and
// ThreadLocalStoragePointer[index] points at it.
#define MAX_TLS_IMAGES 128
typedef struct {
    uint32_t base, start, initialized_size, size, callbacks;
} ImageTls;
static ImageTls g_tls[MAX_TLS_IMAGES];

// Returns the image's TLS record index, -1 when it has no TLS, -2 on error.
static int load_tls(const PeInfo *info, uint32_t base) {
    if (!info->tls_rva) return -1;
    if ((uint64_t)info->tls_rva + 24 > info->size_of_image) return -2;
    uint32_t directory = base + info->tls_rva;
    uint32_t start = recomp_read32(directory), end = recomp_read32(directory + 4);
    uint32_t index = recomp_read32(directory + 8), callbacks = recomp_read32(directory + 12);
    uint32_t zero_fill = recomp_read32(directory + 16);
    uint64_t image_end = (uint64_t)base + info->size_of_image;
    if ((start || end) && (start < base || end < start || end > image_end)) return -2;
    if (index < base || (uint64_t)index + 4 > image_end) return -2;
    if (callbacks && (callbacks < base || (uint64_t)callbacks + 4 > image_end)) return -2;
    if (zero_fill > UINT32_MAX - (end - start)) return -2;
    uint32_t slot = 0;
    while (slot < MAX_TLS_IMAGES && g_tls[slot].base) ++slot;
    if (slot == MAX_TLS_IMAGES) return -2;
    recomp_write32(index, slot);
    g_tls[slot].base = base;
    g_tls[slot].start = start;
    g_tls[slot].initialized_size = end - start;
    g_tls[slot].size = g_tls[slot].initialized_size + zero_fill;
    g_tls[slot].callbacks = callbacks;
    return (int)slot;
}

static void run_tls_callbacks(Cpu *cpu, const ImageTls *tls, uint32_t reason) {
    uint32_t args[] = { tls->base, reason, 0 };
    for (uint32_t slot = tls->callbacks; slot; slot += 4) {
        uint32_t callback = recomp_read32(slot);
        if (!callback) break;
        recomp_call_guest(cpu, callback, 3, args);
    }
}

// CRC-32 (IEEE 802.3), the same function as Python's zlib.crc32, so the
// generated module table can name the exact file each module was lifted from.
static uint32_t crc32_of(const uint8_t *data, size_t size) {
    static uint32_t table[256];
    static bool ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// Maps a PE file at load_base (0: its preferred base) and relocates it.
// `expect`, when given, is the generated record of the file the lifter used;
// anything else is refused, because lifted code must run against its own data.
static int map_image(const char *path, uint32_t load_base, const GuestModuleInfo *expect,
                     PeInfo *info, uint32_t *base_out) {
    g_pe_last_error[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(g_pe_last_error, sizeof(g_pe_last_error),
                 "cannot open %s: %s", path, strerror(errno));
        fprintf(stderr, "recomp: %s\n", g_pe_last_error);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        snprintf(g_pe_last_error, sizeof(g_pe_last_error),
                 "cannot stat %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) {
        snprintf(g_pe_last_error, sizeof(g_pe_last_error),
                 "cannot map %s: %s", path, strerror(errno));
        fprintf(stderr, "recomp: %s\n", g_pe_last_error);
        return -1;
    }
    int result = -1;
    if (expect) {
        uint32_t crc = crc32_of(file, (size_t)st.st_size);
        if ((uint64_t)st.st_size != expect->file_size || crc != expect->crc32) {
            snprintf(g_pe_last_error, sizeof(g_pe_last_error),
                     "%s version mismatch (got %lld bytes, CRC %08x; requires Battle Realms: Zen Edition 1.60.1 32-bit DX9: %u bytes, CRC %08x)",
                     expect->name, (long long)st.st_size, crc, expect->file_size, expect->crc32);
            fprintf(stderr, "recomp: %s (%s)\n", g_pe_last_error, path);
            goto done;
        }
    }
    if (parse_headers(file, (size_t)st.st_size, info) != 0) {
        snprintf(g_pe_last_error, sizeof(g_pe_last_error),
                 "%s is not a valid 32-bit PE32 executable (64-bit / DX11 builds are not supported)",
                 path);
        goto done;
    }
    if (!load_base) load_base = info->image_base;
    if (expect && (info->image_base != expect->file_base ||
                   info->size_of_image != expect->size_of_image)) goto done;

    // Headers stay mapped: code reads the DOS/PE header through its module handle.
    if (commit(load_base, info->size_of_image, PROT_READ | PROT_WRITE) != 0) goto done;
    memcpy(recomp_ptr(load_base), file, info->size_of_headers);

    const uint8_t *sections = file + info->section_table_offset;
    for (uint16_t i = 0; i < info->section_count; ++i) {
        const uint8_t *s = sections + i * 40;
        char name[9] = {0};
        memcpy(name, s, 8);
        uint32_t virtual_size = rd32(s + 8);
        uint32_t virtual_addr = rd32(s + 12);
        uint32_t raw_size = rd32(s + 16);
        uint32_t raw_offset = rd32(s + 20);

        if ((uint64_t)virtual_addr + virtual_size > info->size_of_image) goto unmap;
        uint8_t *dst = recomp_ptr(load_base + virtual_addr);
        if (raw_size) {
            uint32_t copy = raw_size < virtual_size ? raw_size : virtual_size;
            if ((uint64_t)raw_offset + copy > (uint64_t)st.st_size) {
                fprintf(stderr, "recomp: section %s runs past end of file\n", name);
                goto unmap;
            }
            memcpy(dst, file + raw_offset, copy);
        }
    }
    if (apply_relocations(info, load_base) != 0) goto unmap;
    // Like the Windows loader, record where the image really is.
    uint32_t pe = recomp_read32(load_base + 0x3C);
    recomp_write32(load_base + pe + 4 + 20 + 28, load_base);
    *base_out = load_base;
    result = 0;
    goto done;
unmap:
    commit(load_base, info->size_of_image, PROT_NONE);
done:
    munmap(file, (size_t)st.st_size);
    return result;
}

int recomp_load_pe(const char *path) {
    if (recomp_reserve_address_space() != 0) return -1;
    PeInfo info;
    uint32_t load_base;
    if (map_image(path, kGuestExecutable.base, &kGuestExecutable, &info, &load_base) != 0)
        return -1;
    // The executable is always the first static TLS image (index 0).
    if (load_tls(&info, load_base) == -2) return -1;
    bind_imports(&info, load_base);

    recomp_image_base = load_base;
    recomp_entry_point = load_base + info.entry_point;
    g_exe_size = info.size_of_image;
    return 0;
}

// ---------------------------------------------------------------------------
// Guest modules (recompiled DLLs)
// ---------------------------------------------------------------------------
// The Windows loader serializes initialization and notifications. Recursion
// permits DllMain to query its own HMODULE and exports while being attached.
static pthread_mutex_t g_loader_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static _Thread_local unsigned g_loader_depth;

static void lock_loader(void) {
    pthread_mutex_lock(&g_loader_lock);
    ++g_loader_depth;
}

static void unlock_loader(void) {
    --g_loader_depth;
    pthread_mutex_unlock(&g_loader_lock);
}

void recomp_leave_loader(void) {
    while (g_loader_depth) unlock_loader();
}

#ifdef RECOMP_COMPACT
#define WORKER_COUNT WORKER_COUNT_COMPACT
#else
#define WORKER_COUNT 30u
#endif
#define TLS_OFFSET   0x1000u
static uint32_t g_thread_tibs[WORKER_COUNT + 1];

typedef struct {
    const GuestModuleInfo *info;
    uint32_t entry, references;
    int tls;
    bool thread_calls, attached, pinned;
} LoadedGuestModule;
static LoadedGuestModule *g_guest;
static LoadedGuestModule **g_load_order;
static size_t g_loaded_count;

static bool init_tls_slot(uint32_t tib, unsigned slot) {
    const ImageTls *tls = &g_tls[slot];
    uint32_t data = guest_alloc_zeroed(tls->size ? tls->size : 4u);
    if (!data) return false;
    if (tls->initialized_size) memcpy(recomp_ptr(data), recomp_ptr(tls->start), tls->initialized_size);
    recomp_write32(tib + TLS_OFFSET + slot * 4u, data);
    return true;
}

static void free_tls_slot(uint32_t tib, unsigned slot) {
    uint32_t address = tib + TLS_OFFSET + slot * 4u;
    uint32_t data = recomp_read32(address);
    if (data) guest_free(data);
    recomp_write32(address, 0);
}

static void discard_tls(unsigned slot) {
    for (unsigned i = 0; i <= WORKER_COUNT; ++i)
        if (g_thread_tibs[i]) free_tls_slot(g_thread_tibs[i], slot);
    g_tls[slot] = (ImageTls){0};
}

static int map_guest_module(LoadedGuestModule *g, const GuestModuleInfo *m) {
    char guest_path[256], path[1024];
    const char *win32_guest_root(void);
    int win32_translate_path(const char *, char *, size_t);
    snprintf(guest_path, sizeof(guest_path), "%s\\%s", win32_guest_root(), m->path);
    if (!win32_translate_path(guest_path, path, sizeof(path))) {
        fprintf(stderr, "recomp: %s is missing\n", guest_path);
        return ERROR_MOD_NOT_FOUND;
    }
    PeInfo info;
    uint32_t base;
    if (map_image(path, m->base, m, &info, &base) != 0) return 193;
    int tls = load_tls(&info, base);
    if (tls >= 0) {
        for (unsigned i = 0; i <= WORKER_COUNT; ++i) {
            if (g_thread_tibs[i] && !init_tls_slot(g_thread_tibs[i], (unsigned)tls)) {
                discard_tls((unsigned)tls);
                tls = -2;
                break;
            }
        }
    }
    if (tls == -2) {
        commit(base, m->size_of_image, PROT_NONE);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    printf("%s: mapped at %#010x (%#x bytes)%s\n", m->path, base, info.size_of_image,
           tls >= 0 ? ", static TLS" : "");
    bind_imports(&info, base);
    *g = (LoadedGuestModule){ .info = m, .entry = info.entry_point ? base + info.entry_point : 0,
                             .references = 1, .tls = tls, .thread_calls = true,
                             .pinned = !m->on_demand };
    g_load_order[g_loaded_count++] = g;
    return 0;
}

static void unmap_guest_module(LoadedGuestModule *g) {
    size_t i = 0;
    while (g_load_order[i] != g) ++i;
    --g_loaded_count;
    memmove(&g_load_order[i], &g_load_order[i + 1], (g_loaded_count - i) * sizeof(*g_load_order));
    if (g->tls >= 0) discard_tls((unsigned)g->tls);
    commit(g->info->base, g->info->size_of_image, PROT_NONE);
    *g = (LoadedGuestModule){0};
}

int recomp_load_guest_modules(const char *exe_path) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", exe_path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0'; else snprintf(dir, sizeof(dir), ".");
    void win32_set_install_dir(const char *);
    win32_set_install_dir(dir);

    if (!kGuestModuleCount) return 0;
    g_guest = calloc(kGuestModuleCount, sizeof(*g_guest));
    g_load_order = calloc(kGuestModuleCount, sizeof(*g_load_order));
    if (!g_guest || !g_load_order) return -1;
    for (size_t i = 0; i < kGuestModuleCount; ++i) {
        const GuestModuleInfo *m = &kGuestModules[i];
        if (!m->on_demand && map_guest_module(&g_guest[i], m) != 0) return -1;
    }
    return 0;
}

uint32_t recomp_guest_module_handle(const char *normalized_name) {
    const GuestModuleInfo *info = guest_module_info(normalized_name);
    if (!info || info == &kGuestExecutable) return info ? recomp_image_base : 0;
    lock_loader();
    uint32_t handle = g_guest[info - kGuestModules].info ? info->base : 0;
    unlock_loader();
    return handle;
}

static LoadedGuestModule *guest_by_handle(uint32_t handle) {
    for (size_t i = 0; i < g_loaded_count; ++i)
        if (g_load_order[i]->info->base == handle) return g_load_order[i];
    return NULL;
}

const GuestModuleInfo *recomp_loaded_module(uint32_t handle) {
    if (handle == recomp_image_base && handle) return &kGuestExecutable;
    lock_loader();
    const LoadedGuestModule *g = guest_by_handle(handle);
    const GuestModuleInfo *info = g ? g->info : NULL;
    unlock_loader();
    return info;
}

uint32_t recomp_image_containing(uint32_t addr) {
    if (addr >= recomp_image_base && addr - recomp_image_base < g_exe_size)
        return recomp_image_base;
    uint32_t base = 0;
    lock_loader();
    for (size_t i = 0; i < g_loaded_count; ++i) {
        const GuestModuleInfo *info = g_load_order[i]->info;
        if (addr >= info->base && addr - info->base < info->size_of_image) {
            base = info->base;
            break;
        }
    }
    unlock_loader();
    return base;
}

uint32_t recomp_guest_export(uint32_t handle, const char *name) {
    const GuestModuleInfo *info = recomp_loaded_module(handle);
    return info ? info_export(info, name) : 0;
}

uint32_t recomp_guest_export_ordinal(uint32_t handle, uint32_t ordinal) {
    const GuestModuleInfo *info = recomp_loaded_module(handle);
    return info ? info_export_ordinal(info, ordinal) : 0;
}

bool recomp_disable_thread_calls(uint32_t handle) {
    lock_loader();
    LoadedGuestModule *g = guest_by_handle(handle);
    bool allowed = g && g->tls < 0;
    if (allowed) g->thread_calls = false;
    unlock_loader();
    return allowed;
}

static uint32_t call_dll_main(Cpu *cpu, const LoadedGuestModule *g, uint32_t reason,
                              uint32_t reserved) {
    uint32_t args[] = { g->info->base, reason, reserved };
    return recomp_call_guest(cpu, g->entry, 3, args);
}

static bool attach_module(Cpu *cpu, LoadedGuestModule *g, uint32_t reserved) {
    if (g->tls >= 0) run_tls_callbacks(cpu, &g_tls[g->tls], 1);
    if (g->entry && !call_dll_main(cpu, g, 1, reserved)) {
        fprintf(stderr, "recomp: %s DllMain refused DLL_PROCESS_ATTACH\n", g->info->path);
        return false;
    }
    g->attached = true;
    printf("%s: attached\n", g->info->path);
    return true;
}

bool recomp_load_guest_module(Cpu *cpu, const char *name, uint32_t *handle) {
    const GuestModuleInfo *m = guest_module_info(name);
    if (!m) return false;
    if (m == &kGuestExecutable) {
        *handle = recomp_image_base;
        return true;
    }
    lock_loader();
    LoadedGuestModule *g = &g_guest[m - kGuestModules];
    uint32_t error = 0;
    if (g->info) {
        ++g->references;
    } else {
        error = map_guest_module(g, m);
        if (!error && !attach_module(cpu, g, 0)) {
            if (g->entry) call_dll_main(cpu, g, 0, 0);
            if (g->tls >= 0) run_tls_callbacks(cpu, &g_tls[g->tls], 0);
            unmap_guest_module(g);
            error = 1114; // ERROR_DLL_INIT_FAILED
        }
    }
    *handle = error ? 0 : m->base;
    unlock_loader();
    win32_set_last_error(error);
    return true;
}

bool recomp_free_guest_module(Cpu *cpu, uint32_t handle) {
    lock_loader();
    LoadedGuestModule *g = guest_by_handle(handle);
    if (g && g->references) {
        if (g->references > 1 || !g->pinned) --g->references;
        if (!g->references && g->attached) {
            g->attached = false;
            if (g->entry) call_dll_main(cpu, g, 0, 0);
            if (g->tls >= 0) run_tls_callbacks(cpu, &g_tls[g->tls], 0);
            unmap_guest_module(g);
        }
    }
    unlock_loader();
    return g != NULL;
}

void recomp_retain_guest_module(uint32_t handle, bool pin) {
    lock_loader();
    LoadedGuestModule *g = guest_by_handle(handle);
    if (g) {
        ++g->references;
        g->pinned |= pin;
    }
    unlock_loader();
}

bool recomp_attach_process(Cpu *cpu) {
    lock_loader();
    for (size_t i = 0; i < g_loaded_count; ++i) {
        LoadedGuestModule *g = g_load_order[i];
        if (!g->attached && !attach_module(cpu, g, 1)) {
            unlock_loader();
            return false;
        }
    }
    for (unsigned i = 0; i < MAX_TLS_IMAGES; ++i)
        if (g_tls[i].base == recomp_image_base) run_tls_callbacks(cpu, &g_tls[i], 1);
    unlock_loader();
    return true;
}

// ---------------------------------------------------------------------------
// Stack and thread block
// ---------------------------------------------------------------------------
// The guest reads the Thread Information Block through FS. Only the fields
// MSVC-generated code and the CRT actually touch are provided; anything else
// stays zero so an unexpected read is visibly wrong rather than plausible.
#ifdef RECOMP_COMPACT
#define TIB_ADDR    recomp_layout.tib
#define PEB_ADDR    recomp_layout.peb
#define STACK_TOP   recomp_layout.stack_top
#define STACK_SIZE  MAIN_STACK_SIZE
#define WORKER_BASE recomp_layout.worker_base
#define WORKER_STRIDE recomp_layout.worker_stride
#else
#define TIB_ADDR    0x7FFD0000u
#define PEB_ADDR    0x7FFC0000u
#define STACK_TOP   0x7F000000u
#define STACK_SIZE  (8u << 20)
#define WORKER_BASE 0x60000000u
#define WORKER_STRIDE (16u << 20)
#endif
#define TIB_SIZE    0x10000u

static pthread_mutex_t worker_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t worker_slots;

uint32_t guest_alloc_zeroed(uint32_t size);
int guest_free(uint32_t addr);

static void free_worker_slot(unsigned slot) {
    commit(WORKER_BASE + slot * WORKER_STRIDE, WORKER_STRIDE, PROT_NONE);
    pthread_mutex_lock(&worker_lock);
    worker_slots &= ~(1u << slot);
    pthread_mutex_unlock(&worker_lock);
}

int recomp_init_thread(Cpu *cpu, uint32_t requested_stack, bool main_thread) {
    uint32_t tib = TIB_ADDR, top = STACK_TOP;
    uint32_t size = STACK_SIZE;
#ifdef RECOMP_COMPACT
    if (!main_thread) size = recomp_layout.worker_stack;
#endif
    unsigned slot = WORKER_COUNT;
    if (main_thread) {
        if (commit(PEB_ADDR, TIB_SIZE, PROT_READ | PROT_WRITE) != 0) return -1;
        uint32_t params = PEB_ADDR + 0x1000;
        recomp_write32(PEB_ADDR + 0x08, recomp_image_base);
        recomp_write32(PEB_ADDR + 0x10, params);
        recomp_write32(PEB_ADDR + 0x18, 0x00BEEF01u);  // GetProcessHeap()
        recomp_write32(params + 0x00, 0x1000);
        recomp_write32(params + 0x04, 0x1000);
        recomp_write32(params + 0x08, 1);            // normalized, desktop process
    } else {
        uint32_t page = (uint32_t)getpagesize();
        if (requested_stack > WORKER_STRIDE - TIB_SIZE - page) return -1;
        if (requested_stack > size) size = (requested_stack + page - 1) & ~(page - 1);
        pthread_mutex_lock(&worker_lock);
        for (slot = 0; slot < WORKER_COUNT; ++slot) {
            if (!(worker_slots & (1u << slot))) {
                worker_slots |= 1u << slot;
                break;
            }
        }
        pthread_mutex_unlock(&worker_lock);
        if (slot == WORKER_COUNT) return -1;
        tib = WORKER_BASE + (slot + 1) * WORKER_STRIDE - TIB_SIZE;
        top = tib;
    }
    if (commit(top - size, size, PROT_READ | PROT_WRITE) != 0 ||
        commit(tib, TIB_SIZE, PROT_READ | PROT_WRITE) != 0) goto fail;

    memset(cpu, 0, sizeof(*cpu));
    cpu->esp = top - 0x20;
    cpu->fs_base = tib;
    cpu->fpu_control = 0x027F;   // the x87 default: round to nearest, 53-bit
    cpu->mxcsr = 0x1F80;

    recomp_write32(tib + 0x00, UINT32_MAX);          // SEH chain: none
    recomp_write32(tib + 0x04, top);                 // stack base
    recomp_write32(tib + 0x08, top - size);          // stack limit
    recomp_write32(tib + 0x18, tib);                 // self pointer
    recomp_write32(tib + 0x20, (uint32_t)getpid());
    recomp_write32(tib + 0x24, (uint32_t)gettid());
    recomp_write32(tib + 0x30, PEB_ADDR);
    lock_loader();
    for (unsigned i = 0; i < MAX_TLS_IMAGES; ++i) {
        if (g_tls[i].base && !init_tls_slot(tib, i)) {
            while (i) free_tls_slot(tib, --i);
            unlock_loader();
            goto fail;
        }
    }
    recomp_write32(tib + 0x2c, tib + TLS_OFFSET);    // ThreadLocalStoragePointer
    g_thread_tibs[slot] = tib;
    unlock_loader();
    return 0;

fail:
    if (slot < WORKER_COUNT) free_worker_slot(slot);
    return -1;
}

void recomp_free_thread(Cpu *cpu) {
    uint32_t tib = cpu->fs_base;
    unsigned slot = tib == TIB_ADDR ? WORKER_COUNT : (tib - WORKER_BASE) / WORKER_STRIDE;
    lock_loader();
    for (unsigned i = 0; i < MAX_TLS_IMAGES; ++i)
        if (g_tls[i].base) free_tls_slot(tib, i);
    g_thread_tibs[slot] = 0;
    unlock_loader();
    if (slot < WORKER_COUNT) free_worker_slot(slot);
    cpu->fs_base = 0;
}

// Thread attach/detach (2/3) and process detach (0) notifications. Process
// attach goes through recomp_attach_process, which can fail.
void recomp_notify_tls(Cpu *cpu, uint32_t reason) {
    lock_loader();
    const ImageTls *exe = NULL;
    for (unsigned i = 0; i < MAX_TLS_IMAGES; ++i)
        if (g_tls[i].base == recomp_image_base) exe = &g_tls[i];

    if (reason == 2) {
        for (size_t i = 0; i < g_loaded_count; ++i) {
            const LoadedGuestModule *g = g_load_order[i];
            if (!g->attached) continue;
            if (g->tls >= 0) run_tls_callbacks(cpu, &g_tls[g->tls], reason);
            if (g->entry && g->thread_calls) call_dll_main(cpu, g, reason, 0);
        }
        if (exe) run_tls_callbacks(cpu, exe, reason);
        unlock_loader();
        return;
    }
    // Detach runs in the reverse order of attach.
    if (exe) run_tls_callbacks(cpu, exe, reason);
    for (size_t i = g_loaded_count; i-- > 0;) {
        const LoadedGuestModule *g = g_load_order[i];
        if (!g->attached) continue;
        if (g->entry && (reason == 0 || g->thread_calls))
            call_dll_main(cpu, g, reason, reason == 0 ? 1u : 0u);
        if (g->tls >= 0) run_tls_callbacks(cpu, &g_tls[g->tls], reason);
    }
    unlock_loader();
}
