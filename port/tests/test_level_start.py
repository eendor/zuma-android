import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

RUNTIME = Path(__file__).resolve().parents[1] / 'recomp' / 'runtime'

SOURCE = r'''
#define ZUMA_REVENGE 1
#define REVENGE_REPORT_PATHS "state.txt"
#include "revenge_stall.c"
#include <assert.h>
#include <stdlib.h>
enum { BOARD=0x10000, LEVEL=0x20000, APP=0x30000, TRACK=0x40000, CURVE=0x41000, HEAD=0x42000, NODE=0x42100, BALL=0x42200, GATE=0x9E8252 };
static Cpu cpu;
static void fresh(void) {
    // A different level number makes the guard start over.
    static uint32_t number;
    memset(recomp_mem_base + 0x10000, 0, 0x40000);
    recomp_write8(GATE, 0);
    recomp_write32(BOARD+0x9c, LEVEL); recomp_write32(BOARD+0x8c, APP);
    recomp_write32(BOARD+0x6a8, 1); recomp_write32(BOARD+0xec4, ++number);
    recomp_write32(LEVEL+0x360, 1); recomp_write32(LEVEL+0x16c, TRACK);
    recomp_write32(LEVEL+0x3f8, 2); recomp_write32(LEVEL+0x3fc, 1);
    recomp_write32(BOARD+0x104, 72190); recomp_write32(BOARD+0x108, 74690);
    recomp_write32(TRACK+0x14, CURVE); recomp_write32(CURVE+0x3c, 2500);
    recomp_write8(BOARD+0x156, 1); recomp_write8(TRACK+0x1a3, 1);
    remove("state.txt");
}
static void run(int updates) {
    while (updates--) { cpu.ecx = BOARD; revenge_check_stall(&cpu); assert(cpu.ecx == BOARD); }
}
// Puts balls on the track, waiting at the given position.
static void balls(int count, float position) {
    recomp_write32(TRACK+0x60, HEAD); recomp_write32(HEAD, NODE); recomp_write32(NODE, HEAD);
    recomp_write32(NODE+8, BALL); recomp_write32(TRACK+0x64, count);
    recomp_write_f32(BALL+0x1c, position);
}
// Moves the balls as the game does: not at all while they are held.
static void roll(int updates) {
    while (updates--) {
        run(1);
        if (!recomp_read8(BOARD+0x156))
            recomp_write_f32(BALL+0x1c, recomp_read_f32(BALL+0x1c) + 0.5f);
    }
}
static bool held(void) { return recomp_read8(BOARD+0x156) && !recomp_read8(GATE); }
static bool saved(void) { FILE *f = fopen("state.txt", "r"); if (f) fclose(f); return f; }
#define LEFT_ALONE(change) do { fresh(); change; run(1900); assert(held()); } while (0)
int main(void) {
    recomp_mem_base = calloc(1, 0xA00000);
    assert(recomp_mem_base);
    // Issue #5: a save restores the hold without its hint, and a ball is already
    // waiting at the start of the track.
    fresh(); recomp_write8(GATE, 1); recomp_write8(TRACK+0x1a3, 0); balls(1, 1);
    roll(299); assert(recomp_read8(BOARD+0x156) && recomp_read_f32(BALL+0x1c) == 1 && !saved());
    roll(1); assert(!recomp_read8(BOARD+0x156) && saved());
    roll(100); assert(recomp_read_f32(BALL+0x1c) > 40);
    // The same with several balls and the gate closed.
    fresh(); recomp_write8(TRACK+0x1a3, 0); balls(12, 1);
    roll(300); assert(!recomp_read8(BOARD+0x156)); roll(2); assert(!recomp_read8(GATE));
    // A hold left over in the middle of a level is released too.
    fresh(); recomp_write8(BOARD+0x156, 0); recomp_write8(GATE, 1); balls(20, 1); roll(1000);
    recomp_write8(BOARD+0x156, 1); roll(299); assert(recomp_read8(BOARD+0x156));
    roll(1); assert(!recomp_read8(BOARD+0x156));
    // A short hold, or one that a hint explains, stays.
    fresh(); recomp_write8(GATE, 1); balls(1, 1); recomp_write32(BOARD+0xac, 4);
    run(1500); assert(recomp_read8(BOARD+0x156)); recomp_write32(BOARD+0xac, 0);
    run(299); assert(recomp_read8(BOARD+0x156));
    // Stuck behind the hold flag with no balls: the game then opens the gate.
    fresh(); run(299); assert(held() && !saved());
    run(1); assert(!recomp_read8(BOARD+0x156) && !recomp_read8(GATE) && saved());
    // Still closed later: opened the way the game does it.
    run(899); assert(!recomp_read8(GATE));
    run(1); assert(recomp_read8(GATE) == 1 && !recomp_read8(TRACK+0x1a3));
    assert(recomp_read32(BOARD+0x108) == 74690);
    // Stuck because a save marked the track finished, with the gate open.
    fresh(); recomp_write8(BOARD+0x156, 0); recomp_write8(GATE, 1); recomp_write8(TRACK+0x1bd, 1);
    run(299); assert(recomp_read8(TRACK+0x1bd));
    run(1); assert(!recomp_read8(TRACK+0x1bd) && recomp_read32(BOARD+0x108) == 74690 && saved());
    // Stuck because the save's target is already met: gets a new level's target.
    fresh(); recomp_write8(BOARD+0x156, 0); recomp_write8(GATE, 1);
    recomp_write32(BOARD+0x108, 70000); recomp_write8(TRACK+0x1bd, 1);
    run(300); assert(!recomp_read8(TRACK+0x1bd) && recomp_read32(BOARD+0x108) == 72190+2500);
    // A finished level is left to end by itself once balls have been seen moving.
    fresh(); recomp_write8(BOARD+0x156, 0); recomp_write8(GATE, 1); balls(3, 1); roll(5);
    recomp_write32(TRACK+0x64, 0); recomp_write8(TRACK+0x1bd, 1);
    recomp_write32(BOARD+0x108, 72000); run(5000);
    assert(recomp_read8(TRACK+0x1bd) && recomp_read32(BOARD+0x108) == 72000 && !saved());
    // Balls whose position is not a number have not started.
    fresh(); recomp_write8(BOARD+0x156, 0); recomp_write8(GATE, 1); balls(1, 0);
    recomp_write32(BALL+0x1c, 0x7fc00000); run(2000); assert(saved());
    // A new board at the same address starts over.
    fresh(); recomp_write32(BOARD+0x28, 900); run(200); recomp_write32(BOARD+0x28, 1);
    run(299); assert(held()); run(1); assert(!held());
    // Scenes that hold the balls on purpose.
    LEFT_ALONE(recomp_write32(BOARD+0xac, 4));      // hint
    LEFT_ALONE(recomp_write32(BOARD+0x694, 0x50000)); // dialog
    LEFT_ALONE(recomp_write32(LEVEL+0x1b0, 0x50000)); // boss
    LEFT_ALONE(recomp_write32(LEVEL+0xa4, 0x20));   // torches
    LEFT_ALONE(recomp_write32(LEVEL+0x3fc, 6));     // frog lesson
    LEFT_ALONE(recomp_write32(BOARD+0xee8, 1));     // paused
    LEFT_ALONE(recomp_write8(BOARD+0x1071, 1));     // map open
    LEFT_ALONE(recomp_write8(BOARD+0x1064, 1));     // challenge
    LEFT_ALONE(recomp_write32(BOARD+0x6a8, 2));     // not playing
    LEFT_ALONE(recomp_write32(APP+0x904, 0x48000)); // main-menu map
    // An unexplained stall is still recorded, without being changed.
    fresh(); recomp_write32(BOARD+0x148, 1); run(1999); assert(!saved());
    run(1); assert(held() && saved());
    // Many tracks or a long report must not overrun the buffer.
    fresh(); recomp_write32(LEVEL+0x360, 0xffffffff); run(2000);
    // No level or board.
    recomp_write32(BOARD+0x9c, 0); run(1); cpu.ecx = 0; revenge_check_stall(&cpu);
    return 0;
}'''


@unittest.skipUnless(shutil.which('gcc'), 'native C compiler unavailable')
class LevelStartTests(unittest.TestCase):
    def test_stuck_level_starts_and_deliberate_holds_stay(self):
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            for name in ('recomp_functions.h', 'recomp_imports.h'):
                (tmp / name).write_text('')
            (tmp / 'test.c').write_text(SOURCE)
            subprocess.run([shutil.which('gcc'), '-std=gnu11', '-O2', '-Wall', '-I', str(tmp), '-I', str(RUNTIME),
                            str(tmp / 'test.c'), str(RUNTIME / 'x86_flags.c'),
                            '-o', str(tmp / 'test.exe')], check=True)
            subprocess.run([str(tmp / 'test.exe')], check=True, cwd=tmp)


if __name__ == '__main__':
    unittest.main()
