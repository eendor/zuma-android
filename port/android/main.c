// NativeActivity shell: unpacks the game on first launch, runs the recompiled
// executable on its own thread and turns touch into mouse input.
#include <android/asset_manager.h>
#include <android/log.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "recomp_runtime.h"
#include "guest_thread.h"
#include "zvk.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "zuma", __VA_ARGS__)

int         recomp_boot(const char *exe_path);
const char *recomp_stop_reason_name(void);
const char *recomp_stop_detail_text(void);
void        win32_set_install_dir(const char *path);
void        win32_set_module_path(const char *path);
void        win32_set_window_active(bool active);
void        win32_set_cursor_pos(int32_t x, int32_t y);
void        win32_post_input(uint32_t message, uint32_t wparam, uint32_t lparam);
void        bass_set_active(bool active);
void        recomp_dump_imports(void);
void        win32_set_sound_paused(bool paused);

static char g_data[512];
static ANativeActivity *g_activity;
static int g_keyboard_pipe[2] = {-1, -1};
static _Atomic bool g_text_focus;
static _Atomic int32_t g_caret_y;
static AAssetManager *g_assets;

// stdout and stderr carry the runtime's diagnostics.
static void *forward_output(void *arg) {
    FILE *pipe_end = fdopen((int)(intptr_t)arg, "r");
    char line[1024];
    while (pipe_end && fgets(line, sizeof(line), pipe_end))
        __android_log_write(ANDROID_LOG_INFO, "recomp", line);
    return NULL;
}

static void redirect_output(void) {
    int fds[2];
    pthread_t thread;
    if (pipe(fds)) return;
    dup2(fds[1], 1);
    dup2(fds[1], 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    pthread_create(&thread, NULL, forward_output, (void *)(intptr_t)fds[0]);
    pthread_detach(thread);
}

static void make_parents(char *path) {
    for (char *p = path + 1; *p; ++p)
        if (*p == '/') {
            *p = 0;
            mkdir(path, 0700);
            *p = '/';
        }
}

static bool copy_asset(const char *asset, const char *target) {
    AAsset *in = AAssetManager_open(g_assets, asset, AASSET_MODE_STREAMING);
    if (!in) return false;
    FILE *out = fopen(target, "wb");
    char buffer[1 << 16];
    int count;
    bool ok = out != NULL;
    while (ok && (count = AAsset_read(in, buffer, sizeof(buffer))) > 0)
        ok = fwrite(buffer, 1, (size_t)count, out) == (size_t)count;
    if (out) ok = fclose(out) == 0 && ok && count == 0;
    AAsset_close(in);
    return ok;
}

#define MAX_FILES 8192

struct Unpack {
    char *lines[MAX_FILES];
    int count;
    atomic_int next;
    atomic_bool failed;
};

static bool unpack_file(const char *line) {
    char asset[600], target[1100], partial[1120];
    snprintf(asset, sizeof(asset), "game/%s", line);
    snprintf(target, sizeof(target), "%s/%s", g_data, line);
    // A partial restore can leave an empty file, or an old executable
    // incompatible with the translated code. Only replace packaged files.
    struct stat st;
    if (stat(target, &st) == 0 && st.st_size > 0 && strcmp(line, "Zuma.exe") &&
        strcmp(line, "j2k-codec.dll")) return true;
    make_parents(target);
    snprintf(partial, sizeof(partial), "%s.partial", target);
    bool ok = copy_asset(asset, partial) && rename(partial, target) == 0;
    if (!ok) { LOG("could not unpack %s", line); unlink(partial); }
    return ok;
}

static void *unpack_worker(void *arg) {
    struct Unpack *job = arg;
    int i;
    while (!atomic_load(&job->failed) &&
           (i = atomic_fetch_add(&job->next, 1)) < job->count)
        if (!unpack_file(job->lines[i])) atomic_store(&job->failed, true);
    return NULL;
}

#ifdef ZUMA_REVENGE
// Earlier versions unpacked 1600x1200 art that is never drawn (about 600 MB).
// Delete each such image that has an 800x600 version; saves are elsewhere.
static void remove_hires_in(const char *hi, const char *lo) {
    DIR *dir = opendir(hi);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;
        char from[1100], twin[1100];
        snprintf(from, sizeof(from), "%s/%s", hi, entry->d_name);
        snprintf(twin, sizeof(twin), "%s/%s", lo, entry->d_name);
        const char *dot = strrchr(entry->d_name, '.');
        if (entry->d_type == DT_DIR) remove_hires_in(from, twin);
        else if (dot && (!strcasecmp(dot, ".png") || !strcasecmp(dot, ".gif") ||
                         !strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jp2")) &&
                 access(twin, F_OK) == 0)
            unlink(from);
    }
    closedir(dir);
}

static void remove_hires(const char *kind) {
    char hi[600], lo[600];
    snprintf(hi, sizeof(hi), "%s/%s/1200", g_data, kind);
    snprintf(lo, sizeof(lo), "%s/%s/600", g_data, kind);
    remove_hires_in(hi, lo);
}
#endif

// Cache completion for this asset list, independently of the user's saves.
// Existing files are kept across updates so saves survive.
static bool unpack(void) {
    AAsset *list = AAssetManager_open(g_assets, "files.txt", AASSET_MODE_BUFFER);
    if (!list) return false;
    size_t size = (size_t)AAsset_getLength(list);
    char *text = malloc(size + 1);
    size_t used = 0;
    while (text && used < size) {
        int got = AAsset_read(list, text + used, size - used);
        if (got <= 0) break;
        used += (size_t)got;
    }
    if (!text || !size || used != size) {
        free(text);
        AAsset_close(list);
        return false;
    }
    text[size] = 0;
    AAsset_close(list);
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ (unsigned char)text[i]) * 16777619u;
    char marker[600];
    snprintf(marker, sizeof(marker), "%s/.unpacked-v2-%08x", g_data, hash);
    if (access(marker, F_OK) == 0) { free(text); return true; }
    // Most first-launch time is spent here, so unpack on several cores.
    static struct Unpack job;
    char *save = NULL;
    for (char *line = strtok_r(text, "\r\n", &save); line && job.count < MAX_FILES;
         line = strtok_r(NULL, "\r\n", &save))
        job.lines[job.count++] = line;
    pthread_t workers[6];
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    int started = 0;
    while (started < 6 && started < cores - 1 &&
           !pthread_create(&workers[started], NULL, unpack_worker, &job))
        ++started;
    unpack_worker(&job);
    while (started) pthread_join(workers[--started], NULL);
    bool ok = !atomic_load(&job.failed);
#ifdef ZUMA_REVENGE
    if (ok) {
        remove_hires("images");
        remove_hires("fonts");
    }
#endif
    free(text);
    if (ok) {
        FILE *f = fopen(marker, "w");
        if (f) fclose(f);
    }
    return ok;
}

// Turns the game's "3D acceleration" option on until the player has chosen.
static void default_to_hardware(void) {
#ifdef ZUMA_REVENGE
    const char *key = "80000001\\SOFTWARE\\SteamPopCap\\ZumasRevenge";
#else
    const char *key = "80000001\\SOFTWARE\\Steam\\Zuma";
#endif
    char path[600], text[8192];
    snprintf(path, sizeof(path), "%s/registry.txt", g_data);
    size_t size = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        size = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
    }
    text[size] = 0;
    char setting[256];
    snprintf(setting, sizeof(setting), "V\t%s\tIs3D\t", key);
    if (strstr(text, setting) || !(f = fopen(path, "a"))) return;
    if (!size) fputs("BRREG 1\n", f);
    fprintf(f, "K\t%s\nV\t%s\tIs3D\t4\t01000000\n", key, key);
    fclose(f);
}

static void close_app(void);
static atomic_bool quitting, closing;

static void *startup_trace(void *arg) {
    (void)arg;
    sleep(4);
    recomp_dump_imports();
    return NULL;
}
static void *run_game(void *arg) {
    (void)arg;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (!unpack()) { LOG("asset setup failed"); close_app(); return NULL; }
    clock_gettime(CLOCK_MONOTONIC, &end);
    LOG("asset setup %ld ms", (long)((end.tv_sec-start.tv_sec)*1000 + (end.tv_nsec-start.tv_nsec)/1000000));
    char exe[600];
    snprintf(exe, sizeof(exe), "%s/Zuma.exe", g_data);
    chdir(g_data);
    if (access("trace", F_OK) == 0) {
        setenv("BR_TRACE_IMPORTS", "1", 1);
        pthread_t t;
        if (!pthread_create(&t,NULL,startup_trace,NULL)) pthread_detach(t);
    }
    win32_set_install_dir(g_data);
    win32_set_module_path(exe);
    default_to_hardware();
    recomp_boot(exe);
    LOG("game ended: %s -- %s", recomp_stop_reason_name(), recomp_stop_detail_text());
    // Close the activity first: ending the process under a visible activity
    // makes Android start it again.
    close_app();
    return NULL;
}

// ---------------------------------------------------------------------------
// Quitting
// ---------------------------------------------------------------------------
// Closes the activity, whose destruction ends the process.
static void close_app(void) {
    if (atomic_exchange(&closing, true)) return;
    LOG("finishing activity");
    ANativeActivity_finish(g_activity);
    sleep(3);
    _exit(0);
}

// The game's shutdown can block on things Android has no counterpart for, so
// it gets two seconds to save and finish.
static void *quit_backstop(void *arg) {
    (void)arg;
    sleep(2);
    if (atomic_load(&closing)) return NULL;
    LOG("shutdown did not finish; closing");
    close_app();
    return NULL;
}

void zuma_quit_started(void) {
    if (atomic_exchange(&quitting, true)) return;
    pthread_t thread;
    LOG("quitting");
    if (!pthread_create(&thread, NULL, quit_backstop, NULL)) pthread_detach(thread);
}

void zuma_quit_finished(Cpu *cpu) {
    (void)cpu;
    LOG("shutdown finished");
    recomp_exit_process(0);
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------
// InputMethodManager belongs to the UI thread, so requests cross a pipe to it.
static void request_keyboard(bool show) {
    char command = show;
    if (write(g_keyboard_pipe[1], &command, 1) != 1) LOG("keyboard request lost");
}

void zuma_text_focus(bool focused) {
    atomic_store(&g_text_focus, focused);
    request_keyboard(focused);
}

void zuma_caret_moved(int32_t y) { atomic_store(&g_caret_y, y); }

static int on_keyboard(int fd, int events, void *data) {
    (void)events;
    (void)data;
    char show;
    if (read(fd, &show, 1) != 1) return 1;
    JNIEnv *env = g_activity->env;
    (*env)->PushLocalFrame(env, 16);
    jclass activity_class = (*env)->GetObjectClass(env, g_activity->clazz);
    jstring service = (*env)->NewStringUTF(env, "input_method");
    jobject manager = (*env)->CallObjectMethod(env, g_activity->clazz,
        (*env)->GetMethodID(env, activity_class, "getSystemService",
                            "(Ljava/lang/String;)Ljava/lang/Object;"), service);
    jobject window = (*env)->CallObjectMethod(env, g_activity->clazz,
        (*env)->GetMethodID(env, activity_class, "getWindow", "()Landroid/view/Window;"));
    jclass window_class = (*env)->GetObjectClass(env, window);
    jobject decor = (*env)->CallObjectMethod(env, window,
        (*env)->GetMethodID(env, window_class, "getDecorView", "()Landroid/view/View;"));
    jclass view_class = (*env)->GetObjectClass(env, decor);
    jobject view = (*env)->CallObjectMethod(env, decor,
        (*env)->GetMethodID(env, view_class, "findFocus", "()Landroid/view/View;"));
    if (!view) view = decor;
    jclass manager_class = (*env)->GetObjectClass(env, manager);
    if (show) {
        (*env)->CallBooleanMethod(env, manager, (*env)->GetMethodID(env, manager_class,
            "showSoftInput", "(Landroid/view/View;I)Z"), view, 0);
    } else {
        jobject token = (*env)->CallObjectMethod(env, decor,
            (*env)->GetMethodID(env, view_class, "getWindowToken", "()Landroid/os/IBinder;"));
        (*env)->CallBooleanMethod(env, manager, (*env)->GetMethodID(env, manager_class,
            "hideSoftInputFromWindow", "(Landroid/os/IBinder;I)Z"), token, 0);
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return 1;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
#define WM_KEYDOWN     0x0100u
#define WM_KEYUP       0x0101u
#define WM_CHAR        0x0102u
#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u

static float aim_x, aim_y;   // the last point sent to the game, which it aims at
static bool aimed;

static void mouse(uint32_t message, float x, float y, uint32_t buttons) {
    aim_x = x; aim_y = y; aimed = true;
    int32_t gx, gy;
    zvk_window_to_logical(x, y, &gx, &gy);
    win32_set_cursor_pos(gx, gy);
    win32_post_input(message, buttons, (uint32_t)gx | (uint32_t)gy << 16);
}

static void key(uint32_t vk) {
    win32_post_input(WM_KEYDOWN, vk, 1);
    win32_post_input(WM_KEYUP, vk, 0xC0000001u);
}

// Turns a key press into the messages Windows would send: a virtual key and,
// for keys that type something, WM_CHAR.
static bool type_key(int32_t code, int32_t meta) {
    bool upper = meta & (AMETA_SHIFT_ON | AMETA_CAPS_LOCK_ON);
    uint32_t vk = 0, character = 0;
    if (code >= AKEYCODE_A && code <= AKEYCODE_Z) {
        vk = 'A' + (code - AKEYCODE_A);
        character = (upper ? 'A' : 'a') + (code - AKEYCODE_A);
    } else if (code >= AKEYCODE_0 && code <= AKEYCODE_9) {
        vk = character = '0' + (code - AKEYCODE_0);
    } else {
        switch (code) {
            case AKEYCODE_SPACE:       vk = character = ' '; break;
            case AKEYCODE_DEL:         vk = character = 8; break;
            case AKEYCODE_ENTER:
            case AKEYCODE_NUMPAD_ENTER: vk = character = 13; break;
            case AKEYCODE_PERIOD:      vk = 0xBE; character = '.'; break;
            case AKEYCODE_COMMA:       vk = 0xBC; character = ','; break;
            case AKEYCODE_MINUS:       vk = 0xBD; character = upper ? '_' : '-'; break;
            case AKEYCODE_APOSTROPHE:  vk = 0xDE; character = '\''; break;
            case AKEYCODE_DPAD_LEFT:   vk = 0x25; break;
            case AKEYCODE_DPAD_RIGHT:  vk = 0x27; break;
            case AKEYCODE_FORWARD_DEL: vk = 0x2E; break;
            default: return false;
        }
    }
    win32_post_input(WM_KEYDOWN, vk, 1);
    if (character) win32_post_input(WM_CHAR, character, 1);
    win32_post_input(WM_KEYUP, vk, 0xC0000001u);
    return true;
}

static char aspect_path[600];
static bool original_aspect;

static void toggle_aspect(void) {
    original_aspect = !original_aspect;
    zvk_set_original_aspect(original_aspect);
    if (original_aspect) {
        FILE *file = fopen(aspect_path, "w");
        if (file) fclose(file);
    } else unlink(aspect_path);
}

// Wait for the first pointer lift to distinguish two fingers from three.
static int32_t on_input(struct android_app *app, AInputEvent *event) {
    (void)app;
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY) {
        int32_t code = AKeyEvent_getKeyCode(event);
        if (code == AKEYCODE_BACK) {
            if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_UP) key(0x1Bu);
            return 1;
        }
        if (AKeyEvent_getAction(event) != AKEY_EVENT_ACTION_DOWN) return 0;
        return type_key(code, AKeyEvent_getMetaState(event));
    }
    if (AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION) return 0;
    static bool handled, multi, frog;
    int action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
    float x = AMotionEvent_getX(event, 0), y = AMotionEvent_getY(event, 0);
    switch (action) {
        case AMOTION_EVENT_ACTION_DOWN:
            handled = multi = false;
            frog = zvk_on_frog(x, y);
            // A tap on the frog swaps balls and must not turn it.
            if (!frog) mouse(WM_MOUSEMOVE, x, y, 0);
            break;
        case AMOTION_EVENT_ACTION_MOVE:
            if (!handled && !multi) {
                if (frog && !zvk_on_frog(x, y)) frog = false;
                if (!frog) mouse(WM_MOUSEMOVE, x, y, 0);
            }
            break;
        case AMOTION_EVENT_ACTION_POINTER_DOWN:
            multi = true;
            if (!handled && AMotionEvent_getPointerCount(event) == 3) {
                toggle_aspect();
                handled = true;
            }
            break;
        case AMOTION_EVENT_ACTION_CANCEL:
            handled = true;
            break;
        case AMOTION_EVENT_ACTION_POINTER_UP:
        case AMOTION_EVENT_ACTION_UP:
            if (handled) break;
            handled = true;
            if (multi || (frog && zvk_on_frog(x, y))) {
                float old_x = aim_x, old_y = aim_y;
                bool restore = frog && aimed;
                mouse(WM_RBUTTONDOWN, x, y, 2);
                mouse(WM_RBUTTONUP, x, y, 0);
                // The game aims at every click, so aim back where it was.
                if (restore) mouse(WM_MOUSEMOVE, old_x, old_y, 0);
            } else {
                mouse(WM_LBUTTONDOWN, x, y, 1);
                mouse(WM_LBUTTONUP, x, y, 0);
                // Tapping the text box again brings a dismissed keyboard back.
                int32_t gx, gy;
                zvk_window_to_logical(x, y, &gx, &gy);
                if (atomic_load(&g_text_focus) && abs(gy - atomic_load(&g_caret_y) - 8) < 24)
                    request_keyboard(true);
            }
            break;
        default:
            break;
    }
    return 1;
}

static void on_command(struct android_app *app, int32_t command) {
    if (atomic_load(&closing) && command != APP_CMD_TERM_WINDOW) return;
    switch (command) {
        case APP_CMD_INIT_WINDOW:
            zvk_set_window(app->window);
            break;
        case APP_CMD_TERM_WINDOW:
            zvk_set_window(NULL);
            break;
        case APP_CMD_PAUSE:
            // Android may end the process without warning from here on.
#ifndef ZUMA_REVENGE
            win32_post_input(0x8A51u, 0, 0);
#endif
            recomp_dump_imports();
            break;
        case APP_CMD_GAINED_FOCUS:
            win32_set_window_active(true);
            bass_set_active(true);
            win32_set_sound_paused(false);
            break;
        case APP_CMD_LOST_FOCUS:
            win32_set_window_active(false);
            bass_set_active(false);
            win32_set_sound_paused(true);
            break;
        default:
            break;
    }
}

// Runs on the UI thread, the only place the system bars can be hidden from.
void zuma_create(ANativeActivity *activity, void *saved, size_t saved_size) {
    // The glue starts android_main on another thread before returning.
    g_activity = activity;
    if (pipe(g_keyboard_pipe) == 0)
        ALooper_addFd(ALooper_forThread(), g_keyboard_pipe[0], ALOOPER_POLL_CALLBACK,
                      ALOOPER_EVENT_INPUT, on_keyboard, NULL);
    ANativeActivity_onCreate(activity, saved, saved_size);
    JNIEnv *env = activity->env;
    jclass activity_class = (*env)->GetObjectClass(env, activity->clazz);
    jobject window = (*env)->CallObjectMethod(env, activity->clazz,
        (*env)->GetMethodID(env, activity_class, "getWindow", "()Landroid/view/Window;"));
    jclass window_class = (*env)->GetObjectClass(env, window);
    jobject view = (*env)->CallObjectMethod(env, window,
        (*env)->GetMethodID(env, window_class, "getDecorView", "()Landroid/view/View;"));
    jclass view_class = (*env)->GetObjectClass(env, view);
    // immersive sticky, fullscreen, hidden navigation, stable layout
    (*env)->CallVoidMethod(env, view,
        (*env)->GetMethodID(env, view_class, "setSystemUiVisibility", "(I)V"), 0x1706);
    ANativeActivity_setWindowFlags(activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);
}

void android_main(struct android_app *app) {
    static bool started;
    app->onAppCmd = on_command;
    app->onInputEvent = on_input;
    if (!started) {
        started = true;
        redirect_output();
        g_assets = app->activity->assetManager;
        snprintf(g_data, sizeof(g_data), "%s", app->activity->internalDataPath);
        mkdir(g_data, 0700);
        snprintf(aspect_path, sizeof(aspect_path), "%s/.original-aspect", g_data);
        original_aspect = access(aspect_path, F_OK) == 0;
        zvk_set_original_aspect(original_aspect);
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64u << 20);
        pthread_create(&thread, &attr, run_game, NULL);
        pthread_attr_destroy(&attr);
    }
    for (;;) {
        int events;
        struct android_poll_source *source;
        while (ALooper_pollOnce(-1, NULL, &events, (void **)&source) >= 0) {
            if (source) source->process(app, source);
            // The process holds one guest image, so a destroyed activity ends it.
            if (app->destroyRequested) _exit(0);
        }
    }
}
