// Synchronous ACM streams for the PCM and Microsoft ADPCM formats used by
// the original sound code. Structures on the guest side have the Win32 layout.
#include "recomp_runtime.h"
#include "win32_audio.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define MMSYSERR_INVALHANDLE    5u
#define MMSYSERR_NOMEM          7u
#define MMSYSERR_INVALFLAG     10u
#define MMSYSERR_INVALPARAM    11u
#define ACMERR_NOTPOSSIBLE    512u
#define ACMERR_BUSY           513u
#define ACMERR_UNPREPARED     514u
#define ACM_HEADER_SIZE        84u
#define ACM_DONE          0x10000u
#define ACM_PREPARED      0x20000u
#define ACM_OPEN_QUERY          1u
#define ACM_OPEN_NONREALTIME    4u
#define ACM_BLOCKALIGN          4u
#define ACM_START          0x0010u
#define ACM_END            0x0020u
enum {
    ACM_SRC = 12, ACM_SRC_LENGTH = 16, ACM_SRC_USED = 20,
    ACM_DST = 28, ACM_DST_LENGTH = 32, ACM_DST_USED = 36,
    ACM_DRIVER_HANDLE = 44, // dwReservedDriver[0], after dwDstUser
};

typedef struct AcmStream {
    struct AcmStream *next;
    uint32_t handle, prepared;
    WaveFormat src, dst;
    uint16_t samples, coefficients;
    int16_t coef[32][2];
    int16_t *decoded;
} AcmStream;

static pthread_mutex_t acm_lock = PTHREAD_MUTEX_INITIALIZER;
static AcmStream *streams;
static uint32_t next_handle = 0x52000000u;

// Caller holds acm_lock.
static AcmStream **stream_slot(uint32_t handle) {
    AcmStream **slot = &streams;
    while (*slot && (*slot)->handle != handle) slot = &(*slot)->next;
    return slot;
}

static bool read_adpcm(AcmStream *stream, uint32_t address) {
    WaveFormat f = stream->src;
    if (f.tag != 2 || f.bits != 4 || (f.channels != 1 && f.channels != 2) ||
        f.alignment < 7 * f.channels || recomp_read16(address + 16) < 4)
        return false;
    unsigned samples = recomp_read16(address + 18);
    unsigned count = recomp_read16(address + 20);
    if (samples < 2 || samples > 2u + 2u * (f.alignment - 7u * f.channels) / f.channels ||
        !count || count > 32 || recomp_read16(address + 16) < 4u + 4u * count)
        return false;
    stream->samples = samples;
    stream->coefficients = count;
    for (unsigned i = 0; i < count; ++i) {
        stream->coef[i][0] = recomp_read16(address + 22 + 4 * i);
        stream->coef[i][1] = recomp_read16(address + 24 + 4 * i);
    }
    return true;
}

WIN32_IMPORT(msacm32, acmGetVersion) {
    return_stdcall(cpu, 0x04000000u, 0);
}

WIN32_IMPORT(msacm32, acmStreamOpen) {
    uint32_t out = ARG32(0), src = ARG32(2), dst = ARG32(3), flags = ARG32(7);
    uint32_t error = MMSYSERR_INVALPARAM;
    if (out) recomp_write32(out, 0);
    if (!src || !dst || (!out && !(flags & ACM_OPEN_QUERY)) || ARG32(1) || ARG32(4))
        goto done;
    if (flags & ~(ACM_OPEN_QUERY | ACM_OPEN_NONREALTIME)) {
        error = MMSYSERR_INVALFLAG;
        goto done;
    }
    AcmStream format = { .src = read_wave_format(src), .dst = read_wave_format(dst) };
    error = ACMERR_NOTPOSSIBLE;
    if (!is_pcm(format.dst) || format.src.channels != format.dst.channels ||
        (format.src.rate != format.dst.rate && format.src.rate != 2 * format.dst.rate) ||
        (!is_pcm(format.src) && !read_adpcm(&format, src)))
        goto done;
    error = 0;
    if (flags & ACM_OPEN_QUERY) goto done;

    AcmStream *stream = malloc(sizeof(*stream));
    if (!stream) { error = MMSYSERR_NOMEM; goto done; }
    *stream = format;
    if (format.samples) {
        stream->decoded = malloc(format.samples * format.src.channels * sizeof(int16_t));
        if (!stream->decoded) { free(stream); error = MMSYSERR_NOMEM; goto done; }
    }
    pthread_mutex_lock(&acm_lock);
    do {
        if (++next_handle == 0x53000000u) next_handle = 0x52000001u;
    } while (*stream_slot(next_handle));
    stream->handle = next_handle;
    stream->next = streams;
    streams = stream;
    recomp_write32(out, stream->handle);
    pthread_mutex_unlock(&acm_lock);
done:
    return_stdcall(cpu, error, 8);
}

WIN32_IMPORT(msacm32, acmStreamClose) {
    uint32_t result = MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&acm_lock);
    AcmStream **slot = stream_slot(ARG32(0));
    AcmStream *stream = *slot;
    if (ARG32(1)) result = MMSYSERR_INVALFLAG;
    else if (stream && stream->prepared) result = ACMERR_BUSY;
    else if (stream) {
        *slot = stream->next;
        free(stream->decoded);
        free(stream);
        result = 0;
    }
    pthread_mutex_unlock(&acm_lock);
    return_stdcall(cpu, result, 2);
}

static void prepare_header(Cpu *cpu, bool prepare) {
    uint32_t header = ARG32(1);
    uint32_t result = MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&acm_lock);
    AcmStream *stream = *stream_slot(ARG32(0));
    if (ARG32(2)) result = MMSYSERR_INVALFLAG;
    else if (stream) {
        result = MMSYSERR_INVALPARAM;
        if (header && recomp_read32(header) == ACM_HEADER_SIZE) {
            uint32_t status = recomp_read32(header + 4);
            bool prepared = (status & ACM_PREPARED) != 0;
            if (prepared && recomp_read32(header + ACM_DRIVER_HANDLE) != stream->handle) {
                result = ACMERR_UNPREPARED;
            } else if (!prepare || (recomp_read32(header + ACM_SRC) && recomp_read32(header + ACM_DST))) {
                if (prepare && !prepared) ++stream->prepared;
                if (!prepare && prepared) --stream->prepared;
                recomp_write32(header + 4, prepare ? status | ACM_PREPARED : status & ~ACM_PREPARED);
                recomp_write32(header + ACM_DRIVER_HANDLE, prepare ? stream->handle : 0);
                result = 0;
            }
        }
    }
    pthread_mutex_unlock(&acm_lock);
    return_stdcall(cpu, result, 3);
}

WIN32_IMPORT(msacm32, acmStreamPrepareHeader) { prepare_header(cpu, true); }
WIN32_IMPORT(msacm32, acmStreamUnprepareHeader) { prepare_header(cpu, false); }

typedef struct { int coef1, coef2, delta, last, previous; } AdpcmChannel;

static int clamp_sample(int64_t sample) {
    if (sample > INT16_MAX) return INT16_MAX;
    if (sample < INT16_MIN) return INT16_MIN;
    return (int)sample;
}

static int16_t decode_nibble(AdpcmChannel *c, unsigned nibble) {
    static const unsigned adapt[] = {230, 230, 230, 230, 307, 409, 512, 614,
                                     768, 614, 512, 409, 307, 230, 230, 230};
    const int code = nibble < 8 ? (int)nibble : (int)nibble - 16;
    int64_t estimate = ((int64_t)c->last * c->coef1 + (int64_t)c->previous * c->coef2) / 256;
    c->previous = c->last;
    c->last = clamp_sample(estimate + (int64_t)c->delta * code);
    int64_t delta = (int64_t)c->delta * adapt[nibble] / 256;
    c->delta = delta < 16 ? 16 : delta > INT_MAX ? INT_MAX : (int)delta;
    return c->last;
}

static int16_t sample16(const uint8_t *p) {
    return (int16_t)(p[0] | (p[1] << 8));
}

static bool decode_block(AcmStream *stream, const uint8_t *block, unsigned frames) {
    unsigned channels = stream->src.channels;
    AdpcmChannel state[2];
    int16_t *pcm = stream->decoded;
    for (unsigned i = 0; i < channels; ++i) {
        unsigned predictor = block[i];
        if (predictor >= stream->coefficients) return false;
        const uint8_t *p = block + channels + 2 * i;
        int delta = p[0] | (p[1] << 8);
        state[i] = (AdpcmChannel){ stream->coef[predictor][0], stream->coef[predictor][1],
                                   delta < 16 ? 16 : delta,
                                   sample16(p + 2 * channels), sample16(p + 4 * channels) };
        pcm[i] = state[i].previous;
        pcm[i + channels] = state[i].last;
    }
    block += 7 * channels;
    for (unsigned i = 2; i < frames; ++i) {
        if (channels == 2) {
            unsigned packed = block[i - 2];
            pcm[2 * i] = decode_nibble(&state[0], packed >> 4);
            pcm[2 * i + 1] = decode_nibble(&state[1], packed & 15);
        } else {
            unsigned packed = block[(i - 2) / 2];
            pcm[i] = decode_nibble(&state[0], i & 1 ? packed & 15 : packed >> 4);
        }
    }
    return true;
}

static int source_sample(const uint8_t *src, uint32_t index, unsigned bits) {
    return bits == 16 ? sample16(src + 2u * index) : ((int)src[index] - 128) * 256;
}

static void pcm_frames(const uint8_t *src, unsigned bits, uint8_t *dst,
                       WaveFormat format, unsigned frames, unsigned step) {
    if (step == 1 && bits == format.bits) {
        memmove(dst, src, (size_t)frames * format.alignment);
        return;
    }
    for (unsigned frame = 0; frame < frames; ++frame) {
        for (unsigned ch = 0; ch < format.channels; ++ch) {
            uint32_t index = step * frame * format.channels + ch;
            int value = source_sample(src, index, bits);
            if (step == 2) {
                value = (value + source_sample(src, index + format.channels, bits)) / 2;
            }
            if (format.bits == 16) {
                *dst++ = (uint8_t)value;
                *dst++ = (uint16_t)value >> 8;
            } else {
                *dst++ = (uint8_t)((value + 32768) >> 8);
            }
        }
    }
}

static uint32_t convert(AcmStream *s, uint32_t header, uint32_t flags) {
    uint32_t src_addr = recomp_read32(header + ACM_SRC), src_size = recomp_read32(header + ACM_SRC_LENGTH);
    uint32_t dst_addr = recomp_read32(header + ACM_DST), dst_size = recomp_read32(header + ACM_DST_LENGTH);
    uint32_t used_src = 0, used_dst = 0, error = 0;
    uint32_t step = s->src.rate / s->dst.rate;
    if ((!src_addr && src_size) || (!dst_addr && dst_size)) return MMSYSERR_INVALPARAM;
    const uint8_t *src = guest_ptr(src_addr);
    uint8_t *dst = guest_ptr(dst_addr);
    if (!s->samples) {
        unsigned frames = src_size / s->src.alignment / step;
        if (frames > dst_size / s->dst.alignment) frames = dst_size / s->dst.alignment;
        if (frames) pcm_frames(src, s->src.bits, dst, s->dst, frames, step);
        used_src = frames * s->src.alignment * step;
        used_dst = frames * s->dst.alignment;
    } else {
        while (used_src < src_size) {
            unsigned bytes = src_size - used_src;
            if (bytes > s->src.alignment) bytes = s->src.alignment;
            if (bytes < s->src.alignment && (flags & ACM_BLOCKALIGN)) break;
            if (bytes < 7u * s->src.channels) { error = ACMERR_NOTPOSSIBLE; break; }
            unsigned frames = 2u + 2u * (bytes - 7u * s->src.channels) / s->src.channels;
            if (frames > s->samples) frames = s->samples;
            unsigned output = frames / step;
            if (output > (dst_size - used_dst) / s->dst.alignment) break;
            if (!decode_block(s, src + used_src, frames)) { error = ACMERR_NOTPOSSIBLE; break; }
            pcm_frames((const uint8_t *)s->decoded, 16, dst + used_dst, s->dst, output, step);
            used_src += bytes;
            used_dst += output * s->dst.alignment;
        }
    }
    recomp_write32(header + ACM_SRC_USED, used_src);
    recomp_write32(header + ACM_DST_USED, used_dst);
    recomp_write32(header + 4, ACM_PREPARED | (error ? 0 : ACM_DONE));
    return error;
}

WIN32_IMPORT(msacm32, acmStreamConvert) {
    uint32_t header = ARG32(1), flags = ARG32(2);
    uint32_t result = MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&acm_lock);
    AcmStream *stream = *stream_slot(ARG32(0));
    if (flags & ~(ACM_BLOCKALIGN | ACM_START | ACM_END)) result = MMSYSERR_INVALFLAG;
    else if (stream) {
        if (!header || recomp_read32(header) != ACM_HEADER_SIZE) result = MMSYSERR_INVALPARAM;
        else if (!(recomp_read32(header + 4) & ACM_PREPARED) ||
                  recomp_read32(header + ACM_DRIVER_HANDLE) != stream->handle) result = ACMERR_UNPREPARED;
        else result = convert(stream, header, flags);
    }
    pthread_mutex_unlock(&acm_lock);
    return_stdcall(cpu, result, 3);
}
