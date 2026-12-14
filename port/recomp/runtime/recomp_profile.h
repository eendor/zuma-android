#ifndef RECOMP_PROFILE_H
#define RECOMP_PROFILE_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

typedef enum {
    BOOT_LOOKUP, BOOT_OPEN, BOOT_READ, BOOT_READ_BYTES, BOOT_SEEK, BOOT_WRITE,
    BOOT_H2O_OPEN, BOOT_H2O_MAP, BOOT_H2O_READ, BOOT_H2O_BYTES, BOOT_H2O_SEEK,
    BOOT_HEAP_ALLOC, BOOT_HEAP_FREE, BOOT_GUEST_DEBUG, BOOT_LOG_WRITES,
    BOOT_COUNTER_COUNT
} BootCounter;

extern atomic_bool recomp_boot_counting;
extern _Atomic uint64_t recomp_boot_counts[BOOT_COUNTER_COUNT];
extern bool recomp_audit_draws;

static inline void recomp_boot_count(BootCounter counter, uint64_t delta) {
    if (atomic_load_explicit(&recomp_boot_counting, memory_order_relaxed))
        atomic_fetch_add_explicit(&recomp_boot_counts[counter], delta, memory_order_relaxed);
}

void recomp_boot_profile_options(bool count, bool draw_audit);
void recomp_boot_profile_begin(void);
void recomp_boot_mark(const char *stage);
void recomp_boot_first_archive(void);
void recomp_boot_main_loop(void);
void recomp_boot_level_begin(void);
void recomp_boot_presented(void);
bool recomp_boot_has_presented(void);

struct Cpu;
bool recomp_workbook_load_or_run(struct Cpu *cpu);
bool recomp_scriptcmd_load_or_run(struct Cpu *cpu);

// The count covers native runtime logcat writes, not Android/framework logs
// or guest writes to files (which have a separate counter).
int recomp_android_log(int priority, const char *tag, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

#endif
