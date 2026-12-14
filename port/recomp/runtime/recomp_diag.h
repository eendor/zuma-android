#ifndef RECOMP_DIAG_H
#define RECOMP_DIAG_H

#include <stdbool.h>
#include <stdint.h>

void recomp_diag_set_gpu(const char *renderer, const char *version);
void recomp_diag_record_cache(unsigned slot, bool hit, uint64_t ms, const char *detail);
void recomp_diag_record_frame(int64_t dt_ns, uint32_t draws, int render_w, int render_h,
                              int display_w, int display_h, int fps_limit, int render_scale);
// Work done during the current frame, so slow frames can be attributed.
enum { DIAG_WORK_SHADER = 0, DIAG_WORK_READBACK = 1, DIAG_WORK_UPLOAD_BYTES = 2, DIAG_WORK_KINDS = 3 };
void recomp_diag_note(unsigned kind, uint64_t amount);
// Frames per second over the last half second, times ten (0 before the first frame).
int recomp_diag_live_fps_x10(void);
void recomp_diag_record_stop(const char *reason, const char *detail);
void recomp_diag_flush(void);

#endif
