#ifndef RECOMP_WIN32_AUDIO_H
#define RECOMP_WIN32_AUDIO_H

#include "win32_abi.h"

typedef struct {
    uint16_t tag, channels;
    uint32_t rate, bytes_per_second;
    uint16_t alignment, bits;
} WaveFormat;

static inline WaveFormat read_wave_format(uint32_t address) {
    return (WaveFormat){
        recomp_read16(address), recomp_read16(address + 2),
        recomp_read32(address + 4), recomp_read32(address + 8),
        recomp_read16(address + 12), recomp_read16(address + 14)
    };
}

static inline bool is_pcm(WaveFormat f) {
    return f.tag == 1 && (f.channels == 1 || f.channels == 2) &&
           (f.bits == 8 || f.bits == 16) && f.alignment == f.channels * (f.bits / 8) &&
           f.rate >= 100 && f.rate <= 200000 && f.bytes_per_second == f.rate * f.alignment;
}

void win32_shutdown_sound(void);

#endif
