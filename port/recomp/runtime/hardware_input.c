#include "hardware_input.h"

#include <pthread.h>
#include <string.h>

typedef struct {
    RecompInputEvent events[RECOMP_INPUT_BUFFER_SIZE];
    unsigned first, count;
} InputQueue;

static pthread_mutex_t input_lock = PTHREAD_MUTEX_INITIALIZER;
static InputQueue key_queue;
static uint8_t keys[256], delivered_keys[256];
static uint32_t sequence;

static void enqueue(InputQueue *queue, uint32_t offset, uint32_t value, uint32_t time_ms) {
    unsigned slot = (queue->first + queue->count) % RECOMP_INPUT_BUFFER_SIZE;
    queue->events[slot] = (RecompInputEvent){offset, value, time_ms, sequence++};
    ++queue->count;
}

// Discard stale history on overflow or focus loss, but synchronize the
// guest with the held state so a dropped key-up can never stick.
static void sync_keys(uint32_t time_ms) {
    key_queue.first = key_queue.count = 0;
    for (unsigned i = 1; i < sizeof(keys); ++i)
        if (keys[i] != delivered_keys[i]) enqueue(&key_queue, i, keys[i], time_ms);
}

void recomp_hardware_key(unsigned dik, bool down, uint32_t time_ms) {
    if (!dik || dik >= sizeof(keys)) return;
    pthread_mutex_lock(&input_lock);
    uint8_t value = down ? 0x80 : 0;
    if (keys[dik] != value) {
        keys[dik] = value;
        if (key_queue.count == RECOMP_INPUT_BUFFER_SIZE) sync_keys(time_ms);
        else enqueue(&key_queue, dik, value, time_ms);
    }
    pthread_mutex_unlock(&input_lock);
}

void recomp_hardware_reset(void) {
    pthread_mutex_lock(&input_lock);
    memset(keys, 0, sizeof(keys));
    sync_keys(0);
    pthread_mutex_unlock(&input_lock);
}

unsigned recomp_hardware_read(unsigned kind, unsigned count, bool peek, RecompInputEvent *result) {
    if (kind != RECOMP_INPUT_KEYBOARD) return 0;
    pthread_mutex_lock(&input_lock);
    InputQueue *queue = &key_queue;
    if (count > queue->count) count = queue->count;
    for (unsigned i = 0; i < count; ++i) {
        RecompInputEvent event = queue->events[(queue->first + i) % RECOMP_INPUT_BUFFER_SIZE];
        if (result) result[i] = event;
        if (!peek && result) delivered_keys[event.offset] = (uint8_t)event.value;
    }
    if (!peek) {
        queue->first = (queue->first + count) % RECOMP_INPUT_BUFFER_SIZE;
        queue->count -= count;
    }
    pthread_mutex_unlock(&input_lock);
    return count;
}

void recomp_hardware_keyboard_state(uint8_t state[256]) {
    pthread_mutex_lock(&input_lock);
    memcpy(state, keys, sizeof(keys));
    pthread_mutex_unlock(&input_lock);
}
