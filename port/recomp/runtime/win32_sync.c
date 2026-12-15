// Waitable Win32 objects and worker threads share the same handle lifetime.
#include "recomp_runtime.h"
#include "android_perfhint.h"
#include "guest_thread.h"
#include "win32_abi.h"
#include "win32_sync.h"

#include <errno.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CURRENT_THREAD        0xfffffffeu
#define WAIT_TIMEOUT          0x102u
#define WAIT_IO_COMPLETION    0xc0u
#define WAIT_FAILED           UINT32_MAX
#define INFINITE              UINT32_MAX
#define CREATE_SUSPENDED      0x4u
#define STACK_SIZE_RESERVE    0x10000u
#define ERROR_NOT_OWNER       288u
#define ERROR_TIMEOUT         1460u

typedef struct Apc {
    struct Apc *next;
    uint32_t target, parameter;
} Apc;

struct Win32Waitable {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    atomic_uint refs;
    Win32WaitKind kind;
    bool signalled, manual_reset; // events, and termination for threads
    pid_t owner;
    uint32_t recursion;
    uint64_t due_ns, period_ns;
    struct {
        uint32_t entry, argument, stack, tid, exit_code;
        unsigned suspended;
        bool initialized, failed;
        Apc *first_apc, *last_apc;
    } thread;
};

static _Thread_local Win32Waitable *current_thread;
static uint32_t wait_sequence;
static int futex_wait(uint32_t *word, uint32_t expected, const struct timespec *timeout);
static void futex_wake(uint32_t *word, int count);
static bool dispatch_apcs(Cpu *cpu, Win32Waitable *w);
bool win32_poll_socket_events(void);

void win32_notify_waiters(void) {
    __atomic_add_fetch(&wait_sequence, 1, __ATOMIC_RELEASE);
    futex_wake(&wait_sequence, INT32_MAX);
}

int win32_init_wait_cond(pthread_cond_t *cond) {
    pthread_condattr_t attr;
    int result = pthread_condattr_init(&attr);
    if (result != 0) return result;
    result = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!result) result = pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
    return result;
}

void win32_add_ms(struct timespec *time, uint32_t ms) {
    time->tv_sec += ms / 1000u;
    time->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (time->tv_nsec >= 1000000000L) {
        ++time->tv_sec;
        time->tv_nsec -= 1000000000L;
    }
}

static Win32Waitable *waitable_new(Win32WaitKind kind) {
    Win32Waitable *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    if (pthread_mutex_init(&w->lock, NULL) != 0) { free(w); return NULL; }
    if (win32_init_wait_cond(&w->changed) != 0) {
        pthread_mutex_destroy(&w->lock);
        free(w);
        return NULL;
    }
    atomic_init(&w->refs, 1);
    w->kind = kind;
    return w;
}

void win32_waitable_retain(Win32Waitable *w) {
    atomic_fetch_add_explicit(&w->refs, 1, memory_order_relaxed);
}

void win32_waitable_release(Win32Waitable *w) {
    if (atomic_fetch_sub_explicit(&w->refs, 1, memory_order_acq_rel) != 1) return;
    Apc *apc = w->thread.first_apc;
    while (apc) {
        Apc *next = apc->next;
        free(apc);
        apc = next;
    }
    pthread_cond_destroy(&w->changed);
    pthread_mutex_destroy(&w->lock);
    free(w);
}

static uint32_t make_handle(Win32Waitable *w) {
    uint32_t handle = w ? win32_handle_create_waitable(w, w->kind) : 0;
    if (!handle && w) win32_waitable_release(w);
    win32_set_last_error(handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return handle;
}

static Win32Waitable *waitable_of(uint32_t handle, Win32WaitKind expected) {
    Win32WaitKind kind;
    Win32Waitable *w = win32_handle_get_waitable(handle, &kind);
    if (w && kind == expected) return w;
    if (w) win32_waitable_release(w);
    win32_set_last_error(ERROR_INVALID_HANDLE);
    return NULL;
}

WIN32_IMPORT(kernel32, CreateMutexA) {
    Win32Waitable *w = waitable_new(WIN32_MUTEX);
    if (w && ARG32(1)) {
        w->owner = gettid();
        w->recursion = 1;
    }
    return_stdcall(cpu, make_handle(w), 3);
}

#ifdef ZUMA_REVENGE
WIN32_IMPORT(kernel32, CreateMutexW) { impl_kernel32__CreateMutexA(cpu); }
#endif

WIN32_IMPORT(kernel32, ReleaseMutex) {
    Win32Waitable *w = waitable_of(ARG32(0), WIN32_MUTEX);
    if (!w) { return_stdcall(cpu, 0, 1); return; }
    pthread_mutex_lock(&w->lock);
    bool own = w->owner == gettid();
    if (own && --w->recursion == 0) {
        w->owner = 0;
        win32_notify_waiters();
    }
    pthread_mutex_unlock(&w->lock);
    win32_waitable_release(w);
    if (!own) win32_set_last_error(ERROR_NOT_OWNER);
    return_stdcall(cpu, own, 1);
}

uint32_t win32_new_event(bool manual_reset, bool signalled) {
    Win32Waitable *w = waitable_new(WIN32_EVENT);
    if (w) {
        w->manual_reset = manual_reset;
        w->signalled = signalled;
    }
    return make_handle(w);
}

WIN32_IMPORT(kernel32, CreateEventA) {
    return_stdcall(cpu, win32_new_event(ARG32(1) != 0, ARG32(2) != 0), 4);
}

WIN32_IMPORT(kernel32, CreateEventW) {
    return_stdcall(cpu, win32_new_event(ARG32(1) != 0, ARG32(2) != 0), 4);
}

bool win32_update_event(uint32_t handle, bool signalled) {
    Win32Waitable *w = waitable_of(handle, WIN32_EVENT);
    if (!w) return false;
    pthread_mutex_lock(&w->lock);
    w->signalled = signalled;
    pthread_mutex_unlock(&w->lock);
    win32_waitable_release(w);
    if (signalled) win32_notify_waiters();
    return true;
}

WIN32_IMPORT(kernel32, SetEvent) { return_stdcall(cpu, win32_update_event(ARG32(0), true), 1); }
WIN32_IMPORT(kernel32, ResetEvent) { return_stdcall(cpu, win32_update_event(ARG32(0), false), 1); }

static uint64_t now_ns(clockid_t clock) {
    struct timespec time;
    clock_gettime(clock, &time);
    return (uint64_t)time.tv_sec * 1000000000u + (uint64_t)time.tv_nsec;
}

static bool available(Win32Waitable *w, pid_t tid, uint64_t now, uint64_t *wake) {
    if (w->kind == WIN32_MUTEX) return !w->owner || w->owner == tid;
    if (w->kind == WIN32_TIMER && w->due_ns) {
        if (now >= w->due_ns) {
            w->signalled = true;
            w->due_ns = w->period_ns ? now + w->period_ns : 0;
        }
        if (w->due_ns && w->due_ns < *wake) *wake = w->due_ns;
    }
    return w->signalled;
}

static void take_waitable(Win32Waitable *w, pid_t tid) {
    if (w->kind == WIN32_MUTEX) { w->owner = tid; ++w->recursion; }
    if ((w->kind == WIN32_EVENT || w->kind == WIN32_TIMER) && !w->manual_reset)
        w->signalled = false;
}

static int compare_waitables(const void *a, const void *b) {
    uintptr_t lhs = (uintptr_t)*(Win32Waitable *const *)a;
    uintptr_t rhs = (uintptr_t)*(Win32Waitable *const *)b;
    return (lhs > rhs) - (lhs < rhs);
}

uint32_t win32_wait_handles(Cpu *cpu, const uint32_t *handles, unsigned count,
                            bool all, uint32_t ms, bool alertable) {
    Win32Waitable *objects[64], *lock_order[64];
    if (!count || count > 64) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    uint32_t result = WAIT_FAILED;
    unsigned retained = 0;
    for (; retained < count; ++retained) {
        Win32WaitKind kind;
        objects[retained] = win32_handle_get_waitable(handles[retained], &kind);
        if (!objects[retained]) {
            win32_set_last_error(ERROR_INVALID_HANDLE);
            goto release;
        }
    }
    if (all) {
        memcpy(lock_order, objects, count * sizeof(objects[0]));
        qsort(lock_order, count, sizeof(lock_order[0]), compare_waitables);
        for (unsigned i = 1; i < count; ++i) {
            if (lock_order[i - 1] == lock_order[i]) {
                win32_set_last_error(ERROR_INVALID_PARAMETER);
                goto release;
            }
        }
    }
    uint64_t deadline = ms == INFINITE ? UINT64_MAX : now_ns(CLOCK_MONOTONIC) + ms * 1000000ull;
    pid_t tid = gettid();
    bool apc_pending = false;
    for (;;) {
        uint32_t seq = __atomic_load_n(&wait_sequence, __ATOMIC_ACQUIRE);
        if (alertable && current_thread) {
            pthread_mutex_lock(&current_thread->lock);
            apc_pending = current_thread->thread.first_apc != NULL;
            pthread_mutex_unlock(&current_thread->lock);
            if (apc_pending) { result = WAIT_IO_COMPLETION; break; }
        }
        bool poll_network = win32_poll_socket_events();
        uint64_t now = now_ns(CLOCK_MONOTONIC), wake = deadline;
        if (all) {
            for (unsigned i = 0; i < count; ++i) pthread_mutex_lock(&lock_order[i]->lock);
        }
        unsigned ready = 0;
        for (unsigned i = 0; i < count; ++i) {
            Win32Waitable *w = objects[i];
            if (!all) pthread_mutex_lock(&w->lock);
            if (available(w, tid, now, &wake)) {
                ++ready;
                if (!all) {
                    take_waitable(w, tid);
                    result = i;
                }
            }
            if (!all) pthread_mutex_unlock(&w->lock);
            if (!all && ready) break;
        }
        if (all) {
            if (ready == count) {
                for (unsigned i = 0; i < count; ++i) take_waitable(objects[i], tid);
                result = 0;
            }
            for (unsigned i = count; i-- > 0;) pthread_mutex_unlock(&lock_order[i]->lock);
        }
        if (result != WAIT_FAILED) break;
        if (now >= deadline) { result = WAIT_TIMEOUT; break; }
        if (poll_network && wake > now + 10000000u) wake = now + 10000000u;
        uint64_t delta = wake > now ? wake - now : 0;
        struct timespec remaining = { delta / 1000000000u, (long)(delta % 1000000000u) };
        futex_wait(&wait_sequence, seq, wake == UINT64_MAX ? NULL : &remaining);
    }
release:
    for (unsigned i = 0; i < retained; ++i) win32_waitable_release(objects[i]);
    if (result == WAIT_IO_COMPLETION) dispatch_apcs(cpu, current_thread);
    return result;
}

WIN32_IMPORT(kernel32, WaitForSingleObject) {
    uint32_t handle = ARG32(0);
    return_stdcall(cpu, win32_wait_handles(cpu, &handle, 1, false, ARG32(1), false), 2);
}

WIN32_IMPORT(kernel32, WaitForSingleObjectEx) {
    uint32_t handle = ARG32(0);
    return_stdcall(cpu, win32_wait_handles(cpu, &handle, 1, false, ARG32(1), ARG32(2) != 0), 3);
}

WIN32_IMPORT(kernel32, WaitForMultipleObjects) {
    return_stdcall(cpu, win32_wait_handles(cpu, guest_ptr(ARG32(1)), ARG32(0),
                                           ARG32(2) != 0, ARG32(3), false), 4);
}

WIN32_IMPORT(kernel32, WaitForMultipleObjectsEx) {
    return_stdcall(cpu, win32_wait_handles(cpu, guest_ptr(ARG32(1)), ARG32(0),
                                           ARG32(2) != 0, ARG32(3), ARG32(4) != 0), 5);
}

WIN32_IMPORT(kernel32, CreateWaitableTimerA) {
    Win32Waitable *timer = waitable_new(WIN32_TIMER);
    if (timer) timer->manual_reset = ARG32(1) != 0;
    return_stdcall(cpu, make_handle(timer), 3);
}

WIN32_IMPORT(kernel32, SetWaitableTimer) {
    uint32_t due = ARG32(1);
    int32_t period = (int32_t)ARG32(2);
    if (!due || period < 0 || ARG32(3)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 6);
        return;
    }
    Win32Waitable *timer = waitable_of(ARG32(0), WIN32_TIMER);
    if (!timer) { return_stdcall(cpu, 0, 6); return; }
    int64_t ticks = (int64_t)recomp_read64(due);
    uint64_t realtime = now_ns(CLOCK_REALTIME) / 100u + 116444736000000000ull;
    uint64_t relative = ticks < 0 ? 0ull - (uint64_t)ticks :
                        (uint64_t)ticks > realtime ? (uint64_t)ticks - realtime : 0;
    uint64_t now = now_ns(CLOCK_MONOTONIC);
    pthread_mutex_lock(&timer->lock);
    timer->signalled = false;
    timer->period_ns = (uint64_t)period * 1000000u;
    timer->due_ns = relative > (UINT64_MAX - now) / 100u
        ? UINT64_MAX - 1 : now + relative * 100u;
    pthread_mutex_unlock(&timer->lock);
    win32_waitable_release(timer);
    win32_notify_waiters();
    return_stdcall(cpu, 1, 6);
}

WIN32_IMPORT(kernel32, CancelWaitableTimer) {
    Win32Waitable *timer = waitable_of(ARG32(0), WIN32_TIMER);
    if (!timer) { return_stdcall(cpu, 0, 1); return; }
    pthread_mutex_lock(&timer->lock);
    timer->due_ns = 0;
    pthread_mutex_unlock(&timer->lock);
    win32_waitable_release(timer);
    win32_notify_waiters();
    return_stdcall(cpu, 1, 1);
}

static bool dispatch_apcs(Cpu *cpu, Win32Waitable *w) {
    bool ran = false;
    for (;;) {
        pthread_mutex_lock(&w->lock);
        Apc *apc = w->thread.first_apc;
        if (apc) {
            w->thread.first_apc = apc->next;
            if (!apc->next) w->thread.last_apc = NULL;
        }
        pthread_mutex_unlock(&w->lock);
        if (!apc) return ran;
        uint32_t target = apc->target, args[] = { apc->parameter };
        free(apc);
        recomp_call_guest(cpu, target, 1, args);
        ran = true;
    }
}

static uint32_t run_worker(Cpu *cpu, void *arg) {
    Win32Waitable *w = arg;
    recomp_notify_tls(cpu, 2);  // DLL_THREAD_ATTACH
    dispatch_apcs(cpu, w);
    return recomp_call_guest(cpu, w->thread.entry, 1, &w->thread.argument);
}

static uint32_t cleanup_worker(Cpu *cpu, void *unused) {
    (void)unused;
    win32_fls_cleanup(cpu);
    recomp_notify_tls(cpu, 3);  // DLL_THREAD_DETACH
    return 0;
}

static void *worker_main(void *arg) {
    Win32Waitable *w = arg;
    recomp_cpu_allow_all();
    Cpu cpu;
    bool ready = recomp_init_thread(&cpu, w->thread.stack, false) == 0;
    pthread_mutex_lock(&w->lock);
    w->thread.initialized = true;
    w->thread.failed = !ready;
    w->thread.tid = gettid();
    pthread_cond_broadcast(&w->changed);
    while (ready && w->thread.suspended)
        pthread_cond_wait(&w->changed, &w->lock);
    pthread_mutex_unlock(&w->lock);

    uint32_t exit_code = UINT32_MAX;
    if (ready) {
        current_thread = w;
        bool finished = recomp_run_thread(&cpu, run_worker, w, &exit_code);
        if (finished) recomp_run_thread(&cpu, cleanup_worker, NULL, NULL);
        current_thread = NULL;
        recomp_free_thread(&cpu);
    }
    pthread_mutex_lock(&w->lock);
    w->thread.exit_code = exit_code;
    w->signalled = true;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->lock);
    win32_notify_waiters();
    win32_waitable_release(w);
    return NULL;
}

WIN32_IMPORT(kernel32, CreateThread) {
    uint32_t entry = ARG32(2), flags = ARG32(4);
    if (!entry || (flags & ~(CREATE_SUSPENDED | STACK_SIZE_RESERVE))) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 6);
        return;
    }
    Win32Waitable *w = waitable_new(WIN32_THREAD);
    if (w) {
        w->thread.stack = ARG32(1);
        w->thread.entry = entry;
        w->thread.argument = ARG32(3);
        w->thread.suspended = (flags & CREATE_SUSPENDED) != 0;
    }
    uint32_t handle = make_handle(w);
    if (!handle) { return_stdcall(cpu, 0, 6); return; }

    pthread_attr_t attr;
    pthread_t worker;
    int status = pthread_attr_init(&attr);
    // Keep the creator alive even if the worker closes its own handle and exits.
    win32_waitable_retain(w); // creator's reference
    win32_waitable_retain(w); // worker's reference
    if (!status) {
        status = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!status) status = pthread_attr_setstacksize(&attr, 8u << 20);
        if (!status) status = pthread_create(&worker, &attr, worker_main, w);
        pthread_attr_destroy(&attr);
    }
    if (status) win32_waitable_release(w);
    else {
        pthread_mutex_lock(&w->lock);
        while (!w->thread.initialized) pthread_cond_wait(&w->changed, &w->lock);
        status = w->thread.failed ? ENOMEM : 0;
        uint32_t tid = w->thread.tid;
        pthread_mutex_unlock(&w->lock);
        if (!status && ARG32(5)) recomp_write32(ARG32(5), tid);
    }
    win32_waitable_release(w); // creator is done accessing the object
    if (status) {
        win32_close_handle(handle);
        handle = 0;
        win32_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    return_stdcall(cpu, handle, 6);
}

WIN32_IMPORT(kernel32, ResumeThread) {
    Win32Waitable *w = waitable_of(ARG32(0), WIN32_THREAD);
    if (!w) { return_stdcall(cpu, UINT32_MAX, 1); return; }
    pthread_mutex_lock(&w->lock);
    uint32_t previous = w->thread.suspended;
    if (previous) {
        --w->thread.suspended;
        pthread_cond_broadcast(&w->changed);
    }
    pthread_mutex_unlock(&w->lock);
    win32_waitable_release(w);
    return_stdcall(cpu, previous, 1);
}

WIN32_IMPORT(kernel32, ExitThread) {
    recomp_exit_thread(ARG32(0));
}

WIN32_IMPORT(kernel32, GetCurrentThread) { return_stdcall(cpu, CURRENT_THREAD, 0); }

WIN32_IMPORT(kernel32, GetExitCodeThread) {
    uint32_t out = ARG32(1);
    Win32Waitable *w = ARG32(0) == CURRENT_THREAD ? NULL : waitable_of(ARG32(0), WIN32_THREAD);
    if (!out || (!w && ARG32(0) != CURRENT_THREAD)) {
        if (w) win32_waitable_release(w);
        return_stdcall(cpu, 0, 2);
        return;
    }
    uint32_t code = 259u; // STILL_ACTIVE
    if (w) {
        pthread_mutex_lock(&w->lock);
        if (w->signalled) code = w->thread.exit_code;
        pthread_mutex_unlock(&w->lock);
        win32_waitable_release(w);
    }
    recomp_write32(out, code);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, SwitchToThread) {
    return_stdcall(cpu, sched_yield() == 0, 0);
}

WIN32_IMPORT(kernel32, QueueUserAPC) {
    Win32Waitable *w = waitable_of(ARG32(1), WIN32_THREAD);
    if (!w) { return_stdcall(cpu, 0, 3); return; }
    Apc *apc = ARG32(0) ? malloc(sizeof(*apc)) : NULL;
    uint32_t error = !ARG32(0) ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY;
    pthread_mutex_lock(&w->lock);
    if (apc && !w->signalled) {
        *apc = (Apc){ .target = ARG32(0), .parameter = ARG32(2) };
        if (w->thread.last_apc) w->thread.last_apc->next = apc;
        else w->thread.first_apc = apc;
        w->thread.last_apc = apc;
        pthread_cond_broadcast(&w->changed);
        error = 0;
        apc = NULL;
    } else if (w->signalled) error = ERROR_INVALID_HANDLE;
    pthread_mutex_unlock(&w->lock);
    free(apc);
    win32_waitable_release(w);
    if (!error) win32_notify_waiters();
    if (error) win32_set_last_error(error);
    return_stdcall(cpu, !error, 3);
}

WIN32_IMPORT(kernel32, SleepEx) {
    uint32_t ms = ARG32(0);
    Win32Waitable *w = ARG32(1) ? current_thread : NULL;
    if (!w) {
        if (ms == 0) sched_yield();
        else {
            struct timespec duration = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
            while (nanosleep(&duration, &duration) != 0 && errno == EINTR) {}
        }
        return_stdcall(cpu, 0, 2);
        return;
    }
    struct timespec deadline;
    if (ms != INFINITE) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        win32_add_ms(&deadline, ms);
    }
    pthread_mutex_lock(&w->lock);
    while (ms && !w->thread.first_apc) {
        int rc = ms == INFINITE ? pthread_cond_wait(&w->changed, &w->lock)
                                : pthread_cond_timedwait(&w->changed, &w->lock, &deadline);
        if (rc) break;
    }
    pthread_mutex_unlock(&w->lock);
    uint32_t result = dispatch_apcs(cpu, w) ? WAIT_IO_COMPLETION : 0;
    if (!result && !ms) sched_yield();
    return_stdcall(cpu, result, 2);
}

// Windows stores SRW locks and condition variables inline. The critical
// section's semaphore field is available for the same futex lock word.
// Uncontended acquisition is entirely in userspace: 0 free, 1 held,
// 2 held with possible waiters.
static int futex_wait(uint32_t *word, uint32_t expected, const struct timespec *timeout) {
    return (int)syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, timeout, NULL, 0);
}

static void futex_wake(uint32_t *word, int count) {
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
}

static void lock_word(uint32_t *word) {
    uint32_t zero = 0;
    if (__atomic_compare_exchange_n(word, &zero, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    while (__atomic_exchange_n(word, 2, __ATOMIC_ACQUIRE) != 0)
        futex_wait(word, 2, NULL);
}

static void unlock_word(uint32_t *word) {
    if (__atomic_exchange_n(word, 0, __ATOMIC_RELEASE) == 2) futex_wake(word, 1);
}

static void init_critical_section(uint32_t section, uint32_t spin) {
    memset(guest_ptr(section), 0, 24);
    recomp_write32(section + 4, UINT32_MAX); // LockCount
    recomp_write32(section + 20, spin);
}

WIN32_IMPORT(kernel32, InitializeCriticalSection) {
    init_critical_section(ARG32(0), 0);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, InitializeCriticalSectionAndSpinCount) {
    init_critical_section(ARG32(0), ARG32(1));
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, InitializeCriticalSectionEx) {
    init_critical_section(ARG32(0), ARG32(1));
    return_stdcall(cpu, 1, 3);
}

WIN32_IMPORT(kernel32, DeleteCriticalSection) {
    memset(guest_ptr(ARG32(0)), 0, 24);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, EnterCriticalSection) {
    uint32_t *section = guest_ptr(ARG32(0));
    uint32_t tid = recomp_read32(cpu->fs_base + 0x24);
    __atomic_add_fetch(&section[1], 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&section[3], __ATOMIC_RELAXED) != tid) {
        lock_word(&section[4]);
        __atomic_store_n(&section[3], tid, __ATOMIC_RELAXED);
    }
    ++section[2];
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, LeaveCriticalSection) {
    uint32_t *section = guest_ptr(ARG32(0));
    __atomic_sub_fetch(&section[1], 1, __ATOMIC_RELAXED);
    if (--section[2] == 0) {
        __atomic_store_n(&section[3], 0, __ATOMIC_RELAXED);
        unlock_word(&section[4]);
    }
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, AcquireSRWLockExclusive) {
    lock_word(guest_ptr(ARG32(0)));
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, InitializeSRWLock) {
    recomp_write32(ARG32(0), 0);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, TryAcquireSRWLockExclusive) {
    uint32_t zero = 0;
    bool acquired = __atomic_compare_exchange_n((uint32_t *)guest_ptr(ARG32(0)), &zero, 1,
                                                false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    return_stdcall(cpu, acquired, 1);
}

WIN32_IMPORT(kernel32, ReleaseSRWLockExclusive) {
    unlock_word(guest_ptr(ARG32(0)));
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, SleepConditionVariableSRW) {
    uint32_t ms = ARG32(2);
    if (ARG32(3)) {
        win32_set_last_error(ERROR_INVALID_PARAMETER); // no shared SRW locks in this image
        return_stdcall(cpu, 0, 4);
        return;
    }
    uint32_t *condition = guest_ptr(ARG32(0)), *lock = guest_ptr(ARG32(1));
    uint32_t sequence = __atomic_load_n(condition, __ATOMIC_RELAXED);
    struct timespec duration = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    unlock_word(lock);
    int result = futex_wait(condition, sequence, ms == INFINITE ? NULL : &duration);
    bool timed_out = result != 0 && errno == ETIMEDOUT;
    lock_word(lock);
    if (timed_out) win32_set_last_error(ERROR_TIMEOUT);
    return_stdcall(cpu, !timed_out, 4);
}

WIN32_IMPORT(kernel32, WakeAllConditionVariable) {
    uint32_t *condition = guest_ptr(ARG32(0));
    __atomic_add_fetch(condition, 1, __ATOMIC_RELAXED);
    futex_wake(condition, INT32_MAX);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, InitializeConditionVariable) {
    recomp_write32(ARG32(0), 0);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, WakeConditionVariable) {
    uint32_t *condition = guest_ptr(ARG32(0));
    __atomic_add_fetch(condition, 1, __ATOMIC_RELAXED);
    futex_wake(condition, 1);
    return_stdcall_void(cpu, 1);
}

WIN32_IMPORT(kernel32, SleepConditionVariableCS) {
    uint32_t *condition = guest_ptr(ARG32(0)), *section = guest_ptr(ARG32(1));
    uint32_t ms = ARG32(2), tid = recomp_read32(cpu->fs_base + 0x24);
    if (section[2] != 1 || __atomic_load_n(&section[3], __ATOMIC_RELAXED) != tid) {
        win32_set_last_error(ERROR_NOT_OWNER);
        return_stdcall(cpu, 0, 3);
        return;
    }
    uint32_t sequence = __atomic_load_n(condition, __ATOMIC_RELAXED);
    struct timespec duration = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    section[2] = 0;
    __atomic_sub_fetch(&section[1], 1, __ATOMIC_RELAXED);
    __atomic_store_n(&section[3], 0, __ATOMIC_RELAXED);
    unlock_word(&section[4]);
    int result = futex_wait(condition, sequence, ms == INFINITE ? NULL : &duration);
    bool timed_out = result != 0 && errno == ETIMEDOUT;
    __atomic_add_fetch(&section[1], 1, __ATOMIC_RELAXED);
    lock_word(&section[4]);
    __atomic_store_n(&section[3], tid, __ATOMIC_RELAXED);
    section[2] = 1;
    if (timed_out) win32_set_last_error(ERROR_TIMEOUT);
    return_stdcall(cpu, !timed_out, 3);
}
