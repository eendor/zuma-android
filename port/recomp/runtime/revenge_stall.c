#ifdef ZUMA_REVENGE
// Recovers a normal level whose balls never start (issues #4 and #5) and records
// its state. Called at the start of every board update.
//
// While the board's hold flag (0x156) is set, every ball's speed is forced to
// zero. Closing a hint clears it, but the game saves the flag without the hint,
// so a continued level can be held with nothing on screen to close. A ball or
// more may already be waiting out of sight at the start of the track, so ball
// movement, not the number of balls, tells whether a level has started.
//
// Some scenes set the flag on purpose: they show a hint or dialog, or belong to a
// boss or torch level. Those are left alone.
#include "recomp_runtime.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

#define SPAWN_GATE 0x9E8252u
#define MAX_TRACKS 16u
enum { CLEAR_HOLD = 300, OPEN_GATE = 1200, REPORT = 2000 };

#ifndef REVENGE_REPORT_PATHS
#define REVENGE_REPORT_PATHS \
    "/storage/emulated/0/Android/data/org.zuma.revenge.recomp/files/ZumasRevenge-state.txt", \
    "/storage/emulated/0/Download/ZumasRevenge-state.txt"
#endif

static char report[16384];
static size_t report_used;

static void note(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(report + report_used, sizeof(report) - report_used, format, args);
    va_end(args);
    if (n < 0) return;
    report_used += (size_t)n;
    if (report_used >= sizeof(report)) report_used = sizeof(report) - 1;
}

static uint32_t track_count(uint32_t level) {
    uint32_t count = recomp_read32(level + 0x360);
    return count < MAX_TRACKS ? count : MAX_TRACKS;
}

static uint32_t balls_on_tracks(uint32_t level) {
    uint32_t balls = 0;
    for (uint32_t i = 0, n = track_count(level); i < n; ++i) {
        uint32_t track = recomp_read32(level + 0x16c + i * 4);
        if (track) balls += recomp_read32(track + 0x64);
    }
    return balls;
}

// The position of the last ball in line, which pushes the others along.
static uint32_t rear_ball(uint32_t track) {
    uint32_t head = recomp_read32(track + 0x60), node = head ? recomp_read32(head) : 0;
    return node && node != head ? recomp_read32(node + 8) : 0;
}

// Whether any track's balls have moved since the last update.
static bool balls_moved(uint32_t level, bool first) {
    static uint32_t last_ball[MAX_TRACKS], last_position[MAX_TRACKS];
    bool moved = false;
    for (uint32_t i = 0, n = track_count(level); i < n; ++i) {
        uint32_t track = recomp_read32(level + 0x16c + i * 4);
        uint32_t ball = track && recomp_read32(track + 0x64) ? rear_ball(track) : 0;
        uint32_t position = ball ? recomp_read32(ball + 0x1c) : 0;
        bool number = (position & 0x7f800000u) != 0x7f800000u;
        if (!first && ball && ball == last_ball[i] && position != last_position[i] && number)
            moved = true;
        last_ball[i] = ball;
        last_position[i] = position;
    }
    return moved;
}

static bool finished_early(uint32_t board, uint32_t level) {
    if ((int32_t)recomp_read32(board + 0x104) >= (int32_t)recomp_read32(board + 0x108))
        return true;
    for (uint32_t i = 0, n = track_count(level); i < n; ++i) {
        uint32_t track = recomp_read32(level + 0x16c + i * 4);
        if (track && recomp_read8(track + 0x1bd)) return true;
    }
    return false;
}

// Lets every track release balls again, with the target a new level would get:
// the current score plus the largest number of points any track asks for.
static void restart_tracks(uint32_t board, uint32_t level) {
    int32_t points = 0;
    for (uint32_t i = 0, n = track_count(level); i < n; ++i) {
        uint32_t track = recomp_read32(level + 0x16c + i * 4);
        if (!track) continue;
        recomp_write8(track + 0x1bd, 0);
        uint32_t settings = recomp_read32(track + 0x14);
        int32_t wanted = settings ? (int32_t)recomp_read32(settings + 0x3c) : 0;
        if (wanted > points) points = wanted;
    }
    int32_t score = (int32_t)recomp_read32(board + 0x104);
    if (points > 0 && score >= (int32_t)recomp_read32(board + 0x108))
        recomp_write32(board + 0x108, (uint32_t)(score + points));
}

static void describe(const char *event, uint32_t board, uint32_t level,
                     uint32_t updates, uint32_t waited) {
    static const uint16_t words[] = {0x28, 0x104, 0x108, 0x148, 0x14c, 0x15c, 0x160, 0x694, 0x6a8,
                                     0x800, 0x940, 0x61c, 0xa8, 0xac, 0xec4, 0xee8, 0xf70};
    static const uint16_t bytes[] = {0xcc, 0x155, 0x156, 0x157, 0x164, 0x165, 0xc28, 0xc31,
                                     0xc84, 0xf1d, 0xf1e, 0x1064, 0x106f, 0x1071, 0x1073};
    static const uint16_t level_words[] = {0xa0, 0xa4, 0x1b0, 0x1b4, 0x324, 0x360, 0x364,
                                           0x3c0, 0x3d4, 0x3ec, 0x3f8, 0x3fc};
    static const uint16_t track_words[] = {0x34, 0x38, 0x64, 0x70, 0x174, 0x17c, 0x184, 0x188, 0x190,
                                           0x194, 0x198, 0x1b8};
    static const uint16_t track_bytes[] = {0x1a0, 0x1a2, 0x1a3, 0x1a4, 0x1bd, 0x1bf, 0x1c0};
    uint32_t app = recomp_read32(board + 0x8c);
    note("%s: updates=%u waited=%u gate=%u\n board", event, updates, waited,
         recomp_read8(SPAWN_GATE));
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); ++i)
        note(" %x=%x", words[i], recomp_read32(board + words[i]));
    for (size_t i = 0; i < sizeof(bytes) / sizeof(*bytes); ++i)
        note(" %x=%u", bytes[i], recomp_read8(board + bytes[i]));
    if (app)
        note("\n app 878=%u 894=%x 900=%x 904=%x 9fc39c=%u", recomp_read8(app + 0x878),
             recomp_read32(app + 0x894), recomp_read32(app + 0x900),
             recomp_read32(app + 0x904), recomp_read8(0x9FC39Cu));
    note("\n level 51=%u 34c=%u 34d=%u 358=%u", recomp_read8(level + 0x51),
         recomp_read8(level + 0x34c), recomp_read8(level + 0x34d), recomp_read8(level + 0x358));
    for (size_t i = 0; i < sizeof(level_words) / sizeof(*level_words); ++i)
        note(" %x=%x", level_words[i], recomp_read32(level + level_words[i]));
    for (uint32_t t = 0, n = track_count(level); t < n; ++t) {
        uint32_t track = recomp_read32(level + 0x16c + t * 4);
        note("\n track%u", t);
        if (!track) continue;
        for (size_t i = 0; i < sizeof(track_words) / sizeof(*track_words); ++i)
            note(" %x=%x", track_words[i], recomp_read32(track + track_words[i]));
        for (size_t i = 0; i < sizeof(track_bytes) / sizeof(*track_bytes); ++i)
            note(" %x=%u", track_bytes[i], recomp_read8(track + track_bytes[i]));
        uint32_t ball = rear_ball(track);
        if (ball) note(" rear=%x", recomp_read32(ball + 0x1c));
    }
    note("\n");
}

static void save_report(void) {
    static const char *const paths[] = {REVENGE_REPORT_PATHS};
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_WARN, "zuma", "level did not start:\n%.900s", report);
#endif
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        FILE *file = fopen(paths[i], "w");
        if (!file) continue;
        fprintf(file, "Zuma's Revenge level state, app 0.1.8\n%s", report);
        fclose(file);
    }
}

// Whether the board is running a level that should be releasing balls.
static bool should_start(uint32_t board, uint32_t level) {
    uint32_t app = recomp_read32(board + 0x8c);
    uint32_t map = app ? recomp_read32(app + 0x904) : 0;
    return recomp_read32(board + 0x6a8) == 1            // playing
        && !recomp_read32(board + 0xee8)                // not paused
        && !recomp_read32(board + 0x148)
        && !recomp_read32(board + 0x694)                // no dialog
        && recomp_read32(board + 0xa8) == recomp_read32(board + 0xac)   // no hint
        && !recomp_read8(board + 0x1071)                // map closed
        && !recomp_read8(board + 0x1064)                // adventure
        && !recomp_read32(level + 0x1b0)                // no boss
        && recomp_read32(level + 0xa0) == recomp_read32(level + 0xa4)   // no torches
        && !(recomp_read32(level + 0x3fc) == 6 && !recomp_read8(board + 0xf1e)) // frog lesson
        && !(app && (recomp_read8(app + 0x878) || recomp_read32(app + 0x894) ||
                     recomp_read32(app + 0x900)))
        && !(map && !recomp_read8(map + 0x6d2));
}

void revenge_check_stall(Cpu *cpu) {
    static uint32_t last_level, last_number, last_count, updates, waited, held;
    static bool started, reported, gate_was_open;
    uint32_t board = cpu->ecx, level = board ? recomp_read32(board + 0x9c) : 0;
    if (!level) { last_level = 0; return; }
    uint32_t number = recomp_read32(board + 0xec4), count = recomp_read32(board + 0x28);
    bool gate = recomp_read8(SPAWN_GATE) != 0;
    // A board's update count only goes back when a new board has been opened.
    bool opened = level != last_level || number != last_number || count < last_count ||
                  (gate_was_open && !gate);
    if (opened) {
        last_level = level;
        last_number = number;
        updates = waited = held = 0;
        started = reported = false;
        report_used = 0;
        report[0] = 0;
        describe("level opened", board, level, updates, waited);
    }
    last_count = count;
    gate_was_open = gate;
    if (balls_moved(level, opened)) started = true;
    bool playing = should_start(board, level);
    ++updates;

    // Nothing is on screen to clear the hold, so no level can carry on with it.
    held = playing && recomp_read8(board + 0x156) ? held + 1 : 0;
    if (held == CLEAR_HOLD) {
        describe("releasing the balls", board, level, updates, waited);
        recomp_write8(board + 0x156, 0);
        held = 0;
        save_report();
    }
    if (started) return;
    if (playing) {
        ++waited;
        if (waited == CLEAR_HOLD && !balls_on_tracks(level) && finished_early(board, level)) {
            describe("restarting the level's tracks", board, level, updates, waited);
            restart_tracks(board, level);
            save_report();
        } else if (waited == OPEN_GATE) {
            // The same steps the game takes when it opens the gate itself.
            describe("opening the spawn gate", board, level, updates, waited);
            recomp_write8(SPAWN_GATE, 1);
            gate_was_open = true;
            for (uint32_t i = 0, n = track_count(level); i < n; ++i) {
                uint32_t track = recomp_read32(level + 0x16c + i * 4);
                if (track) recomp_write8(track + 0x1a3, 0);
            }
            save_report();
        }
    }
    if (updates >= REPORT && !reported && !recomp_read32(level + 0x1b0)) {
        reported = true;
        describe("balls still not moving", board, level, updates, waited);
        save_report();
    }
}
#endif
