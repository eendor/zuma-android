// The BASS 2.2 functions the game loads from bass.dll, mixed into AAudio.
// Music modules (MO3) are rendered by libopenmpt, samples are decoded once by
// stb_vorbis or the WAV reader below.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <libopenmpt/libopenmpt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "bass", __VA_ARGS__)

int win32_translate_path(const char *guest, char *out, size_t out_size);

#define RATE          44100
#define MAX_SAMPLES   256
#define MAX_CHANNELS  64
#define MAX_MUSIC     16
#define SAMPLE_BASE   0x1000u
#define CHANNEL_BASE  0x2000u
#define MUSIC_BASE    0x3000u

typedef struct {
    int16_t *data;
    uint32_t frames, channels, rate, max, flags;
    int volume, pan;
} Sample;

typedef struct {
    bool playing, paused;
    int freq, volume, pan;               // volume 0..100, pan -100..100
    float slide_volume, slide_step;      // per output frame
    float slide_freq, freq_step;
    uint32_t slide_left;
    bool stop_after_slide;
} Voice;

typedef struct {
    Voice voice;
    uint32_t sample;                     // index + 1, 0 = free
    double position;
    uint32_t age;
} Channel;

typedef struct {
    Voice voice;
    openmpt_module *module;
} Music;

static Sample g_samples[MAX_SAMPLES];
static Channel g_channels[MAX_CHANNELS];
static Music g_music[MAX_MUSIC];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AAudioStream *g_stream;
static int g_master = 100, g_music_volume = 100, g_sample_volume = 100;
static uint32_t g_clock;
static uint32_t g_config[64];

// ---------------------------------------------------------------------------
// Mixing
// ---------------------------------------------------------------------------
static void slide(Voice *v, uint32_t frames) {
    if (!v->slide_left) return;
    uint32_t n = frames < v->slide_left ? frames : v->slide_left;
    v->slide_volume += v->slide_step * (float)n;
    v->slide_freq += v->freq_step * (float)n;
    v->volume = (int)(v->slide_volume + 0.5f);
    v->freq = (int)v->slide_freq;
    v->slide_left -= n;
    if (!v->slide_left && v->stop_after_slide) v->playing = false;
}

static void gains(const Voice *v, int group, float *left, float *right) {
    float g = (float)v->volume * (float)group * (float)g_master / 1000000.0f;
    *left = v->pan > 0 ? g * (float)(100 - v->pan) / 100.0f : g;
    *right = v->pan < 0 ? g * (float)(100 + v->pan) / 100.0f : g;
}

static void mix_channel(Channel *c, float *out, int frames) {
    const Sample *s = &g_samples[c->sample - 1];
    float left, right;
    gains(&c->voice, g_sample_volume, &left, &right);
    double step = (double)(c->voice.freq > 0 ? c->voice.freq : (int)s->rate) / RATE;
    for (int i = 0; i < frames; ++i) {
        uint32_t at = (uint32_t)c->position;
        if (at >= s->frames) {
            if (!(s->flags & 4u)) { c->voice.playing = false; return; }  // BASS_SAMPLE_LOOP
            c->position -= s->frames;
            at = (uint32_t)c->position;
            if (at >= s->frames) return;
        }
        uint32_t next = at + 1 < s->frames ? at + 1 : at;
        float t = (float)(c->position - at);
        const int16_t *a = s->data + at * s->channels, *b = s->data + next * s->channels;
        uint32_t r = s->channels - 1;
        out[2 * i] += (a[0] + (b[0] - a[0]) * t) / 32768.0f * left;
        out[2 * i + 1] += (a[r] + (b[r] - a[r]) * t) / 32768.0f * right;
        c->position += step;
    }
}

static aaudio_data_callback_result_t render(AAudioStream *stream, void *user,
                                            void *audio, int32_t frames) {
    (void)stream;
    (void)user;
    float *out = audio;
    memset(out, 0, (size_t)frames * 2 * sizeof(float));
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CHANNELS; ++i) {
        Channel *c = &g_channels[i];
        if (!c->sample || !c->voice.playing || c->voice.paused) continue;
        mix_channel(c, out, frames);
        slide(&c->voice, frames);
    }
    for (int i = 0; i < MAX_MUSIC; ++i) {
        Music *m = &g_music[i];
        if (!m->module || !m->voice.playing || m->voice.paused) continue;
        float left, right, buffer[512 * 2];
        for (int done = 0; done < frames;) {
            int n = frames - done > 512 ? 512 : frames - done;
            size_t got = openmpt_module_read_interleaved_float_stereo(m->module, RATE, n, buffer);
            gains(&m->voice, g_music_volume, &left, &right);
            for (size_t k = 0; k < got; ++k) {
                out[2 * (done + k)] += buffer[2 * k] * left;
                out[2 * (done + k) + 1] += buffer[2 * k + 1] * right;
            }
            slide(&m->voice, n);
            if (got < (size_t)n) { m->voice.playing = false; break; }
            done += n;
        }
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < frames * 2; ++i)
        out[i] = out[i] > 1.0f ? 1.0f : out[i] < -1.0f ? -1.0f : out[i];
    static bool reported;
    if (!reported) for (int i=0; i<frames*2; ++i) {
        if (out[i] > .0001f || out[i] < -.0001f) { reported=true; LOG("first non-silent mix"); break; }
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void open_stream(void) {
    AAudioStreamBuilder *builder;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return;
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, RATE);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(builder, render, NULL);
    if (AAudioStreamBuilder_openStream(builder, &g_stream) == AAUDIO_OK)
        AAudioStream_requestStart(g_stream);
    else
        LOG("could not open an audio stream");
    AAudioStreamBuilder_delete(builder);
}

void bass_set_active(bool active) {
    if (!g_stream) return;
    if (active) {
        // A route change while backgrounded disconnects the stream.
        if (AAudioStream_getState(g_stream) == AAUDIO_STREAM_STATE_DISCONNECTED) {
            AAudioStream_close(g_stream);
            open_stream();
        } else {
            AAudioStream_requestStart(g_stream);
        }
    } else {
        AAudioStream_requestPause(g_stream);
    }
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------
// BASS takes either a file name or (mem != 0) a block of guest memory.
static uint8_t *load(uint32_t mem, uint32_t file, uint32_t offset, uint32_t length,
                     size_t *size) {
    if (mem) {
        uint8_t *data = malloc(length ? length : 1);
        memcpy(data, guest_ptr(file + offset), length);
        *size = length;
        return data;
    }
    char path[1024];
    if (!file || !win32_translate_path(guest_ptr(file), path, sizeof(path))) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    long count = end - (long)offset;
    if (length && (long)length < count) count = length;
    uint8_t *data = count > 0 ? malloc((size_t)count) : NULL;
    if (data) {
        fseek(f, offset, SEEK_SET);
        *size = fread(data, 1, (size_t)count, f);
    }
    fclose(f);
    return data;
}

static bool decode_wav(const uint8_t *data, size_t size, Sample *s) {
    if (size < 44 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) return false;
    uint32_t bits = 0;
    for (size_t at = 12; at + 8 <= size;) {
        uint32_t length;
        memcpy(&length, data + at + 4, 4);
        const uint8_t *chunk = data + at + 8;
        if (length > size - at - 8) length = (uint32_t)(size - at - 8);
        if (!memcmp(data + at, "fmt ", 4) && length >= 16) {
            s->channels = chunk[2];
            memcpy(&s->rate, chunk + 4, 4);
            bits = chunk[14];
        } else if (!memcmp(data + at, "data", 4) && s->channels) {
            uint32_t count = length / (bits == 16 ? 2 : 1);
            s->data = malloc(count * 2u + 2u);
            if (bits == 16) memcpy(s->data, chunk, count * 2u);
            else for (uint32_t i = 0; i < count; ++i) s->data[i] = (int16_t)((chunk[i] - 128) << 8);
            s->frames = count / s->channels;
            return true;
        }
        at += 8 + length + (length & 1);
    }
    return false;
}

// ---------------------------------------------------------------------------
// Handles
// ---------------------------------------------------------------------------
static Sample *sample_of(uint32_t h) {
    uint32_t i = h - SAMPLE_BASE;
    return i < MAX_SAMPLES && g_samples[i].data ? &g_samples[i] : NULL;
}

static Voice *voice_of(uint32_t h) {
    uint32_t i = h - CHANNEL_BASE;
    if (i < MAX_CHANNELS) return g_channels[i].sample ? &g_channels[i].voice : NULL;
    i = h - MUSIC_BASE;
    if (i < MAX_MUSIC) return g_music[i].module ? &g_music[i].voice : NULL;
    return NULL;
}

#define BASS(name) WIN32_IMPORT(bass, BASS_##name)
#define OK(value, argc) do { return_stdcall(cpu, (value), (argc)); } while (0)
#define LOCKED(...) do { pthread_mutex_lock(&g_lock); __VA_ARGS__; pthread_mutex_unlock(&g_lock); } while (0)

#ifdef ZUMA_REVENGE
#define BASS24 1
BASS(GetVersion) { OK(0x02040301u, 0); }
#else
#define BASS24 0
BASS(GetVersion) { OK(0x00020002u, 0); }
#endif
BASS(ErrorGetCode) { OK(0, 0); }
BASS(Init) {
    if (!g_stream) open_stream();
    OK(1, 5);
}
BASS(Free) { OK(1, 0); }
BASS(Start) { bass_set_active(true); OK(1, 0); }
BASS(Stop) { bass_set_active(false); OK(1, 0); }
BASS(SetConfig) { if (ARG32(0) < 64) g_config[ARG32(0)] = ARG32(1); OK(1, 2); }
BASS(GetConfig) { OK(ARG32(0) < 64 ? g_config[ARG32(0)] : 0, 1); }
BASS(SetVolume) {
    int v = BASS24 ? (int)(100.f * argf32(cpu,0)) : (int)ARG32(0);
    g_master = v < 0 ? 0 : v > 100 ? 100 : v;
    OK(1, 1);
}
BASS(GetVolume) { OK((uint32_t)g_master, 0); }
BASS(SetGlobalVolumes) {
    if ((int)ARG32(0) >= 0) g_music_volume = (int)ARG32(0);
    if ((int)ARG32(1) >= 0) g_sample_volume = (int)ARG32(1);
    OK(1, 3);
}
BASS(GetInfo) {
    uint32_t at = ARG32(0);
    uint32_t size = recomp_read32(at);
    if (size >= 8 && size <= 128) memset(guest_ptr(at + 4), 0, size - 4);
    OK(1, 1);
}
BASS(PluginLoad) { OK(0, 1+BASS24); }

BASS(SampleLoad) {
    static int samples;
    if (++samples <= 3) LOG("sample load memory %u size %u",ARG32(0),ARG32(3+BASS24));
    size_t size = 0;
    uint8_t *data = load(ARG32(0), ARG32(1), ARG32(2), ARG32(3+BASS24), &size);
    Sample s = { .max = ARG32(4+BASS24), .flags = ARG32(5+BASS24), .volume = 100 };
    uint32_t handle = 0;
    if (data) {
        if (!decode_wav(data, size, &s)) {
            int channels = 0, rate = 0;
            short *pcm = NULL;
            int frames = stb_vorbis_decode_memory(data, (int)size, &channels, &rate, &pcm);
            if (frames > 0) {
                s.data = pcm;
                s.frames = (uint32_t)frames;
                s.channels = (uint32_t)channels;
                s.rate = (uint32_t)rate;
            }
        }
        free(data);
    }
    if (s.data) {
        LOCKED(
            for (int i = 0; i < MAX_SAMPLES; ++i)
                if (!g_samples[i].data) { g_samples[i] = s; handle = SAMPLE_BASE + i; break; });
        if (!handle) free(s.data);
    }
    OK(handle, 6+BASS24);
}

BASS(SampleFree) {
    uint32_t h = ARG32(0);
    LOCKED(
        Sample *s = sample_of(h);
        if (s) {
            for (int i = 0; i < MAX_CHANNELS; ++i)
                if (g_channels[i].sample == h - SAMPLE_BASE + 1) g_channels[i].sample = 0;
            free(s->data);
            memset(s, 0, sizeof(*s));
        });
    OK(1, 1);
}

// Reuses a finished channel, else the sample's or the pool's oldest one.
BASS(SampleGetChannel) {
    uint32_t h = ARG32(0), only_new = ARG32(1), handle = 0;
    LOCKED(
        Sample *s = sample_of(h);
        if (s) {
            uint32_t id = h - SAMPLE_BASE + 1, playing = 0;
            int pick = -1, oldest = -1;
            for (int i = 0; i < MAX_CHANNELS; ++i) {
                Channel *c = &g_channels[i];
                if (c->sample == id && c->voice.playing) {
                    ++playing;
                    if (oldest < 0 || c->age < g_channels[oldest].age) oldest = i;
                } else if (pick < 0 && (!c->sample || !c->voice.playing)) {
                    pick = i;
                }
            }
            if ((s->max && playing >= s->max) || pick < 0) pick = only_new ? -1 : oldest;
            if (pick >= 0) {
                g_channels[pick] = (Channel){
                    .voice = { .freq = (int)s->rate, .volume = s->volume, .pan = s->pan },
                    .sample = id, .age = ++g_clock };
                handle = CHANNEL_BASE + pick;
            }
        });
    OK(handle, 2);
}

BASS(SampleGetInfo) {
    uint32_t at = ARG32(1);
    int found = 0;
    LOCKED(
        Sample *s = sample_of(ARG32(0));
        if (s) {
            recomp_write32(at + 0, s->rate);
            if (BASS24) {
                float values[] = {s->volume/100.f, s->pan/100.f};
                memcpy(guest_ptr(at+4),values,sizeof(values));
                recomp_write32(at+28,s->channels);
            } else {
                recomp_write32(at + 4, (uint32_t)s->volume);
                recomp_write32(at + 8, (uint32_t)s->pan);
            }
            recomp_write32(at + 12, s->flags);
            recomp_write32(at + 16, s->frames * s->channels * 2u);
            recomp_write32(at + 20, s->max);
            found = 1;
        });
    OK(found, 2);
}

BASS(SampleSetInfo) {
    uint32_t at = ARG32(1);
    LOCKED(
        Sample *s = sample_of(ARG32(0));
        if (s) {
            s->rate = recomp_read32(at);
            if (BASS24) {
                float values[2]; memcpy(values,guest_ptr(at+4),sizeof(values));
                s->volume = (int)(100*values[0]); s->pan = (int)(100*values[1]);
            } else {
                s->volume = (int)recomp_read32(at + 4);
                s->pan = (int)recomp_read32(at + 8);
            }
            s->flags = recomp_read32(at + 12);
            s->max = recomp_read32(at + 20);
        });
    OK(1, 2);
}

BASS(SampleStop) {
    uint32_t id = ARG32(0) - SAMPLE_BASE + 1;
    LOCKED(
        for (int i = 0; i < MAX_CHANNELS; ++i)
            if (g_channels[i].sample == id) g_channels[i].voice.playing = false);
    OK(1, 1);
}

BASS(MusicLoad) {
    LOG("module load memory %u size %u",ARG32(0),ARG32(3+BASS24));
    size_t size = 0;
    uint8_t *data = load(ARG32(0), ARG32(1), ARG32(2), ARG32(3+BASS24), &size);
    uint32_t flags = ARG32(4+BASS24), handle = 0;
    if (data) {
        openmpt_module *module = openmpt_module_create_from_memory2(
            data, size, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        free(data);
        if (module) {
            openmpt_module_set_repeat_count(module, (flags & 4u) ? -1 : 0);
            LOCKED(
                for (int i = 0; i < MAX_MUSIC; ++i)
                    if (!g_music[i].module) {
                        g_music[i] = (Music){
                            .voice = { .freq = RATE, .volume = 100 }, .module = module };
                        handle = MUSIC_BASE + i;
                        break;
                    });
            if (!handle) openmpt_module_destroy(module);
        } else {
            LOG("could not load a music module");
        }
    }
    OK(handle, 6+BASS24);
}

BASS(MusicFree) {
    uint32_t i = ARG32(0) - MUSIC_BASE;
    LOCKED(
        if (i < MAX_MUSIC && g_music[i].module) {
            openmpt_module_destroy(g_music[i].module);
            memset(&g_music[i], 0, sizeof(g_music[i]));
        });
    OK(1, 1);
}

BASS(MusicGetAttribute) { OK(50, 2); }
BASS(MusicSetAttribute) { OK(0, 3); }
BASS(MusicGetOrders) {
    uint32_t i = ARG32(0) - MUSIC_BASE, orders = 0;
    LOCKED(if (i < MAX_MUSIC && g_music[i].module)
               orders = (uint32_t)openmpt_module_get_num_orders(g_music[i].module));
    OK(orders, 1);
}
BASS(MusicGetOrderPosition) {
    uint32_t i = ARG32(0) - MUSIC_BASE, position = 0;
    LOCKED(if (i < MAX_MUSIC && g_music[i].module)
               position = (uint32_t)openmpt_module_get_current_order(g_music[i].module) |
                          (uint32_t)openmpt_module_get_current_row(g_music[i].module) << 16);
    OK(position, 1);
}

// The game ships no streamed audio.
BASS(StreamCreateFile) { LOG("stream load memory %u",ARG32(0)); OK(0, 5+2*BASS24); }
BASS(StreamFree) { OK(1, 1); }

BASS(ChannelPlay) {
    uint32_t h = ARG32(0), restart = ARG32(1);
    static int plays;
    if (++plays <= 5) LOG("play channel %#x master %d",h,g_master);
    int found = 0;
    LOCKED(
        Voice *v = voice_of(h);
        if (v) {
            if (restart) {
                if (h - CHANNEL_BASE < MAX_CHANNELS) g_channels[h - CHANNEL_BASE].position = 0;
                else openmpt_module_set_position_seconds(g_music[h - MUSIC_BASE].module, 0);
            }
            v->playing = true;
            v->paused = false;
            v->stop_after_slide = false;
            found = 1;
        });
    OK(found, 2);
}

BASS(ChannelStop) {
    LOCKED(Voice *v = voice_of(ARG32(0)); if (v) v->playing = false);
    OK(1, 1);
}
BASS(ChannelPause) {
    LOCKED(Voice *v = voice_of(ARG32(0)); if (v) v->paused = true);
    OK(1, 1);
}
BASS(ChannelIsActive) {
    uint32_t state = 0;
    LOCKED(Voice *v = voice_of(ARG32(0));
           if (v && v->playing) state = v->paused ? 3 : 1);
    OK(state, 1);
}
BASS(ChannelIsSliding) {
    uint32_t sliding = 0;
    LOCKED(Voice *v = voice_of(ARG32(0)); if (v && v->slide_left) sliding = 1);
    OK(sliding, 1+BASS24);
}

static void set_attributes(Voice *v, int freq, int volume, int pan) {
    if (freq > 0) v->freq = freq;
    if (volume >= 0) v->volume = volume > 100 ? 100 : volume;
    if (pan >= -100 && pan <= 100) v->pan = pan;
}

#ifdef ZUMA_REVENGE
static int attribute24(Cpu *cpu, bool read) {
    uint32_t attr = ARG32(1);
    if (attr < 1 || attr > 3) return 0;
    int ok = 0;
    LOCKED(
        Voice *v = voice_of(ARG32(0));
        if (v) {
            if (read) {
                float x = attr == 1 ? v->freq : (attr == 2 ? v->volume : v->pan) / 100.f;
                memcpy(guest_ptr(ARG32(2)), &x, 4);
            } else {
                float x = argf32(cpu, 2);
                if (attr == 1) v->freq = (int)x;
                if (attr == 2) v->volume = (int)(x * 100.f);
                if (attr == 3) v->pan = (int)(x * 100.f);
            }
            ok = 1;
        });
    return ok;
}
BASS(ChannelSetAttribute) { OK(attribute24(cpu, false), 3); }
BASS(ChannelGetAttribute) { OK(attribute24(cpu, true), 3); }
BASS(ChannelSlideAttribute) { OK(attribute24(cpu, false), 4); }
BASS(ChannelFlags) {
    uint32_t index = ARG32(0) - CHANNEL_BASE, flags = ~0u;
    LOCKED(if (index < MAX_CHANNELS && g_channels[index].sample) {
        Sample *s = &g_samples[g_channels[index].sample - 1];
        flags = s->flags = (s->flags & ~ARG32(2)) | (ARG32(1) & ARG32(2));
    });
    OK(flags, 3);
}
#endif
BASS(ChannelSetAttributes) {
    LOCKED(Voice *v = voice_of(ARG32(0));
           if (v) set_attributes(v, (int)ARG32(1), (int)ARG32(2), (int)ARG32(3)));
    OK(1, 4);
}

BASS(ChannelGetAttributes) {
    int found = 0;
    LOCKED(
        Voice *v = voice_of(ARG32(0));
        if (v) {
            if (ARG32(1)) recomp_write32(ARG32(1), (uint32_t)v->freq);
            if (ARG32(2)) recomp_write32(ARG32(2), (uint32_t)v->volume);
            if (ARG32(3)) recomp_write32(ARG32(3), (uint32_t)v->pan);
            found = 1;
        });
    OK(found, 4);
}

// A volume target of -2 fades out and then stops the channel.
BASS(ChannelSlideAttributes) {
    int freq = (int)ARG32(1), volume = (int)ARG32(2), pan = (int)ARG32(3);
    uint32_t frames = (uint32_t)((uint64_t)ARG32(4) * RATE / 1000u);
    LOCKED(
        Voice *v = voice_of(ARG32(0));
        if (v) {
            bool stop = volume == -2;
            if (stop) volume = 0;
            if (!frames) frames = 1;
            set_attributes(v, -1, -1, pan);
            v->slide_volume = (float)v->volume;
            v->slide_freq = (float)v->freq;
            v->slide_step = volume >= 0 ? (float)(volume - v->volume) / frames : 0;
            v->freq_step = freq > 0 ? (float)(freq - v->freq) / frames : 0;
            v->slide_left = frames;
            v->stop_after_slide = stop;
        });
    OK(1, 5);
}

BASS(ChannelSetFlags) { OK(1, 2); }

// Music positions are (order, row), with or without BASS's marker bit.
BASS(ChannelSetPosition) {
    uint32_t h = ARG32(0), low = ARG32(1);
    LOCKED(
        uint32_t i = h - MUSIC_BASE;
        if (i < MAX_MUSIC && g_music[i].module)
            openmpt_module_set_position_order_row(g_music[i].module, low & 0xFFFF,
                                                  (low >> 16) & 0x7FFF);
        else if (h - CHANNEL_BASE < MAX_CHANNELS && g_channels[h - CHANNEL_BASE].sample) {
            Channel *c = &g_channels[h - CHANNEL_BASE];
            c->position = low / (2u * g_samples[c->sample - 1].channels);
        });
    OK(1, 3+BASS24);
}

BASS(ChannelGetPosition) {
    uint32_t h = ARG32(0);
    uint64_t position = 0;
    LOCKED(
        uint32_t i = h - MUSIC_BASE;
        if (i < MAX_MUSIC && g_music[i].module)
            position = (uint32_t)openmpt_module_get_current_order(g_music[i].module) |
                       (uint32_t)openmpt_module_get_current_row(g_music[i].module) << 16;
        else if (h - CHANNEL_BASE < MAX_CHANNELS && g_channels[h - CHANNEL_BASE].sample) {
            Channel *c = &g_channels[h - CHANNEL_BASE];
            position = (uint64_t)c->position * 2u * g_samples[c->sample - 1].channels;
        });
    return_stdcall64(cpu, position, 1+BASS24);
}

BASS(ChannelGetLength) { return_stdcall64(cpu, 0, 1+BASS24); }
BASS(ChannelGetLevel) { OK(0, 1); }
BASS(ChannelGetData) {
    if (ARG32(1) && ARG32(2) < 0x100000u) memset(guest_ptr(ARG32(1)), 0, ARG32(2));
    OK(0, 3);
}
BASS(ChannelPreBuf) { OK(1, 2); }
BASS(ChannelSetSync) { OK(1, 6); }
BASS(ChannelRemoveSync) { OK(1, 2); }
BASS(ChannelSetFX) { OK(0, 2+BASS24); }
BASS(ChannelRemoveFX) { OK(1, 2); }
BASS(FXSetParameters) { OK(0, 2); }
BASS(FXGetParameters) { OK(0, 2); }
