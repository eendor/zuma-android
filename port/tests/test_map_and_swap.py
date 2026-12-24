import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

PORT = Path(__file__).resolve().parents[1]
RUNTIME = PORT / 'recomp' / 'runtime'

MAP = r'''
#define ZUMA_REVENGE 1
#include "revenge_map.c"
#include <assert.h>
#include <stdlib.h>
static uint32_t cleared(uint32_t between, uint32_t zone, uint32_t saved) {
    static Cpu cpu;
    cpu.ebp = 0x1000; cpu.eax = saved;
    recomp_write32(0x1008, between); recomp_write32(0x100c, zone);
    revenge_clear_reached_zones(&cpu);
    return cpu.eax;
}
int main(void) {
    recomp_mem_base = calloc(1, 0x10000);
    assert(recomp_mem_base);
    assert(cleared(0, 2, 0) == 1);           // the reported save: level 17, zone 2
    for (uint32_t zone = 1; zone <= 6; ++zone)
        for (uint32_t saved = 0; saved <= 6; ++saved) {
            assert(cleared(0, zone, saved) == (saved > zone - 1 ? saved : zone - 1));
            assert(cleared(1, zone, saved) == saved);
        }
    assert(cleared(0, 0, 0) == 0 && cleared(0, 7, 0) == 0 && cleared(0, 0xffffffff, 0) == 0);
    return 0;
}'''

SWAP = r'''
#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
typedef struct { int type, action, count; float x, y; } AInputEvent;
struct android_app { int unused; };
enum { AINPUT_EVENT_TYPE_KEY=1, AINPUT_EVENT_TYPE_MOTION, AKEYCODE_BACK=4, AKEY_EVENT_ACTION_DOWN=0,
    AKEY_EVENT_ACTION_UP, AMOTION_EVENT_ACTION_MASK=255, AMOTION_EVENT_ACTION_DOWN=0,
    AMOTION_EVENT_ACTION_UP, AMOTION_EVENT_ACTION_MOVE, AMOTION_EVENT_ACTION_CANCEL,
    AMOTION_EVENT_ACTION_POINTER_DOWN=5, AMOTION_EVENT_ACTION_POINTER_UP };
#define AInputEvent_getType(e) ((e)->type)
#define AKeyEvent_getKeyCode(e) 0
#define AKeyEvent_getAction(e) 0
#define AKeyEvent_getMetaState(e) 0
#define AMotionEvent_getAction(e) ((e)->action)
#define AMotionEvent_getX(e, i) ((e)->x)
#define AMotionEvent_getY(e, i) ((e)->y)
#define AMotionEvent_getPointerCount(e) ((e)->count)
static _Atomic bool g_text_focus;
static _Atomic int32_t g_caret_y;
static int toggles, swaps, shots, posted, turns;
static double angle;
static void toggle_aspect(void) { ++toggles; }
static bool type_key(int32_t c, int32_t m) { return c + m; }
static void key(uint32_t vk) { (void)vk; }
static void request_keyboard(bool show) { (void)show; }
static bool zvk_on_frog(float x, float y) { return hypot(x-320, y-240) <= 40; }
static void zvk_window_to_logical(float x, float y, int32_t *gx, int32_t *gy) { *gx = x; *gy = y; }
static void win32_set_cursor_pos(int32_t x, int32_t y) { (void)x; (void)y; }
// Like the game: the frog faces every mouse message.
static void win32_post_input(uint32_t message, uint32_t wparam, uint32_t lparam) {
    (void)wparam;
    double old = angle;
    angle = atan2((int)(lparam >> 16) - 240, (int)(lparam & 0xffff) - 320);
    turns += angle != old; ++posted;
    swaps += message == 0x204; shots += message == 0x202;
}
#line 1 "main.c"
@INPUT@
static void touch(int action, float x, float y, int count) {
    AInputEvent event = { AINPUT_EVENT_TYPE_MOTION, action, count, x, y };
    on_input(NULL, &event);
}
static void tap(float x, float y) { touch(0, x, y, 1); touch(1, x, y, 1); }
int main(void) {
    tap(330, 230); assert(swaps == 1 && shots == 0);        // before any aiming
    tap(500, 60); assert(shots == 1);
    double aim = angle;
    // Tapping the frog, even with a wobble, swaps without turning it.
    tap(310, 262); assert(swaps == 2 && shots == 1 && angle == aim);
    turns = posted = 0;
    touch(0, 320, 250, 1); touch(2, 326, 256, 1); assert(!posted && !turns);
    touch(1, 326, 256, 1); assert(swaps == 3 && angle == aim);
    tap(330, 225); tap(300, 240); assert(swaps == 5 && angle == aim);
    // A shot released a little away from the last move sets the aim.
    touch(0, 500, 60, 1); touch(1, 490, 80, 1); aim = angle; assert(shots == 2);
    tap(310, 262); assert(swaps == 6 && angle == aim);
    // Sliding off the frog aims and shoots.
    touch(0, 320, 240, 1); touch(2, 420, 240, 1); assert(angle == 0);
    touch(1, 420, 340, 1); assert(shots == 3 && swaps == 6);
    // Coming back onto the frog is still a shot.
    touch(0, 320, 240, 1); touch(2, 500, 240, 1); touch(2, 330, 240, 1); touch(1, 330, 240, 1);
    assert(shots == 4 && swaps == 6);
    // Two fingers swap anywhere, three change the proportions.
    touch(0, 100, 100, 1); touch(5, 100, 100, 2); touch(6, 100, 100, 2); touch(1, 100, 100, 1);
    assert(swaps == 7 && shots == 4);
    touch(0, 320, 240, 1); touch(5, 320, 240, 2); touch(5, 320, 240, 3); touch(1, 320, 240, 1);
    assert(toggles == 1 && swaps == 7 && shots == 4);
    return 0;
}'''


def run(source):
    with tempfile.TemporaryDirectory() as folder:
        tmp = Path(folder)
        for name in ('recomp_functions.h', 'recomp_imports.h'):
            (tmp / name).write_text('')
        (tmp / 'test.c').write_text(source)
        subprocess.run([shutil.which('gcc'), '-std=gnu11', '-O2', '-Wall', '-I', str(tmp), '-I', str(RUNTIME),
                        str(tmp / 'test.c'), str(RUNTIME / 'x86_flags.c'), '-lm',
                        '-o', str(tmp / 'test.exe')], check=True)
        subprocess.run([str(tmp / 'test.exe')], check=True, cwd=tmp)


@unittest.skipUnless(shutil.which('gcc'), 'native C compiler unavailable')
class MapAndSwapTests(unittest.TestCase):
    def test_reached_zones_have_no_clouds(self):
        run(MAP)

    def test_swapping_on_the_frog_does_not_turn_it(self):
        main = (PORT / 'android' / 'main.c').read_text(encoding='utf-8')
        defines = '\n'.join(re.findall(r'^#define WM_\w+ .*$', main, re.M))
        mouse = main[main.index('static float aim_x'):main.index('static void key(')]
        touch = main[main.index('static int32_t on_input('):main.index('static void on_command(')]
        run(SWAP.replace('@INPUT@', defines + '\n' + mouse + touch))


if __name__ == '__main__':
    unittest.main()
