#include "client_damage.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int width)
{
    enum { H = 37, X = GLYPH_BORDER_WIDTH, Y = X + GLYPH_TITLEBAR_HEIGHT };
    int pitch = width+7, n = pitch*(H+Y+1);
    uint32_t *pixels = calloc(n,4), *reference = calloc(n,4);
    uint32_t *shared = calloc(width*H,4);
    assert(pixels && reference && shared);
    glyph_window_t w = {.client_w=width,.client_h=H,.surf_w=width+2*X,.surf_h=H+Y+X,
                        .surface={pixels,width+2*X,H+Y+X,pitch}};
    for (int i = 0; i < n; ++i) pixels[i] = reference[i] = 0x12345678;
    for (int i = 0; i < width*H; ++i) shared[i] = i;
    w.has_dirty = 1;
    w.dirty_rect = (glyph_rect_t){0,0,w.surf_w,w.surf_h};
    glyph_rect_t r = client_snapshot(&w,shared);
    assert(r.x == X && r.y == Y && r.w == width && r.h == H);
    w.has_dirty = 0;
    uint32_t seed = 42;
    for (int t = 0; t < 120; ++t) {
        int l = width, right = 0, top = H, bottom = 0;
        for (int i = 0; i < t%11; ++i) {
            seed = seed*1664525u+1013904223u;
            int x = seed%width, y = (seed>>16)%H;
            shared[y*width+x] += 0x01000000; /* coverage only */
            if (x < l) l = x;
            if (y < top) top = y;
            if (x+1 > right) right = x+1;
            if (y+1 > bottom) bottom = y+1;
        }
        r = client_snapshot(&w,shared);
        if (bottom) {
            assert(r.x == l+X && r.y == top+Y);
            assert(r.w == right-l && r.h == bottom-top);
        } else assert(!r.w && !r.h);
        for (int i = 0; i < H; ++i)
            memcpy(reference+(i+Y)*pitch+X,shared+i*width,width*4);
        assert(!memcmp(pixels,reference,n*4));
    }
    free(shared);
    free(reference);
    free(pixels);
}

int main(void)
{
    for (int width = 1; width <= 65; ++width) check(width);
    check(640);
    check(1279);
    puts("DAMAGE: PASS (first paint, same frame, dirty bounds, coverage and pitch)");
}
