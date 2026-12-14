#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1  // cpu_set_t, sched_setaffinity
#endif
#include "android_perfhint.h"

#ifdef __ANDROID__
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

typedef APerformanceHintManager *(*FnGetManager)(void);
typedef APerformanceHintSession *(*FnCreateSession)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int (*FnReportActual)(APerformanceHintSession *, int64_t);
typedef int (*FnUpdateTarget)(APerformanceHintSession *, int64_t);
typedef int (*FnSetThreads)(APerformanceHintSession *, const int32_t *, size_t);

static pthread_mutex_t g_hint_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_hint_probed;
static APerformanceHintManager *g_mgr;
static APerformanceHintSession *g_session;
static FnGetManager g_fn_get_mgr;
static FnCreateSession g_fn_create;
static FnReportActual g_fn_report;
static FnUpdateTarget g_fn_update_target;
static FnSetThreads g_fn_set_threads;
static int64_t g_target_ns = 16666667LL;
static int32_t g_tids[4];
static size_t g_tid_count;

static void probe_adpf_locked(void) {
    if (g_hint_probed) return;
    g_hint_probed = true;
    void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    g_fn_get_mgr = (FnGetManager)dlsym(lib, "APerformanceHint_getManager");
    g_fn_create = (FnCreateSession)dlsym(lib, "APerformanceHint_createSession");
    g_fn_report = (FnReportActual)dlsym(lib, "APerformanceHint_reportActualWorkDuration");
    g_fn_update_target = (FnUpdateTarget)dlsym(lib, "APerformanceHint_updateTargetWorkDuration");
    g_fn_set_threads = (FnSetThreads)dlsym(lib, "APerformanceHint_setThreads");
    if (g_fn_get_mgr && g_fn_create && g_fn_report) {
        g_mgr = g_fn_get_mgr();
    }
}

void recomp_perfhint_register_thread(void) {
    int32_t tid = (int32_t)syscall(__NR_gettid);
    pthread_mutex_lock(&g_hint_lock);
    probe_adpf_locked();
    if (!g_mgr) {
        pthread_mutex_unlock(&g_hint_lock);
        return;
    }
    for (size_t i = 0; i < g_tid_count; ++i) {
        if (g_tids[i] == tid) {
            pthread_mutex_unlock(&g_hint_lock);
            return;
        }
    }
    if (g_tid_count < 4) {
        g_tids[g_tid_count++] = tid;
    }
    if (!g_session) {
        g_session = g_fn_create(g_mgr, g_tids, g_tid_count, g_target_ns);
        if (g_session) {
            __android_log_print(ANDROID_LOG_INFO, "recomp",
                                "ADPF performance hint session active (%zu thread(s))", g_tid_count);
        }
    } else if (g_fn_set_threads) {
        g_fn_set_threads(g_session, g_tids, g_tid_count);
    }
    pthread_mutex_unlock(&g_hint_lock);
}

void recomp_perfhint_frame_done(int64_t work_duration_ns) {
    if (work_duration_ns <= 0) return;
    // Clamp outliers (loading screens / pause) to 100 ms so ADPF stays responsive.
    if (work_duration_ns > 100000000LL) work_duration_ns = 100000000LL;
    pthread_mutex_lock(&g_hint_lock);
    if (g_session && g_fn_report) {
        g_fn_report(g_session, work_duration_ns);
    }
    pthread_mutex_unlock(&g_hint_lock);
}
void recomp_perfhint_set_target_ns(int64_t target_ns) {
    if (target_ns < 4000000LL) target_ns = 4000000LL;
    if (target_ns > 50000000LL) target_ns = 50000000LL;
    pthread_mutex_lock(&g_hint_lock);
    g_target_ns = target_ns;
    if (g_session && g_fn_update_target) {
        g_fn_update_target(g_session, g_target_ns);
    }
    pthread_mutex_unlock(&g_hint_lock);
}
// The guest thread and the GL thread hand each draw back and forth
// synchronously, so together they are the frame's critical path. Without an
// ADPF session (unsupported on many MediaTek devices) the scheduler was seen
// running the guest thread on a little core 41% of the time while the GL
// thread's spin-wait held a big core. Pinning both to the big cores fixes that.
static pthread_once_t g_fast_once = PTHREAD_ONCE_INIT;
static cpu_set_t g_fast_set, g_all_set;
static bool g_fast_valid;
static atomic_bool g_pinned_any;

static long read_cpu_long(int cpu, const char *leaf) {
    char path[96];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/%s", cpu, leaf);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    long value = -1;
    if (fscanf(f, "%ld", &value) != 1) value = -1;
    fclose(f);
    return value;
}

static void probe_fast_cpus(void) {
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n < 2 || n > 64) return;
    long capacity[64], top = 0, low = 0;
    for (int i = 0; i < n; ++i) {
        // Only cpu_capacity (EAS) is trusted: max frequency cannot tell an
        // A55 at 2.0 GHz from an A76 at 2.05 GHz.
        capacity[i] = read_cpu_long(i, "cpu_capacity");
        if (capacity[i] <= 0) return;
        if (capacity[i] > top) top = capacity[i];
        if (!low || capacity[i] < low) low = capacity[i];
    }
    CPU_ZERO(&g_fast_set);
    CPU_ZERO(&g_all_set);
    int fast = 0;
    char list[160] = "";
    for (int i = 0; i < n; ++i) {
        CPU_SET(i, &g_all_set);
        if (capacity[i] * 2 <= top) continue;  // little cores: at most half the top capacity
        CPU_SET(i, &g_fast_set);
        size_t used = strlen(list);
        snprintf(list + used, sizeof(list) - used, "%s%d", fast ? "," : "", i);
        fast++;
    }
    g_fast_valid = fast > 0 && fast < n;
    __android_log_print(ANDROID_LOG_INFO, "recomp", "CPU capacity %ld..%ld: %s%s", low, top,
                        g_fast_valid ? "guest and GL threads prefer big cores " : "uniform, threads not pinned",
                        g_fast_valid ? list : "");
}

void recomp_cpu_prefer_fast(int tid) {
    pthread_once(&g_fast_once, probe_fast_cpus);
    if (!g_fast_valid || tid < 0) return;
    // A failure (cores offline, restricted cpuset) leaves the old mask in
    // place; callers retry periodically.
    if (sched_setaffinity(tid, sizeof(g_fast_set), &g_fast_set) == 0) {
        atomic_store_explicit(&g_pinned_any, true, memory_order_release);
        return;
    }
    static bool logged;
    if (!logged) {
        logged = true;
        __android_log_print(ANDROID_LOG_INFO, "recomp", "Big-core affinity unavailable (errno %d)", errno);
    }
}

void recomp_cpu_allow_all(void) {
    // A new thread inherits its creator's mask, so without this every thread
    // the pinned guest thread starts (timers, streaming) would crowd the
    // big cores too.
    if (!atomic_load_explicit(&g_pinned_any, memory_order_acquire)) return;
    sched_setaffinity(0, sizeof(g_all_set), &g_all_set);
}
#else
void recomp_perfhint_register_thread(void) {}
void recomp_perfhint_frame_done(int64_t work_duration_ns) { (void)work_duration_ns; }
void recomp_perfhint_set_target_ns(int64_t target_ns) { (void)target_ns; }
void recomp_cpu_prefer_fast(int tid) { (void)tid; }
void recomp_cpu_allow_all(void) {}
#endif
