#ifndef RECOMP_ANDROID_PERFHINT_H
#define RECOMP_ANDROID_PERFHINT_H

#include <stdint.h>

// Dynamically binds Android's ADPF APerformanceHintManager (API 31+) so the
// scheduler keeps big CPU cores boosted during intense RTS battles. Safe no-op
// on Android 7–11.
void recomp_perfhint_register_thread(void);
void recomp_perfhint_frame_done(int64_t work_duration_ns);
void recomp_perfhint_set_target_ns(int64_t target_ns);
// Restricts thread `tid` (0 = the caller) to the big cores of a big.LITTLE
// CPU. No-op on CPUs whose cores all have the same capacity.
void recomp_cpu_prefer_fast(int tid);
// Lets the calling thread run on every core again. New guest threads call it
// first, since they would otherwise inherit their creator's big-core mask.
void recomp_cpu_allow_all(void);

#endif
