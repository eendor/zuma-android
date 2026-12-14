// DirectDraw 7 and Direct3D 7 on the Vulkan renderer (zvk.c).
//
// Surface pixels live in guest memory. The two screen surfaces (primary and
// back buffer) also exist as the renderer's offscreen target; whichever side
// wrote last owns the picture, and it is copied across only when the other
// side needs it. Textures are uploaded when drawn after a change.
#include "com.h"
#include "recomp_runtime.h"
#include "zvk.h"

#include <android/log.h>
#include <stdlib.h>
#include <string.h>

void win32_set_input_window(uint32_t hwnd);

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "ddraw", __VA_ARGS__)

#define DD_OK            0u
#define DDERR_GENERIC    0x80004005u
#define DDERR_UNSUPPORTED 0x80004001u
#define DDERR_NOTFOUND   0x887600ffu

#define DDSD_CAPS            0x00000001u
#define DDSD_HEIGHT          0x00000002u
#define DDSD_WIDTH           0x00000004u
#define DDSD_PITCH           0x00000008u
#define DDSD_BACKBUFFERCOUNT 0x00000020u
#define DDSD_LPSURFACE       0x00000800u
#define DDSD_PIXELFORMAT     0x00001000u
#define DDSD_CKSRCBLT        0x00010000u
#define DDSCAPS_BACKBUFFER   0x00000004u
#define DDSCAPS_PRIMARY      0x00000200u
#define DDSCAPS_SYSTEMMEMORY 0x00000800u
#define DDSCAPS_TEXTURE      0x00001000u
#define DDSCAPS_3DDEVICE     0x00002000u
#define DDSCAPS_ZBUFFER      0x00020000u
#define DDBLT_COLORFILL      0x00000400u
#define DDBLT_KEYSRC         0x00008000u
#define DDPF_ALPHAPIXELS     0x00000001u
#define DDPF_RGB             0x00000040u

typedef struct {
    uint32_t bits, r, g, b, a;
} Format;

static const Format kX8R8G8B8 = { 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0 };
static const Format kA8R8G8B8 = { 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u };
static const Format kR5G6B5   = { 16, 0xF800u, 0x07E0u, 0x001Fu, 0 };
static const Format kA4R4G4B4 = { 16, 0x0F00u, 0x00F0u, 0x000Fu, 0xF000u };

typedef struct Surface {
    uint32_t object;
    uint32_t width, height, pitch, caps;
    uint32_t pixels;          // guest address
    Format format;
    bool has_key;
    uint32_t key;
    struct Surface *back;     // flip chain, owned
    ZvkTexture *texture;
    bool dirty;               // guest pixels newer than the texture
    bool lock_readonly;
} Surface;

static struct {
    uint32_t width, height, bits;
} g_mode = { 640, 480, 32 };

static bool g_gpu_owns_screen = true;
static Surface *g_screen;          // the surface last composed by the CPU
static ZvkTexture *g_screen_texture;
static uint32_t g_screen_texture_w, g_screen_texture_h;

static struct {
    uint32_t render[256];
    uint32_t stage[8][32];
    Surface *texture;
    uint32_t viewport[6];
    bool initialized;
} g_device;

static ComClass dd_class, dd1_class, surface_class, clipper_class, d3d_class, device_class;

static bool is_screen(const Surface *s) {
    return s->caps & (DDSCAPS_PRIMARY | DDSCAPS_BACKBUFFER | DDSCAPS_3DDEVICE);
}

// ---------------------------------------------------------------------------
// Pixel formats
// ---------------------------------------------------------------------------
static uint32_t expand(uint32_t value, uint32_t mask) {
    if (!mask) return 255;
    uint32_t shift = (uint32_t)__builtin_ctz(mask);
    uint32_t max = mask >> shift;
    return ((value & mask) >> shift) * 255u / max;
}

static uint32_t to_argb(const Format *f, uint32_t value) {
    if (f->bits == 32)
        return f->a ? value : value | 0xFF000000u;
    return expand(value, f->a) << 24 | expand(value, f->r) << 16 |
           expand(value, f->g) << 8 | expand(value, f->b);
}

static uint32_t reduce(uint32_t channel, uint32_t mask) {
    if (!mask) return 0;
    uint32_t shift = (uint32_t)__builtin_ctz(mask);
    return ((channel * (mask >> shift) + 127u) / 255u) << shift;
}

static uint32_t from_argb(const Format *f, uint32_t c) {
    if (f->bits == 32) return c;
    return reduce(c >> 24, f->a) | reduce((c >> 16) & 255, f->r) |
           reduce((c >> 8) & 255, f->g) | reduce(c & 255, f->b);
}

static inline uint8_t *row(const Surface *s, uint32_t y) {
    return (uint8_t *)guest_ptr(s->pixels) + (size_t)y * s->pitch;
}

static inline uint32_t get_pixel(const Surface *s, uint32_t x, uint32_t y) {
    return s->format.bits == 16 ? ((uint16_t *)row(s, y))[x] : ((uint32_t *)row(s, y))[x];
}

static inline void put_pixel(const Surface *s, uint32_t x, uint32_t y, uint32_t v) {
    if (s->format.bits == 16) ((uint16_t *)row(s, y))[x] = (uint16_t)v;
    else ((uint32_t *)row(s, y))[x] = v;
}

static uint32_t *surface_argb(const Surface *s) {
    uint32_t *out = malloc((size_t)s->width * s->height * 4u);
    if (s->format.bits == 32 && !s->has_key) {
        for (uint32_t y = 0; y < s->height; ++y)
            memcpy(out + y*s->width, row(s, y), s->width * 4u);
        if (!s->format.a)
            for (uint32_t i = 0; i < s->width*s->height; ++i) out[i] |= 0xff000000u;
        return out;
    }
    for (uint32_t y = 0; y < s->height; ++y)
        for (uint32_t x = 0; x < s->width; ++x) {
            uint32_t v = get_pixel(s, x, y);
            out[y * s->width + x] = s->has_key && v == s->key ? 0 : to_argb(&s->format, v);
        }
    return out;
}

// ---------------------------------------------------------------------------
// Screen ownership
// ---------------------------------------------------------------------------
static void quad(ZvkVertex *v, float l, float t, float r, float b,
                 float u0, float v0, float u1, float v1) {
    v[0] = (ZvkVertex){ l, t, u0, v0, 0xFFFFFFFFu };
    v[1] = (ZvkVertex){ r, t, u1, v0, 0xFFFFFFFFu };
    v[2] = (ZvkVertex){ l, b, u0, v1, 0xFFFFFFFFu };
    v[3] = (ZvkVertex){ r, b, u1, v1, 0xFFFFFFFFu };
}

// Before the GPU draws or presents: put the CPU's picture into the target.
static void gpu_takes_screen(void) {
    if (g_gpu_owns_screen) return;
    g_gpu_owns_screen = true;
    Surface *s = g_screen;
    if (!s) return;
    if (!g_screen_texture || g_screen_texture_w != s->width || g_screen_texture_h != s->height) {
        zvk_texture_destroy(g_screen_texture);
        g_screen_texture = zvk_texture_create(s->width, s->height);
        g_screen_texture_w = s->width;
        g_screen_texture_h = s->height;
    }
    uint32_t *argb = surface_argb(s);
    for (uint32_t i = 0; i < s->width * s->height; ++i) argb[i] |= 0xFF000000u;
    zvk_texture_upload(g_screen_texture, argb);
    free(argb);
    ZvkVertex v[4];
    quad(v, -0.5f, -0.5f, (float)s->width - 0.5f, (float)s->height - 0.5f, 0, 0, 1, 1);
    ZvkState state = { .texture = g_screen_texture, .topology = ZVK_STRIP };
    zvk_draw(&state, v, 4);
}

// Before the CPU touches a screen surface: fetch the GPU's picture.
static void cpu_takes_screen(Surface *s) {
    if (g_gpu_owns_screen) {
        uint32_t *argb = malloc((size_t)g_mode.width * g_mode.height * 4u);
        zvk_readback(argb);
        uint32_t w = s->width < g_mode.width ? s->width : g_mode.width;
        uint32_t h = s->height < g_mode.height ? s->height : g_mode.height;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
                put_pixel(s, x, y, from_argb(&s->format, argb[y * g_mode.width + x]));
        free(argb);
        g_gpu_owns_screen = false;
    }
    g_screen = s;
}

static void present(void) {
#ifdef ZUMA_REVENGE
    // The software renderer retains its back buffer after presentation.
    bool cpu_frame = !g_gpu_owns_screen && g_screen;
#endif
    gpu_takes_screen();
    zvk_present();
#ifdef ZUMA_REVENGE
    if (cpu_frame) g_gpu_owns_screen = false;
#endif
}

static ZvkTexture *surface_texture(Surface *s) {
    if (!s) return NULL;
    if (!s->texture) {
        s->texture = zvk_texture_create(s->width, s->height);
        s->dirty = true;
    }
    if (s->dirty) {
        uint32_t *argb = surface_argb(s);
        zvk_texture_upload(s->texture, argb);
        free(argb);
        s->dirty = false;
    }
    return s->texture;
}

// ---------------------------------------------------------------------------
// Surfaces
// ---------------------------------------------------------------------------
static void surface_destroy(void *impl, uint32_t object) {
    (void)object;
    Surface *s = impl;
    if (s->back) com_release(s->back->object);
    if (g_screen == s) g_screen = NULL;
    if (g_device.texture == s) g_device.texture = NULL;
    zvk_texture_destroy(s->texture);
    if (s->pixels) guest_free(s->pixels);
    free(s);
}

static Surface *surface_of(uint32_t object) {
    return object ? com_impl(object, &surface_class) : NULL;
}

static Surface *surface_new(uint32_t width, uint32_t height, uint32_t caps, Format format) {
    if (!width || !height || width > 4096 || height > 4096) return NULL;
    Surface *s = calloc(1, sizeof(*s));
    s->width = width;
    s->height = height;
    s->caps = caps;
    s->format = format;
    s->pitch = (width * (format.bits / 8u) + 7u) & ~7u;
    s->pixels = guest_alloc_zeroed(s->pitch * height);
    if (!s->pixels) { free(s); return NULL; }
    s->dirty = true;
    s->object = com_new(&surface_class, s);
    return s;
}

static void write_format(uint32_t at, const Format *f) {
    recomp_write32(at + 0, 32);
    recomp_write32(at + 4, DDPF_RGB | (f->a ? DDPF_ALPHAPIXELS : 0));
    recomp_write32(at + 8, 0);
    recomp_write32(at + 12, f->bits);
    recomp_write32(at + 16, f->r);
    recomp_write32(at + 20, f->g);
    recomp_write32(at + 24, f->b);
    recomp_write32(at + 28, f->a);
}

// DDSURFACEDESC (108 bytes) or DDSURFACEDESC2 (124), as the caller declared.
static void write_desc(uint32_t at, const Surface *s) {
    uint32_t size = recomp_read32(at) == 108 ? 108 : 124;
    memset(guest_ptr(at), 0, size);
    recomp_write32(at + 0, size);
    recomp_write32(at + 4, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH |
                   DDSD_PIXELFORMAT | DDSD_LPSURFACE | (s->has_key ? DDSD_CKSRCBLT : 0));
    recomp_write32(at + 8, s->height);
    recomp_write32(at + 12, s->width);
    recomp_write32(at + 16, s->pitch);
    recomp_write32(at + 36, s->pixels);
    recomp_write32(at + 64, s->key);
    recomp_write32(at + 68, s->key);
    write_format(at + 72, &s->format);
    recomp_write32(at + 104, s->caps);
}

typedef struct { int32_t l, t, r, b; } Rect;

static Rect read_rect(uint32_t at, const Surface *s) {
    Rect r = { 0, 0, (int32_t)s->width, (int32_t)s->height };
    if (at) memcpy(&r, guest_ptr(at), sizeof(r));
    return r;
}

static void blit(Surface *dst, Rect d, Surface *src, Rect s, bool keyed) {
    int32_t dw = d.r - d.l, dh = d.b - d.t, sw = s.r - s.l, sh = s.b - s.t;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    bool same = !memcmp(&dst->format, &src->format, sizeof(Format));
    if (same && !keyed && src != dst && dw == sw && dh == sh &&
        d.l >= 0 && d.t >= 0 && s.l >= 0 && s.t >= 0 &&
        d.r <= (int32_t)dst->width && d.b <= (int32_t)dst->height &&
        s.r <= (int32_t)src->width && s.b <= (int32_t)src->height) {
        int bpp = src->format.bits == 16 ? 2 : 4;
        for (int y = 0; y < dh; ++y)
            memcpy(row(dst,d.t+y) + d.l*bpp, row(src,s.t+y) + s.l*bpp, dw*bpp);
        return;
    }
    for (int32_t y = d.t < 0 ? -d.t : 0; y < dh && d.t + y < (int32_t)dst->height; ++y) {
        int32_t sy = s.t + (int32_t)((int64_t)y * sh / dh);
        if (sy < 0 || sy >= (int32_t)src->height) continue;
        for (int32_t x = d.l < 0 ? -d.l : 0; x < dw && d.l + x < (int32_t)dst->width; ++x) {
            int32_t sx = s.l + (int32_t)((int64_t)x * sw / dw);
            if (sx < 0 || sx >= (int32_t)src->width) continue;
            uint32_t v = get_pixel(src, sx, sy);
            if (keyed && v == src->key) continue;
            if (!same) v = from_argb(&dst->format, to_argb(&src->format, v));
            put_pixel(dst, d.l + x, d.t + y, v);
        }
    }
}

// Blt and BltFast after their arguments are decoded. src is NULL for a fill.
static void transfer(Surface *dst, Rect d, Surface *src, Rect s, bool keyed, uint32_t fill) {
    bool to_primary = dst->caps & DDSCAPS_PRIMARY;
    if (src && is_screen(src)) {
        // Back buffer to primary is how a windowed game presents.
        if (to_primary) { present(); return; }
        cpu_takes_screen(src);
    }
    if (is_screen(dst)) {
        if (!src && g_gpu_owns_screen) {
            int32_t area[4] = { d.l, d.t, d.r, d.b };
            zvk_clear(area, to_argb(&dst->format, fill));
            if (to_primary) zvk_present();
            return;
        }
        cpu_takes_screen(dst);
    }
    if (src) {
        blit(dst, d, src, s, keyed && src->has_key);
    } else {
        for (int32_t y = d.t < 0 ? 0 : d.t; y < d.b && y < (int32_t)dst->height; ++y)
            for (int32_t x = d.l < 0 ? 0 : d.l; x < d.r && x < (int32_t)dst->width; ++x)
                put_pixel(dst, x, y, fill);
    }
    dst->dirty = true;
    if (to_primary) present();
}

COM_METHOD(Surface, AddAttachedSurface) { return_stdcall(cpu, DD_OK, 2); }

COM_METHOD(Surface, Blt) {
    Surface *dst = surface_of(ARG32(0)), *src = surface_of(ARG32(2));
    uint32_t flags = ARG32(4), fx = ARG32(5);
    if (dst) {
        Rect d = read_rect(ARG32(1), dst);
        if (src)
            transfer(dst, d, src, read_rect(ARG32(3), src), flags & DDBLT_KEYSRC, 0);
        else if ((flags & DDBLT_COLORFILL) && fx)
            transfer(dst, d, NULL, d, false, recomp_read32(fx + 80));
    }
    return_stdcall(cpu, DD_OK, 6);
}

COM_METHOD(Surface, BltFast) {
    Surface *dst = surface_of(ARG32(0)), *src = surface_of(ARG32(3));
    if (dst && src) {
        Rect s = read_rect(ARG32(4), src);
        int32_t x = (int32_t)ARG32(1), y = (int32_t)ARG32(2);
        Rect d = { x, y, x + s.r - s.l, y + s.b - s.t };
        transfer(dst, d, src, s, ARG32(5) & 1u, 0);
    }
    return_stdcall(cpu, DD_OK, 6);
}

COM_METHOD(Surface, Flip) {
    present();
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Surface, GetAttachedSurface) {
    Surface *s = surface_of(ARG32(0));
    uint32_t caps = ARG32(1) ? recomp_read32(ARG32(1)) : 0, out = ARG32(2);
    Surface *found = s && !(caps & DDSCAPS_ZBUFFER) ? s->back : NULL;
    if (found) com_add_ref(found->object);
    recomp_write32(out, found ? found->object : 0);
    return_stdcall(cpu, found ? DD_OK : DDERR_NOTFOUND, 3);
}

COM_METHOD(Surface, GetCaps) {
    Surface *s = surface_of(ARG32(0));
    memset(guest_ptr(ARG32(1)), 0, 16);
    recomp_write32(ARG32(1), s ? s->caps : 0);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Surface, GetColorKey) {
    Surface *s = surface_of(ARG32(0));
    recomp_write32(ARG32(2), s ? s->key : 0);
    recomp_write32(ARG32(2) + 4, s ? s->key : 0);
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Surface, GetDC) {
    recomp_write32(ARG32(1), 0x00050002u);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Surface, GetPixelFormat) {
    Surface *s = surface_of(ARG32(0));
    if (s) write_format(ARG32(1), &s->format);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Surface, GetSurfaceDesc) {
    Surface *s = surface_of(ARG32(0));
    if (s) write_desc(ARG32(1), s);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Surface, Lock) {
    Surface *s = surface_of(ARG32(0));
    uint32_t area = ARG32(1), desc = ARG32(2), flags = ARG32(3);
    if (!s || !desc) { return_stdcall(cpu, DDERR_GENERIC, 5); return; }
    // The game locks and at once unlocks the back buffer each frame only to
    // wait for the card (the site returns to 0x403106). Reading the picture
    // back for it would stall every frame.
    bool sync_only = (flags & 0x10u) && recomp_read32(cpu->esp) == 0x403106u;
#ifdef ZUMA_REVENGE
    sync_only = false;
#endif
    if (is_screen(s) && !sync_only) cpu_takes_screen(s);
    s->lock_readonly = flags & 0x10u;   // DDLOCK_READONLY
    write_desc(desc, s);
    if (area) {
        Rect r = read_rect(area, s);
        recomp_write32(desc + 36, s->pixels + (uint32_t)r.t * s->pitch +
                       (uint32_t)r.l * (s->format.bits / 8u));
    }
    return_stdcall(cpu, DD_OK, 5);
}

COM_METHOD(Surface, Unlock) {
    Surface *s = surface_of(ARG32(0));
    if (s && !s->lock_readonly) {
        s->dirty = true;
        if (s->caps & DDSCAPS_PRIMARY) present();
    }
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Surface, SetColorKey) {
    Surface *s = surface_of(ARG32(0));
    uint32_t key = ARG32(2);
    if (s) {
        s->has_key = key != 0;
        s->key = key ? recomp_read32(key) : 0;
        s->dirty = true;
    }
    return_stdcall(cpu, DD_OK, 3);
}

#define SURFACE_OK(name, argc) \
    COM_METHOD(Surface, name) { return_stdcall(cpu, DD_OK, argc); }
#define SURFACE_NO(name, argc) \
    COM_METHOD(Surface, name) { LOG("Surface::" #name); return_stdcall(cpu, DDERR_UNSUPPORTED, argc); }

SURFACE_NO(AddOverlayDirtyRect, 2)
SURFACE_NO(BltBatch, 4)
SURFACE_OK(DeleteAttachedSurface, 3)
SURFACE_NO(EnumAttachedSurfaces, 3)
SURFACE_NO(EnumOverlayZOrders, 4)
SURFACE_OK(GetBltStatus, 2)
SURFACE_NO(GetClipper, 2)
SURFACE_OK(GetFlipStatus, 2)
SURFACE_NO(GetOverlayPosition, 3)
SURFACE_NO(GetPalette, 2)
SURFACE_OK(Initialize, 3)
SURFACE_OK(IsLost, 1)
SURFACE_OK(ReleaseDC, 2)
SURFACE_OK(Restore, 1)
SURFACE_OK(SetClipper, 2)
SURFACE_NO(SetOverlayPosition, 3)
SURFACE_OK(SetPalette, 2)
SURFACE_NO(UpdateOverlay, 6)
SURFACE_NO(UpdateOverlayDisplay, 2)
SURFACE_NO(UpdateOverlayZOrder, 3)
SURFACE_NO(GetDDInterface, 2)
SURFACE_OK(PageLock, 2)
SURFACE_OK(PageUnlock, 2)
SURFACE_NO(SetSurfaceDesc, 3)
SURFACE_NO(SetPrivateData, 5)
SURFACE_NO(GetPrivateData, 4)
SURFACE_NO(FreePrivateData, 2)
SURFACE_NO(GetUniquenessValue, 2)
SURFACE_NO(ChangeUniquenessValue, 1)
SURFACE_OK(SetPriority, 2)
SURFACE_OK(GetPriority, 2)
SURFACE_OK(SetLOD, 2)
SURFACE_OK(GetLOD, 2)

static const RecompFn surface_methods[] = {
    com_QueryInterface, com_AddRef, com_Release,
    Surface_AddAttachedSurface, Surface_AddOverlayDirtyRect, Surface_Blt, Surface_BltBatch,
    Surface_BltFast, Surface_DeleteAttachedSurface, Surface_EnumAttachedSurfaces,
    Surface_EnumOverlayZOrders, Surface_Flip, Surface_GetAttachedSurface, Surface_GetBltStatus,
    Surface_GetCaps, Surface_GetClipper, Surface_GetColorKey, Surface_GetDC,
    Surface_GetFlipStatus, Surface_GetOverlayPosition, Surface_GetPalette,
    Surface_GetPixelFormat, Surface_GetSurfaceDesc, Surface_Initialize, Surface_IsLost,
    Surface_Lock, Surface_ReleaseDC, Surface_Restore, Surface_SetClipper, Surface_SetColorKey,
    Surface_SetOverlayPosition, Surface_SetPalette, Surface_Unlock, Surface_UpdateOverlay,
    Surface_UpdateOverlayDisplay, Surface_UpdateOverlayZOrder, Surface_GetDDInterface,
    Surface_PageLock, Surface_PageUnlock, Surface_SetSurfaceDesc, Surface_SetPrivateData,
    Surface_GetPrivateData, Surface_FreePrivateData, Surface_GetUniquenessValue,
    Surface_ChangeUniquenessValue, Surface_SetPriority, Surface_GetPriority, Surface_SetLOD,
    Surface_GetLOD };

static const ComGuid kIID_Surface7 = {
    0x06675a80, 0x3b9b, 0x11d2, { 0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b } };
// The older interfaces share this vtable's leading slots and descriptor layout.
static const ComGuid kIID_Surface1 = {
    0x6c14db81, 0xa733, 0x11ce, { 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60 } };
static const ComGuid *const surface_iids[] = { &kIID_Surface7, &kIID_Surface1, NULL };
static ComClass surface_class = {
    "IDirectDrawSurface7", surface_methods,
    sizeof(surface_methods) / sizeof(surface_methods[0]), surface_iids, surface_destroy, 0 };

// ---------------------------------------------------------------------------
// Clipper: there is one fullscreen window, so clipping has nothing to do.
// ---------------------------------------------------------------------------
#define CLIPPER(name, argc) \
    COM_METHOD(Clipper, name) { return_stdcall(cpu, DD_OK, argc); }
CLIPPER(GetClipList, 4)
CLIPPER(GetHWnd, 2)
CLIPPER(Initialize, 3)
CLIPPER(IsClipListChanged, 2)
CLIPPER(SetClipList, 3)
CLIPPER(SetHWnd, 3)
static const RecompFn clipper_methods[] = {
    com_QueryInterface, com_AddRef, com_Release, Clipper_GetClipList, Clipper_GetHWnd,
    Clipper_Initialize, Clipper_IsClipListChanged, Clipper_SetClipList, Clipper_SetHWnd };
static const ComGuid *const no_iids[] = { NULL };
static void nothing_destroy(void *impl, uint32_t object) { (void)impl; (void)object; }
static ComClass clipper_class = {
    "IDirectDrawClipper", clipper_methods, 9, no_iids, nothing_destroy, 0 };

// ---------------------------------------------------------------------------
// Direct3D 7 device
// ---------------------------------------------------------------------------
static void device_reset(void) {
    memset(&g_device, 0, sizeof(g_device));
    g_device.render[19] = 2;    // SRCBLEND = ONE
    g_device.render[20] = 1;    // DESTBLEND = ZERO
    for (int i = 0; i < 8; ++i) {
        g_device.stage[i][12] = 1;   // ADDRESS = WRAP
        g_device.stage[i][13] = 1;
        g_device.stage[i][14] = 1;
        g_device.stage[i][16] = 1;   // MAGFILTER = POINT
    }
    g_device.viewport[2] = g_mode.width;
    g_device.viewport[3] = g_mode.height;
}

COM_METHOD(Device, GetCaps) {
    uint32_t at = ARG32(1);
    memset(guest_ptr(at), 0, 236);      // D3DDEVICEDESC7
    recomp_write32(at + 0, 0x000FFFFFu);
    for (uint32_t prim = 4; prim <= 60; prim += 56) {
        recomp_write32(at + prim, 56);
        for (uint32_t o = 4; o < 56; o += 4) recomp_write32(at + prim + o, 0xFFFFFFFFu);
        recomp_write32(at + prim + 32, 0xFFFFFFFFu & ~0x22u);  // no POW2 or SQUAREONLY
    }
    recomp_write32(at + 116, 0x500u);   // 16 and 32 bit targets
    recomp_write32(at + 120, 0x400u);
    recomp_write32(at + 124, 1);
    recomp_write32(at + 128, 1);
    recomp_write32(at + 132, 2048);
    recomp_write32(at + 136, 2048);
    recomp_write32(at + 140, 2048);
    recomp_write32(at + 144, 2048);
    recomp_write32(at + 148, 16);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Device, EnumTextureFormats) {
    uint32_t callback = ARG32(1), context = ARG32(2);
    const Format *formats[] = { &kA8R8G8B8, &kX8R8G8B8, &kA4R4G4B4, &kR5G6B5 };
    uint32_t scratch = guest_alloc_zeroed(32);
    for (int i = 0; i < 4; ++i) {
        write_format(scratch, formats[i]);
        uint32_t args[] = { scratch, context };
        if (!recomp_call_guest(cpu, callback, 2, args)) break;
    }
    guest_free(scratch);
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Device, BeginScene) { return_stdcall(cpu, DD_OK, 1); }
COM_METHOD(Device, EndScene)   { return_stdcall(cpu, DD_OK, 1); }

COM_METHOD(Device, Clear) {
    uint32_t count = ARG32(1), rects = ARG32(2), flags = ARG32(3), color = ARG32(4);
    if (flags & 1u) {       // D3DCLEAR_TARGET
        gpu_takes_screen();
        if (!count) zvk_clear(NULL, color);
        for (uint32_t i = 0; i < count; ++i) zvk_clear(guest_ptr(rects + 16 * i), color);
    }
    return_stdcall(cpu, DD_OK, 7);
}

COM_METHOD(Device, SetViewport) {
    memcpy(g_device.viewport, guest_ptr(ARG32(1)), sizeof(g_device.viewport));
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Device, GetViewport) {
    memcpy(guest_ptr(ARG32(1)), g_device.viewport, sizeof(g_device.viewport));
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(Device, SetRenderState) {
    if (ARG32(1) < 256) g_device.render[ARG32(1)] = ARG32(2);
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Device, GetRenderState) {
    recomp_write32(ARG32(2), ARG32(1) < 256 ? g_device.render[ARG32(1)] : 0);
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Device, SetTexture) {
    if (ARG32(1) == 0) g_device.texture = surface_of(ARG32(2));
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Device, SetTextureStageState) {
    if (ARG32(1) < 8 && ARG32(2) < 32) g_device.stage[ARG32(1)][ARG32(2)] = ARG32(3);
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(Device, GetTextureStageState) {
    uint32_t value = ARG32(1) < 8 && ARG32(2) < 32 ? g_device.stage[ARG32(1)][ARG32(2)] : 0;
    recomp_write32(ARG32(3), value);
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(Device, ValidateDevice) {
    recomp_write32(ARG32(1), 1);
    return_stdcall(cpu, DD_OK, 2);
}

// Only pre-transformed vertices (D3DFVF_XYZRHW) reach the screen: a 2D game
// does its own transforms.
static void draw(uint32_t type, uint32_t fvf, uint32_t vertices, uint32_t count) {
    static const ZvkTopology topologies[] = {
        ZVK_LINES, ZVK_LINES, ZVK_LINES, ZVK_LINE_STRIP, ZVK_TRIANGLES, ZVK_STRIP, ZVK_FAN };
    if (type < 2 || type > 6 || (fvf & 0x00Eu) != 0x004u || !count || count > 0x10000u) {
        static bool reported;
        if (!reported) LOG("unsupported draw: type %u fvf %#x count %u", type, fvf, count);
        reported = true;
        return;
    }
    uint32_t stride = 16, color_at = 0, texcoord_at = 0;
    if (fvf & 0x010u) stride += 12;                          // normal
    if (fvf & 0x040u) { color_at = stride; stride += 4; }    // diffuse
    if (fvf & 0x080u) stride += 4;                           // specular
    uint32_t sets = (fvf >> 8) & 15u;
    if (sets) { texcoord_at = stride; stride += 8 * sets; }

    ZvkVertex local[64];
    ZvkVertex *out = count <= 64 ? local : malloc(count * sizeof(*out));
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *in = guest_ptr(vertices + i * stride);
        memcpy(&out[i].x, in, 8);
        out[i].argb = 0xFFFFFFFFu;
        if (color_at) memcpy(&out[i].argb, in + color_at, 4);
        out[i].u = out[i].v = 0;
        if (texcoord_at) memcpy(&out[i].u, in + texcoord_at, 8);
    }
    gpu_takes_screen();
    ZvkState state = {
        .texture = surface_texture(g_device.texture),
        .topology = topologies[type],
        .blend = g_device.render[27] != 0,
        .src_blend = g_device.render[19],
        .dst_blend = g_device.render[20],
        .linear = g_device.stage[0][16] >= 2,
        .wrap = g_device.stage[0][12] == 1,
    };
    zvk_draw(&state, out, count);
    if (out != local) free(out);
}

COM_METHOD(Device, DrawPrimitive) {
    draw(ARG32(1), ARG32(2), ARG32(3), ARG32(4));
    return_stdcall(cpu, DD_OK, 6);
}

COM_METHOD(Device, DrawIndexedPrimitive) {
    uint32_t type = ARG32(1), fvf = ARG32(2), vertices = ARG32(3);
    uint32_t indices = ARG32(5), count = ARG32(6);
    uint32_t stride = 16 + ((fvf & 0x10u) ? 12 : 0) + ((fvf & 0x40u) ? 4 : 0) +
                      ((fvf & 0x80u) ? 4 : 0) + 8 * ((fvf >> 8) & 15u);
    if (count && count <= 0x10000u) {
        uint32_t expanded = guest_alloc(count * stride);
        for (uint32_t i = 0; i < count; ++i)
            memcpy(guest_ptr(expanded + i * stride),
                   guest_ptr(vertices + recomp_read16(indices + 2 * i) * stride), stride);
        draw(type, fvf, expanded, count);
        guest_free(expanded);
    }
    return_stdcall(cpu, DD_OK, 8);
}

#define DEVICE_OK(name, argc) \
    COM_METHOD(Device, name) { return_stdcall(cpu, DD_OK, argc); }
#define DEVICE_NO(name, argc) \
    COM_METHOD(Device, name) { LOG("Device::" #name); return_stdcall(cpu, DDERR_UNSUPPORTED, argc); }

DEVICE_NO(GetDirect3D, 2)
DEVICE_OK(SetRenderTarget, 3)
DEVICE_NO(GetRenderTarget, 2)
DEVICE_OK(SetTransform, 3)
DEVICE_NO(GetTransform, 3)
DEVICE_OK(MultiplyTransform, 3)
DEVICE_OK(SetMaterial, 2)
DEVICE_NO(GetMaterial, 2)
DEVICE_OK(SetLight, 3)
DEVICE_NO(GetLight, 3)
DEVICE_OK(BeginStateBlock, 1)
DEVICE_NO(EndStateBlock, 2)
DEVICE_OK(PreLoad, 2)
DEVICE_OK(SetClipStatus, 2)
DEVICE_NO(GetClipStatus, 2)
DEVICE_NO(DrawPrimitiveStrided, 6)
DEVICE_NO(DrawIndexedPrimitiveStrided, 8)
DEVICE_NO(DrawPrimitiveVB, 6)
DEVICE_NO(DrawIndexedPrimitiveVB, 8)
DEVICE_NO(ComputeSphereVisibility, 6)
DEVICE_NO(GetTexture, 3)
DEVICE_OK(ApplyStateBlock, 2)
DEVICE_OK(CaptureStateBlock, 2)
DEVICE_OK(DeleteStateBlock, 2)
DEVICE_NO(CreateStateBlock, 3)
DEVICE_NO(Load, 6)
DEVICE_OK(LightEnable, 3)
DEVICE_NO(GetLightEnable, 3)
DEVICE_OK(SetClipPlane, 3)
DEVICE_NO(GetClipPlane, 3)
DEVICE_NO(GetInfo, 4)

static const RecompFn device_methods[] = {
    com_QueryInterface, com_AddRef, com_Release,
    Device_GetCaps, Device_EnumTextureFormats, Device_BeginScene, Device_EndScene,
    Device_GetDirect3D, Device_SetRenderTarget, Device_GetRenderTarget, Device_Clear,
    Device_SetTransform, Device_GetTransform, Device_SetViewport, Device_MultiplyTransform,
    Device_GetViewport, Device_SetMaterial, Device_GetMaterial, Device_SetLight,
    Device_GetLight, Device_SetRenderState, Device_GetRenderState, Device_BeginStateBlock,
    Device_EndStateBlock, Device_PreLoad, Device_DrawPrimitive, Device_DrawIndexedPrimitive,
    Device_SetClipStatus, Device_GetClipStatus, Device_DrawPrimitiveStrided,
    Device_DrawIndexedPrimitiveStrided, Device_DrawPrimitiveVB, Device_DrawIndexedPrimitiveVB,
    Device_ComputeSphereVisibility, Device_GetTexture, Device_SetTexture,
    Device_GetTextureStageState, Device_SetTextureStageState, Device_ValidateDevice,
    Device_ApplyStateBlock, Device_CaptureStateBlock, Device_DeleteStateBlock,
    Device_CreateStateBlock, Device_Load, Device_LightEnable, Device_GetLightEnable,
    Device_SetClipPlane, Device_GetClipPlane, Device_GetInfo };
static ComClass device_class = {
    "IDirect3DDevice7", device_methods,
    sizeof(device_methods) / sizeof(device_methods[0]), no_iids, nothing_destroy, 0 };

// ---------------------------------------------------------------------------
// IDirect3D7
// ---------------------------------------------------------------------------
COM_METHOD(Direct3D, EnumDevices) {
    LOG("Direct3D::EnumDevices");
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(Direct3D, CreateDevice) {
    uint32_t out = ARG32(3);
    device_reset();
    recomp_write32(out, com_new(&device_class, &g_device));
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(Direct3D, CreateVertexBuffer) {
    LOG("Direct3D::CreateVertexBuffer");
    return_stdcall(cpu, DDERR_UNSUPPORTED, 4);
}
COM_METHOD(Direct3D, EnumZBufferFormats) { return_stdcall(cpu, DD_OK, 4); }
COM_METHOD(Direct3D, EvictManagedTextures) { return_stdcall(cpu, DD_OK, 1); }

static const RecompFn d3d_methods[] = {
    com_QueryInterface, com_AddRef, com_Release, Direct3D_EnumDevices, Direct3D_CreateDevice,
    Direct3D_CreateVertexBuffer, Direct3D_EnumZBufferFormats, Direct3D_EvictManagedTextures };
static ComClass d3d_class = { "IDirect3D7", d3d_methods, 8, no_iids, nothing_destroy, 0 };

// ---------------------------------------------------------------------------
// IDirectDraw7
// ---------------------------------------------------------------------------
static const ComGuid kIID_Direct3D7 = {
    0xf5049e77, 0x4861, 0x11d2, { 0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8 } };
static ComClass dd2_class;
static const ComGuid kIID_DirectDraw2 = {
    0xb3a6f3e0, 0x2b43, 0x11cf, { 0xa2, 0xde, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56 } };
static const ComGuid kIID_DirectDraw7 = {
    0x15e65ec0, 0x3b9c, 0x11d2, { 0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b } };

COM_METHOD(DirectDraw, QueryInterface) {
    uint32_t self = ARG32(0), riid = ARG32(1), out = ARG32(2);
    uint32_t object = 0;
    if (com_guid_equals(riid, &kIID_Direct3D7)) {
        object = com_new(&d3d_class, &g_device);
    } else if (com_guid_equals(riid, &kIID_DirectDraw2)) {
        object = com_new(&dd2_class, &g_device);
    } else if (com_guid_equals(riid, &kIID_DirectDraw7)) {
        com_add_ref(self);
        object = self;
    } else {
        object = com_new(&dd1_class, &g_device);
    }
    recomp_write32(out, object);
    return_stdcall(cpu, object ? DD_OK : E_NOINTERFACE, 3);
}

COM_METHOD(DirectDraw, CreateClipper) {
    recomp_write32(ARG32(2), com_new(&clipper_class, &g_device));
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(DirectDraw, CreateSurface) {
    uint32_t desc = ARG32(1), out = ARG32(2);
    uint32_t flags = recomp_read32(desc + 4);
    uint32_t caps = (flags & DDSD_CAPS) ? recomp_read32(desc + 104) : 0;
    Format format = g_mode.bits == 16 ? kR5G6B5 : kX8R8G8B8;
    if (flags & DDSD_PIXELFORMAT) {
        uint32_t at = desc + 72;
        uint32_t bits = recomp_read32(at + 12);
        if (bits == 16 || bits == 32)
            format = (Format){ bits, recomp_read32(at + 16), recomp_read32(at + 20),
                               recomp_read32(at + 24),
                               (recomp_read32(at + 4) & DDPF_ALPHAPIXELS)
                                   ? recomp_read32(at + 28) : 0 };
    }
    uint32_t width = (flags & DDSD_WIDTH) ? recomp_read32(desc + 12) : g_mode.width;
    uint32_t height = (flags & DDSD_HEIGHT) ? recomp_read32(desc + 8) : g_mode.height;
    Surface *s = surface_new(width, height, caps, format);
    if (!s) { recomp_write32(out, 0); return_stdcall(cpu, DDERR_GENERIC, 4); return; }
    if ((caps & DDSCAPS_PRIMARY) && (flags & DDSD_BACKBUFFERCOUNT) && recomp_read32(desc + 20))
        s->back = surface_new(width, height,
                              DDSCAPS_BACKBUFFER | (caps & DDSCAPS_3DDEVICE), format);
    if (flags & DDSD_CKSRCBLT) {
        s->has_key = true;
        s->key = recomp_read32(desc + 64);
    }
    recomp_write32(out, s->object);
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(DirectDraw, DuplicateSurface) {
    return_stdcall(cpu, DDERR_UNSUPPORTED, 3);
}

COM_METHOD(DirectDraw, EnumDisplayModes) {
    uint32_t context = ARG32(3), callback = ARG32(4);
    static const uint32_t sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 } };
    uint32_t desc = guest_alloc_zeroed(124);
    for (int i = 0; i < 6; ++i) {
        uint32_t bits = i < 3 ? 16 : 32;
        memset(guest_ptr(desc), 0, 124);
        recomp_write32(desc, 124);
        recomp_write32(desc + 4, DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | 0x40000u);
        recomp_write32(desc + 8, sizes[i % 3][1]);
        recomp_write32(desc + 12, sizes[i % 3][0]);
        recomp_write32(desc + 24, 60);
        write_format(desc + 72, bits == 16 ? &kR5G6B5 : &kX8R8G8B8);
        uint32_t args[] = { desc, context };
        if (!recomp_call_guest(cpu, callback, 2, args)) break;
    }
    guest_free(desc);
    return_stdcall(cpu, DD_OK, 5);
}

static void write_caps(uint32_t at) {
    if (!at) return;
    uint32_t size = recomp_read32(at);
    if (size < 16 || size > 380) size = 380;
    memset(guest_ptr(at + 4), 0, size - 4);
    recomp_write32(at + 4, 0x04408041u);   // 3D, blt, stretch, colour fill, colour key
    recomp_write32(at + 8, 0x00080000u);   // can render windowed
    if (size >= 68) {
        recomp_write32(at + 60, 64u << 20);
        recomp_write32(at + 64, 64u << 20);
    }
}

COM_METHOD(DirectDraw, GetCaps) {
    write_caps(ARG32(1));
    write_caps(ARG32(2));
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(DirectDraw, GetDisplayMode) {
    uint32_t at = ARG32(1);
    memset(guest_ptr(at), 0, 108);
    recomp_write32(at, recomp_read32(at) ? recomp_read32(at) : 124);
    recomp_write32(at + 4, DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | 0x40000u);
    recomp_write32(at + 8, g_mode.height);
    recomp_write32(at + 12, g_mode.width);
    recomp_write32(at + 16, g_mode.width * g_mode.bits / 8u);
    recomp_write32(at + 24, 60);
    write_format(at + 72, g_mode.bits == 16 ? &kR5G6B5 : &kX8R8G8B8);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(DirectDraw, GetAvailableVidMem) {
    if (ARG32(2)) recomp_write32(ARG32(2), 128u << 20);
    if (ARG32(3)) recomp_write32(ARG32(3), 128u << 20);
    return_stdcall(cpu, DD_OK, 4);
}

COM_METHOD(DirectDraw, SetDisplayMode) {
    g_mode.width = ARG32(1);
    g_mode.height = ARG32(2);
    g_mode.bits = ARG32(3) == 16 ? 16 : 32;
    LOG("display mode %ux%ux%u", g_mode.width, g_mode.height, g_mode.bits);
    zvk_set_logical_size(g_mode.width, g_mode.height);
    return_stdcall(cpu, DD_OK, 6);
}

// IDirectDraw (version 1) takes no refresh rate or flags.
COM_METHOD(DirectDraw, SetDisplayMode1) {
    g_mode.width = ARG32(1);
    g_mode.height = ARG32(2);
    g_mode.bits = ARG32(3) == 16 ? 16 : 32;
    LOG("display mode %ux%ux%u", g_mode.width, g_mode.height, g_mode.bits);
    zvk_set_logical_size(g_mode.width, g_mode.height);
    return_stdcall(cpu, DD_OK, 4);
}

// The window the game hands DirectDraw is the one it takes input on.
COM_METHOD(DirectDraw, SetCooperativeLevel) {
    win32_set_input_window(ARG32(1));
    return_stdcall(cpu, DD_OK, 3);
}

COM_METHOD(DirectDraw, GetMonitorFrequency) {
    recomp_write32(ARG32(1), 60);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(DirectDraw, GetScanLine) {
    recomp_write32(ARG32(1), 0);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(DirectDraw, GetVerticalBlankStatus) {
    static uint32_t phase;
    recomp_write32(ARG32(1), ++phase & 1u);
    return_stdcall(cpu, DD_OK, 2);
}

COM_METHOD(DirectDraw, GetDeviceIdentifier) {
    memset(guest_ptr(ARG32(1)), 0, 1072);
    // The game enables 3D only for driver names it recognises.
    memcpy(guest_ptr(ARG32(1)), "nvidia-compatible vulkan", 25);
    memcpy(guest_ptr(ARG32(1) + 512), "nvidia-compatible Vulkan", 25);
    return_stdcall(cpu, DD_OK, 3);
}

#define DD_OK_METHOD(name, argc) \
    COM_METHOD(DirectDraw, name) { return_stdcall(cpu, DD_OK, argc); }
#define DD_NO_METHOD(name, argc) \
    COM_METHOD(DirectDraw, name) { LOG("DirectDraw::" #name); return_stdcall(cpu, DDERR_UNSUPPORTED, argc); }

DD_OK_METHOD(Compact, 1)
DD_NO_METHOD(CreatePalette, 5)
DD_NO_METHOD(EnumSurfaces, 5)
DD_OK_METHOD(FlipToGDISurface, 1)
DD_NO_METHOD(GetFourCCCodes, 3)
DD_NO_METHOD(GetGDISurface, 2)
DD_OK_METHOD(Initialize, 2)
DD_OK_METHOD(RestoreDisplayMode, 1)
DD_OK_METHOD(WaitForVerticalBlank, 3)
DD_NO_METHOD(GetSurfaceFromDC, 3)
DD_OK_METHOD(RestoreAllSurfaces, 1)
DD_OK_METHOD(TestCooperativeLevel, 1)
DD_NO_METHOD(StartModeTest, 4)
DD_NO_METHOD(EvaluateMode, 3)

static const RecompFn dd_methods[] = {
    DirectDraw_QueryInterface, com_AddRef, com_Release, DirectDraw_Compact,
    DirectDraw_CreateClipper, DirectDraw_CreatePalette, DirectDraw_CreateSurface,
    DirectDraw_DuplicateSurface, DirectDraw_EnumDisplayModes, DirectDraw_EnumSurfaces,
    DirectDraw_FlipToGDISurface, DirectDraw_GetCaps, DirectDraw_GetDisplayMode,
    DirectDraw_GetFourCCCodes, DirectDraw_GetGDISurface, DirectDraw_GetMonitorFrequency,
    DirectDraw_GetScanLine, DirectDraw_GetVerticalBlankStatus, DirectDraw_Initialize,
    DirectDraw_RestoreDisplayMode, DirectDraw_SetCooperativeLevel, DirectDraw_SetDisplayMode,
    DirectDraw_WaitForVerticalBlank, DirectDraw_GetAvailableVidMem, DirectDraw_GetSurfaceFromDC,
    DirectDraw_RestoreAllSurfaces, DirectDraw_TestCooperativeLevel,
    DirectDraw_GetDeviceIdentifier, DirectDraw_StartModeTest, DirectDraw_EvaluateMode };
static ComClass dd_class = {
    "IDirectDraw7", dd_methods, sizeof(dd_methods) / sizeof(dd_methods[0]),
    no_iids, nothing_destroy, 0 };

// Version 2 adds GetAvailableVidMem and uses the five-argument SetDisplayMode.
static ComClass dd2_class = { "IDirectDraw2", dd_methods, 24, no_iids, nothing_destroy, 0 };
// The first 23 slots of IDirectDraw7, except SetDisplayMode.
static const RecompFn dd1_methods[] = {
    DirectDraw_QueryInterface, com_AddRef, com_Release, DirectDraw_Compact,
    DirectDraw_CreateClipper, DirectDraw_CreatePalette, DirectDraw_CreateSurface,
    DirectDraw_DuplicateSurface, DirectDraw_EnumDisplayModes, DirectDraw_EnumSurfaces,
    DirectDraw_FlipToGDISurface, DirectDraw_GetCaps, DirectDraw_GetDisplayMode,
    DirectDraw_GetFourCCCodes, DirectDraw_GetGDISurface, DirectDraw_GetMonitorFrequency,
    DirectDraw_GetScanLine, DirectDraw_GetVerticalBlankStatus, DirectDraw_Initialize,
    DirectDraw_RestoreDisplayMode, DirectDraw_SetCooperativeLevel, DirectDraw_SetDisplayMode1,
    DirectDraw_WaitForVerticalBlank };
static ComClass dd1_class = { "IDirectDraw", dd1_methods, 23, no_iids, nothing_destroy, 0 };

WIN32_IMPORT(ddraw, DirectDrawCreate) {
    recomp_write32(ARG32(1), com_new(&dd1_class, &g_device));
    return_stdcall(cpu, DD_OK, 3);
}

WIN32_IMPORT(ddraw, DirectDrawCreateEx) {
    recomp_write32(ARG32(1), com_new(&dd_class, &g_device));
    return_stdcall(cpu, DD_OK, 4);
}
#ifdef ZUMA_REVENGE
#include "d3d8.h"
#endif
