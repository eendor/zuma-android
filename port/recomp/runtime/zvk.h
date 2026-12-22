// Vulkan renderer behind the DirectDraw / Direct3D 7 layer.
#ifndef RECOMP_ZVK_H
#define RECOMP_ZVK_H

#include <android/native_window.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct ZvkTexture ZvkTexture;

typedef struct {
    float x, y, u, v;
    uint32_t argb;
} ZvkVertex;

typedef enum { ZVK_TRIANGLES, ZVK_STRIP, ZVK_FAN, ZVK_LINES, ZVK_LINE_STRIP } ZvkTopology;

typedef struct {
    ZvkTexture *texture;    // NULL draws vertex colour only
    ZvkTopology topology;
    uint32_t src_blend;     // D3DBLEND values
    uint32_t dst_blend;
    bool blend;
    bool linear;
    bool wrap;
} ZvkState;

void zvk_set_window(ANativeWindow *window);   // NULL blocks until released
void zvk_set_logical_size(uint32_t width, uint32_t height);

ZvkTexture *zvk_texture_create(uint32_t width, uint32_t height);
void zvk_texture_upload(ZvkTexture *texture, const uint32_t *argb);
void zvk_texture_destroy(ZvkTexture *texture);

// All coordinates are logical (game) pixels.
void zvk_draw(const ZvkState *state, const ZvkVertex *vertices, uint32_t count);
void zvk_clear(const int32_t *rect, uint32_t argb);
void zvk_readback(uint32_t *argb);            // logical width * height
void zvk_present(void);
void zvk_set_original_aspect(bool enabled);
bool zvk_on_frog(float x, float y);

// Maps a surface pixel to a logical pixel through the letterbox.
void zvk_window_to_logical(float x, float y, int32_t *out_x, int32_t *out_y);

#endif
