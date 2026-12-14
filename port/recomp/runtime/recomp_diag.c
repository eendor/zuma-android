#include "recomp_diag.h"
#include "recomp_profile.h"

#include <android/log.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

const char *win32_get_install_dir(void);
const char *win32_get_runtime_dir(void);

static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_renderer[128] = "unknown";
static char g_gl_version[128] = "unknown";
static char g_cache_status[2][128] = { "not yet run", "not yet run" };
static char g_stop_reason[64] = "none";
static char g_stop_detail[512] = "";

static uint64_t g_total_frames;
static uint64_t g_total_draws;
static uint64_t g_win_frames;
static uint64_t g_win_draws;
static int64_t  g_win_ns;
static int64_t  g_win_max_ns;
static int64_t  g_session_max_ns;
static double   g_last_avg_fps;
static double   g_last_min_fps;
static double   g_last_max_ms;
static double   g_last_avg_draws;
static uint64_t g_stutter_frames_33ms;
static uint64_t g_stutter_frames_50ms;
static int      g_render_w, g_render_h, g_disp_w, g_disp_h;
static int      g_fps_limit, g_render_scale = 75;
static int64_t  g_last_flush_ns;

// Per-frame work counters and how many >50 ms frames coincided with each.
// A frame is "upload heavy" above 4 MiB of decoded texture data.
#define UPLOAD_HEAVY_BYTES (4u << 20)
static _Atomic uint64_t g_frame_work[DIAG_WORK_KINDS];
static uint64_t g_slow_shader, g_slow_readback, g_slow_upload, g_slow_unexplained;
static uint64_t g_total_shaders, g_total_readbacks;

static uint64_t g_live_frames;
static int64_t g_live_ns;
static _Atomic int g_live_fps_x10;

int recomp_diag_live_fps_x10(void) { return atomic_load(&g_live_fps_x10); }

void recomp_diag_note(unsigned kind, uint64_t amount) {
    if (kind < DIAG_WORK_KINDS) atomic_fetch_add(&g_frame_work[kind], amount);
}

static int64_t diag_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void flush_locked(void) {
    const char *dir = win32_get_runtime_dir();
    if (!dir || !dir[0]) dir = win32_get_install_dir();
    if (!dir || !dir[0]) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/diagnostics.txt", dir);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    double session_max_ms = (double)g_session_max_ns / 1e6;
    double avg_draws_all = g_total_frames ? (double)g_total_draws / (double)g_total_frames : 0.0;
    fprintf(f,
            "=== Battle Realms Android Recomp Diagnostics ===\n"
            "GPU Renderer: %s\n"
            "GLES Version: %s\n"
            "Render Scale: %d%% (%dx%d -> display %dx%d)\n"
            "FPS Limit: %s (%d)\n"
            "--- Performance Metrics ---\n"
            "Total Frames: %" PRIu64 "\n"
            "Recent Avg FPS: %.1f\n"
            "Recent Worst Frame: %.1f ms (%.1f FPS)\n"
            "Session Worst Frame: %.1f ms\n"
            "Stutter Frames (>33ms / >50ms): %" PRIu64 " / %" PRIu64 "\n"
            "Avg Draw Calls/Frame: %.1f (recent %.1f)\n"
            "Slow (>50ms) frames with shader compile / GPU readback / >4MiB upload / none: "
            "%" PRIu64 " / %" PRIu64 " / %" PRIu64 " / %" PRIu64 "\n"
            "Shader programs built: %" PRIu64 ", GPU readbacks: %" PRIu64 "\n"
            "--- Cache Status ---\n"
            "workbook.cache: %s\n"
            "scriptcmd.cache: %s\n"
            "--- Session Status ---\n"
            "Stop Reason: %s\n"
            "Detail: %s\n",
            g_renderer, g_gl_version,
            g_render_scale, g_render_w, g_render_h, g_disp_w, g_disp_h,
            g_fps_limit > 0 ? "Capped" : "Auto/VSync", g_fps_limit,
            g_total_frames,
            g_last_avg_fps,
            g_last_max_ms, g_last_min_fps,
            session_max_ms,
            g_stutter_frames_33ms, g_stutter_frames_50ms,
            avg_draws_all, g_last_avg_draws,
            g_slow_shader, g_slow_readback, g_slow_upload, g_slow_unexplained,
            g_total_shaders, g_total_readbacks,
            g_cache_status[0], g_cache_status[1],
            g_stop_reason, g_stop_detail[0] ? g_stop_detail : "(running / clean exit)");
    fclose(f);
}

void recomp_diag_set_gpu(const char *renderer, const char *version) {
    pthread_mutex_lock(&g_diag_lock);
    if (renderer) snprintf(g_renderer, sizeof(g_renderer), "%s", renderer);
    if (version) snprintf(g_gl_version, sizeof(g_gl_version), "%s", version);
    pthread_mutex_unlock(&g_diag_lock);
}

void recomp_diag_record_cache(unsigned slot, bool hit, uint64_t ms, const char *detail) {
    if (slot >= 2) return;
    pthread_mutex_lock(&g_diag_lock);
    snprintf(g_cache_status[slot], sizeof(g_cache_status[slot]),
             "%s (%" PRIu64 " ms)%s%s",
             hit ? "HIT" : "MISS", ms,
             (detail && detail[0]) ? " — " : "",
             (detail && detail[0]) ? detail : "");
    flush_locked();
    pthread_mutex_unlock(&g_diag_lock);
}

void recomp_diag_record_frame(int64_t dt_ns, uint32_t draws, int render_w, int render_h,
                              int display_w, int display_h, int fps_limit, int render_scale) {
    uint64_t work[DIAG_WORK_KINDS];
    for (unsigned i = 0; i < DIAG_WORK_KINDS; ++i) work[i] = atomic_exchange(&g_frame_work[i], 0);
    if (dt_ns <= 0 || dt_ns > 5000000000LL) return;
    pthread_mutex_lock(&g_diag_lock);
    g_total_shaders += work[DIAG_WORK_SHADER];
    g_total_readbacks += work[DIAG_WORK_READBACK];
    if (dt_ns > 50000000LL) {
        bool explained = false;
        if (work[DIAG_WORK_SHADER]) { ++g_slow_shader; explained = true; }
        if (work[DIAG_WORK_READBACK]) { ++g_slow_readback; explained = true; }
        if (work[DIAG_WORK_UPLOAD_BYTES] > UPLOAD_HEAVY_BYTES) { ++g_slow_upload; explained = true; }
        if (!explained) ++g_slow_unexplained;
    }
    // Short window for the on-screen FPS counter.
    ++g_live_frames;
    g_live_ns += dt_ns;
    if (g_live_ns >= 500000000LL) {
        atomic_store(&g_live_fps_x10, (int)((double)g_live_frames * 1e10 / (double)g_live_ns));
        g_live_frames = 0;
        g_live_ns = 0;
    }
    ++g_total_frames;
    g_total_draws += draws;
    ++g_win_frames;
    g_win_draws += draws;
    g_win_ns += dt_ns;
    if (dt_ns > g_win_max_ns) g_win_max_ns = dt_ns;
    if (dt_ns > g_session_max_ns) g_session_max_ns = dt_ns;
    if (dt_ns > 33333333LL) ++g_stutter_frames_33ms;
    if (dt_ns > 50000000LL) ++g_stutter_frames_50ms;
    g_render_w = render_w;
    g_render_h = render_h;
    g_disp_w = display_w;
    g_disp_h = display_h;
    g_fps_limit = fps_limit;
    g_render_scale = render_scale;

    int64_t now = diag_now_ns();
    if (g_last_flush_ns == 0) g_last_flush_ns = now;
    if (now - g_last_flush_ns >= 5000000000LL && g_win_frames > 0 && g_win_ns > 0) {
        g_last_avg_fps = (double)g_win_frames * 1e9 / (double)g_win_ns;
        g_last_max_ms = (double)g_win_max_ns / 1e6;
        g_last_min_fps = g_win_max_ns > 0 ? (1e9 / (double)g_win_max_ns) : 0.0;
        g_last_avg_draws = (double)g_win_draws / (double)g_win_frames;
        recomp_android_log(ANDROID_LOG_INFO, "recomp",
                           "Perf: avg=%.1f FPS, worst=%.1f ms, draws=%.0f/f, res=%dx%d (%d%%)",
                           g_last_avg_fps, g_last_max_ms, g_last_avg_draws,
                           g_render_w, g_render_h, g_render_scale);
        flush_locked();
        g_win_frames = 0;
        g_win_draws = 0;
        g_win_ns = 0;
        g_win_max_ns = 0;
        g_last_flush_ns = now;
    }
    pthread_mutex_unlock(&g_diag_lock);
}

void recomp_diag_record_stop(const char *reason, const char *detail) {
    pthread_mutex_lock(&g_diag_lock);
    if (reason) snprintf(g_stop_reason, sizeof(g_stop_reason), "%s", reason);
    if (detail) snprintf(g_stop_detail, sizeof(g_stop_detail), "%s", detail);
    flush_locked();
    pthread_mutex_unlock(&g_diag_lock);
}

void recomp_diag_flush(void) {
    pthread_mutex_lock(&g_diag_lock);
    flush_locked();
    pthread_mutex_unlock(&g_diag_lock);
}
