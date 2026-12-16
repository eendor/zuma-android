#include "recomp_runtime.h"
#include "android_perfhint.h"
#include "guest_thread.h"
#include "win32_abi.h"
#include "win32_sync.h"

#include <errno.h>
#include <stdlib.h>

#define TIMER_PERIODIC          0x001u
#define TIMER_KILL_SYNCHRONOUS  0x100u
#define TIMERR_NOCANDO          97u
#define MAX_TIMERS              16u

typedef struct {
    pthread_cond_t wake;
    uint32_t id, delay, target, user, flags;
    bool cancelled;
} MultimediaTimer;

static MultimediaTimer *timers[MAX_TIMERS];
static uint32_t next_timer_id;
static pthread_mutex_t timer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t timer_removed = PTHREAD_COND_INITIALIZER;
static _Thread_local MultimediaTimer *running_timer;

static MultimediaTimer *find_timer(uint32_t id) {
    for (unsigned i = 0; i < MAX_TIMERS; ++i)
        if (timers[i] && timers[i]->id == id) return timers[i];
    return NULL;
}

static uint32_t timer_loop(Cpu *cpu, void *arg) {
    MultimediaTimer *timer = arg;
    uint32_t callback_args[] = { timer->id, 0, timer->user, 0, 0 };
    recomp_notify_tls(cpu, 2);
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    win32_add_ms(&deadline, timer->delay);
    for (;;) {
        pthread_mutex_lock(&timer_lock);
        while (!timer->cancelled) {
            int rc = pthread_cond_timedwait(&timer->wake, &timer_lock, &deadline);
            if (rc == ETIMEDOUT) break;
        }
        bool cancelled = timer->cancelled;
        pthread_mutex_unlock(&timer_lock);
        if (cancelled) break;
        recomp_call_guest(cpu, timer->target, 5, callback_args);
        if (!(timer->flags & TIMER_PERIODIC)) break;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        win32_add_ms(&deadline, timer->delay);
        if (deadline.tv_sec < now.tv_sec ||
            (deadline.tv_sec == now.tv_sec && deadline.tv_nsec < now.tv_nsec)) {
            deadline = now;
            win32_add_ms(&deadline, timer->delay);
        }
    }
    win32_fls_cleanup(cpu);
    recomp_notify_tls(cpu, 3);
    return 0;
}

static void *timer_thread(void *arg) {
    MultimediaTimer *timer = arg;
    recomp_cpu_allow_all();
    running_timer = timer;
    Cpu cpu;
    if (recomp_init_thread(&cpu, 0, false) == 0) {
        recomp_run_thread(&cpu, timer_loop, timer, NULL);
        recomp_free_thread(&cpu);
    }
    pthread_mutex_lock(&timer_lock);
    for (unsigned i = 0; i < MAX_TIMERS; ++i) {
        if (timers[i] != timer) continue;
        timers[i] = NULL;
        break;
    }
    pthread_cond_broadcast(&timer_removed);
    pthread_mutex_unlock(&timer_lock);
    pthread_cond_destroy(&timer->wake);
    free(timer);
    return NULL;
}

WIN32_IMPORT(winmm, timeSetEvent) {
    uint32_t delay = ARG32(0), target = ARG32(2), flags = ARG32(4);
    if (!delay || !target || flags & ~(TIMER_PERIODIC | TIMER_KILL_SYNCHRONOUS)) {
        return_stdcall(cpu, 0, 5);
        return;
    }
    MultimediaTimer *timer = calloc(1, sizeof(*timer));
    if (!timer || win32_init_wait_cond(&timer->wake) != 0) {
        free(timer);
        return_stdcall(cpu, 0, 5);
        return;
    }
    timer->delay = delay;
    timer->target = target;
    timer->user = ARG32(3);
    timer->flags = flags;

    uint32_t id = 0;
    pthread_mutex_lock(&timer_lock);
    for (unsigned i = 0; i < MAX_TIMERS; ++i) {
        if (timers[i]) continue;
        do { ++next_timer_id; } while (!next_timer_id || find_timer(next_timer_id));
        timer->id = next_timer_id;
        timers[i] = timer;
        pthread_t thread;
        // Same stack as CreateThread workers: callbacks run recompiled guest
        // code on this host stack, and 32-bit Android's default is small.
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        int created = pthread_create(&thread, &attr, timer_thread, timer);
        pthread_attr_destroy(&attr);
        if (created == 0) {
            pthread_detach(thread);
            id = timer->id;
        } else timers[i] = NULL;
        break;
    }
    pthread_mutex_unlock(&timer_lock);
    if (!id) {
        pthread_cond_destroy(&timer->wake);
        free(timer);
    }
    return_stdcall(cpu, id, 5);
}

WIN32_IMPORT(winmm, timeKillEvent) {
    uint32_t id = ARG32(0);
    pthread_mutex_lock(&timer_lock);
    MultimediaTimer *timer = find_timer(id);
    if (timer) {
        timer->cancelled = true;
        pthread_cond_signal(&timer->wake);
        bool synchronous = (timer->flags & TIMER_KILL_SYNCHRONOUS) && running_timer != timer;
        while (synchronous && find_timer(id)) pthread_cond_wait(&timer_removed, &timer_lock);
    }
    pthread_mutex_unlock(&timer_lock);
    return_stdcall(cpu, timer ? 0 : TIMERR_NOCANDO, 1);
}

void win32_shutdown_timers(void) {
    pthread_mutex_lock(&timer_lock);
    for (unsigned i = 0; i < MAX_TIMERS; ++i) {
        while (timers[i]) {
            timers[i]->cancelled = true;
            pthread_cond_signal(&timers[i]->wake);
            pthread_cond_wait(&timer_removed, &timer_lock);
        }
    }
    pthread_mutex_unlock(&timer_lock);
}
