/* Translate whole-buffer DAMAGE into a stable, window-local snapshot.
 * The producer owns the mapping and can start its next frame immediately.
 * Never scan it for damage and then read it again during composition. */
#ifndef LUMEN_CLIENT_DAMAGE_H
#define LUMEN_CLIENT_DAMAGE_H

#include <glyph.h>
#include <string.h>

/* musl's portable memcmp walks bytes. Compare in batches on RAM, never
 * the (possibly uncached) scanout. memcpy permits unaligned rows and
 * does not require any padding in the shared mapping. */
static inline int equal_block(const uint32_t *a, const uint32_t *b)
{
#if defined(__GNUC__) && (defined(__SSE2__) || defined(__aarch64__))
    typedef uint64_t pair_t __attribute__((vector_size(16)));
    pair_t delta = {0};
    for (int i = 0; i < 16; i += 4) {
        pair_t x, y;
        memcpy(&x,a+i,sizeof(x));
        memcpy(&y,b+i,sizeof(y));
        delta |= x ^ y;
    }
    return !(delta[0] | delta[1]);
#else
    return !memcmp(a,b,16*sizeof(*a));
#endif
}

/* Return an empty rectangle for a repeated frame. Never touch the title,
 * border or row padding. Once dense updates have changed most of a row's
 * blocks, copy the middle directly instead of comparing every pixel. */
static inline glyph_rect_t snapshot_bands(glyph_window_t *w, const uint32_t *shared,
                                         glyph_rect_t *bands)
{
    glyph_rect_t upper = {0};
    if (bands) bands[0].h = 0;
    const int ox = GLYPH_BORDER_WIDTH, oy = ox + GLYPH_TITLEBAR_HEIGHT;
    const int width = w->client_w, height = w->client_h, pitch = w->surface.pitch;
    uint32_t *pixels = w->surface.buf + oy*pitch + ox;
    int left = width, right = 0, top = height, bottom = 0;
    int full = w->has_dirty && w->dirty_rect.w == w->surf_w && w->dirty_rect.h == w->surf_h;
    for (int y = 0; y < height; ++y) {
        uint32_t *dst = pixels + y*pitch;
        const uint32_t *src = shared + y*width;
        int x = 0, end = width;
        if (!full) {
            while (x+16 <= end && equal_block(dst+x,src+x)) x += 16;
            while (x < end && dst[x] == src[x]) ++x;
            if (x == end) continue;
            while (end-x > 16 && equal_block(dst+end-16,src+end-16)) end -= 16;
            while (end-x > 1 && dst[end-1] == src[end-1]) --end;
        }
        memcpy(dst+x,src+x,(end-x)*sizeof(*dst));
        /* Keep at most one large gap (e.g. caret and status line).
         * Subsequent gaps stay inside the lower rectangle. */
        if (bands && !upper.h && bottom && y-bottom >= 64) {
            upper = (glyph_rect_t){ox+left,oy+top,right-left,bottom-top};
            left = width;
            right = 0;
            top = y;
        }
        if (x < left) left = x;
        if (end > right) right = end;
        if (y < top) top = y;
        bottom = y+1;
    }
    if (!bottom) return (glyph_rect_t){0};
    glyph_rect_t lower = {ox+left,oy+top,right-left,bottom-top};
    if (!upper.h) return lower;
    bands[0] = upper;
    bands[1] = lower;
    /* Rows are ordered, so just join their horizontal extents. */
    int l = upper.x < lower.x ? upper.x : lower.x;
    int r = upper.x+upper.w > lower.x+lower.w ? upper.x+upper.w : lower.x+lower.w;
    return (glyph_rect_t){l,upper.y,r-l,oy+bottom-upper.y};
}

static inline glyph_rect_t client_snapshot(glyph_window_t *w, const uint32_t *shared)
{
    return snapshot_bands(w,shared,NULL);
}
#endif
