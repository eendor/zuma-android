#ifndef RECOMP_HARDWARE_INPUT_H
#define RECOMP_HARDWARE_INPUT_H

#include <stdbool.h>
#include <stdint.h>

enum { RECOMP_INPUT_MOUSE = 1, RECOMP_INPUT_KEYBOARD = 2 };
enum { RECOMP_INPUT_BUFFER_SIZE = 512 };

typedef struct {
    uint32_t offset, value, time_ms, sequence;
} RecompInputEvent;

// Android UI thread. Nothing here calls guest code or writes guest memory.
void recomp_hardware_key(unsigned dik, bool down, uint32_t time_ms);
void recomp_hardware_reset(void);

// Guest DirectInput polling. A NULL result drains (or counts with peek) events.
unsigned recomp_hardware_read(unsigned kind, unsigned count, bool peek, RecompInputEvent *result);
void recomp_hardware_keyboard_state(uint8_t keys[256]);

#endif
