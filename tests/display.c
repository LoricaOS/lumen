/* Replay only the submitted rectangles into a simulated display, including
 * padded rows. Compare that output against the complete guest framebuffer. */
#include "compositor.h"
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum { W = 801, H = 600, PITCH = W + 7 };
static compositor_t c;
static uint32_t fb[PITCH*H], back[PITCH*H], scanout[PITCH*H];
static int area, submits, legacy, fail_rects, fail_cursor, ops[3];
static const glyph_cursor_image_t *plane;

long display_test_call(long number, ...)
{
    va_list args;
    va_start(args,number);
    int error = 0;
    if (number == 524) {
        int op = va_arg(args,int), x = va_arg(args,int), y = va_arg(args,int);
        assert(op >= 0 && op <= 2);
        ++ops[op];
        if (!op) plane = NULL;
        else {
            const glyph_cursor_image_t *image = va_arg(args,const glyph_cursor_image_t *);
            assert(x == c.cursor_x && y == c.cursor_y);
            if (op == 2) {
                assert(image && image->hot_x < 16 && image->hot_y < 20);
                plane = image;
            } else assert(plane && !image);
            if (fail_cursor) error = EIO;
        }
    } else if (number == 515) {
        ++legacy;
        for (int y = 0; y < H; ++y)
            memcpy(scanout+y*PITCH,fb+y*PITCH,W*sizeof(*fb));
    } else {
        assert(number == 525);
        glyph_rect_t *rects = va_arg(args,glyph_rect_t *);
        long n = va_arg(args,long);
        assert(n > 0 && n <= 16);
        ++submits;
        error = fail_rects;
        for (int i = 0; i < n; ++i) {
            glyph_rect_t r = rects[i];
            assert(!glyph_rect_empty(r) && r.x >= 0 && r.y >= 0 && r.x+r.w <= W && r.y+r.h <= H);
            area += r.w*r.h;
            if (!error) for (int y = r.y; y < r.y+r.h; ++y) {
                int pos = y*PITCH+r.x;
                memcpy(scanout+pos,fb+pos,r.w*sizeof(*fb));
            }
        }
    }
    va_end(args);
    errno = error;
    return error ? -1 : 0;
}

static void frame(int redraw)
{
    area = 0;
    comp_present(&c,redraw);
    assert(!c.nupdates && !memcmp(fb,scanout,sizeof(fb)));
}

void test_display(void)
{
    comp_init(&c,fb,back,W,H,PITCH);
    glyph_cursor_init(&c.fb);
    frame(1);
    assert(plane && ops[2] == 1 && area == W*H && submits == 1);
    c.cursor_x = c.cursor_y = 0;
    frame(0);
    assert(ops[1] == 1 && ops[2] == 1 && submits == 1 && !memcmp(fb,back,sizeof(fb)));
    c.selecting = 1;
    frame(0);
    assert(ops[2] == 2 && plane->hot_x == 7 && plane->hot_y == 9 && submits == 1);
    /* The screenshot samples the same clipped pointer that software draws. */
    glyph_cursor_draw(GLYPH_CURSOR_SELECT,0,0,&c.back);
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 16; ++x) {
            uint32_t expected = fb[y*PITCH+x];
            fb[y*PITCH+x] = back[y*PITCH+x];
            assert(comp_display_pixel(&c,x,y) == expected);
        }
    glyph_cursor_hide();
    comp_suspend_display(&c);
    assert(!plane && ops[0] == 1);
    c.selecting = 0;
    c.full_redraw = 1;
    frame(1);
    assert(plane && ops[2] == 3 && area == W*H);
    frame(1);
    assert(!area && ops[1] == 1 && ops[2] == 3);

    /* Two disjoint panel changes must stay sparse, and an identical client
     * repaint must not submit any transfer at all. */
    glyph_window_t *panel = glyph_window_create("Panel",560,180);
    assert(panel);
    panel->chromeless = panel->glass_pixels = 1;
    panel->blit_src = panel->surface.buf;
    draw_fill_rect(&panel->surface,0,0,panel->surf_w,panel->surf_h,0x112233);
    assert(comp_add_window(&c,panel));
    frame(1);
    draw_fill_rect(&panel->surface,14,21,40,10,0x445566);
    draw_fill_rect(&panel->surface,490,151,11,6,0x778899);
    glyph_window_mark_all_dirty(panel);
    frame(1);
    assert(area == 40*10 + 11*6);
    glyph_window_mark_all_dirty(panel);
    frame(1);
    assert(!area);
    comp_remove_window(&c,panel);
    frame(1);

    /* Ragged rows stay together without spanning the unmodified gap. */
    for (int i = 0; i < 36; ++i) {
        int x = 83 - i % 12;
        int y = 108 + i;
        for (int j = x; j < 108; ++j) fb[y*PITCH+j] ^= 255;
        comp_fb_damage(&c,(glyph_rect_t){x,y,108-x,1});
    }
    comp_fb_damage(&c,(glyph_rect_t){77,442,40,1});
    assert(c.nupdates == 2);
    frame(0);
    assert(area == 36*36 + 40);

    /* Many unrelated scanlines must never lose updates at the 16-box cap. */
    for (int i = 0; i < 40; ++i) {
        int x = i*173%W, y = i*89%H;
        fb[y*PITCH+x] ^= 0xff0000;
        comp_fb_damage(&c,(glyph_rect_t){x,y,1,1});
    }
    assert(c.nupdates == 16);
    frame(0);
    c.full_redraw = 1;
    frame(1);

    /* Device failure during motion must retire the old plane and draw
     * software immediately, even with no scene repaint scheduled. */
    int moves = ops[1];
    fail_cursor = 1;
    c.cursor_x = W-1;
    c.cursor_y = H-1;
    frame(0);
    assert(!plane && ops[0] == 2 && c.software_cursor && area == 1);
    c.cursor_x = 20;
    c.cursor_y = 60;
    frame(0);
    assert(area == 321 && ops[1] == moves+1);
    frame(1);
    assert(!area);

    glyph_window_t *w = glyph_window_create("Guide",300,230);
    assert(w);
    w->x = 20;
    w->y = 60;
    assert(comp_add_window(&c,w));
    frame(1);
    assert(comp_arrange_key(&c,'g'));
    frame(1);
    assert(area > 0 && area < W*H/4);
    assert(comp_frame_key(&c,0xf3));
    frame(1);
    assert(area > 0 && area < W*H/3);
    assert(comp_frame_key(&c,27));
    frame(1);
    comp_remove_window(&c,w);
    frame(1);

    comp_start_screenshot(&c);
    frame(1);
    assert(area == c.last_thumb.w*c.last_thumb.h);
    c.cursor_x = c.last_thumb.x;
    c.cursor_y = c.last_thumb.y;
    frame(0);
    c.shot_started -= 2100;
    assert(!comp_has_anim(&c));
    frame(1);
    assert(!c.last_thumb.w && area > 0 && area < W*H/4);
    comp_suspend_display(&c);
    assert(!memcmp(fb,scanout,sizeof(fb)) && !memcmp(fb,back,sizeof(fb)));

    comp_init(&c,fb,back,W,H,PITCH);
    fail_rects = EIO;
    frame(1);
    assert(!plane && ops[0] == 3 && c.software_cursor && legacy == 1);
    fail_rects = 0;
    c.cursor_x++;
    frame(0);
    assert(area > 0 && legacy == 1);
    fail_rects = ENOSYS;
    c.cursor_y++;
    frame(0);
    assert(area > 0 && legacy == 2);
    c.cursor_y++;
    frame(0);
    assert(!area && legacy == 3);
    c.dim=256;
    c.full_redraw=1;
    frame(1);
    assert(c.blanked && !c.shown_image);
    for (int y=0;y<H;++y)
        for (int x=0;x<W;++x) assert(scanout[y*PITCH+x]==0);
    int before=legacy;
    frame(1);
    assert(legacy==before);
    c.dim=0;
    c.full_redraw=1;
    frame(1);
    assert(!c.blanked && c.shown_image && legacy>before);
    int lit=0;
    for (int y=0;y<H;++y)
        for (int x=0;x<W;++x) lit+=scanout[y*PITCH+x]!=0;
    assert(lit>W*H/2);
    comp_suspend_display(&c);
    puts("display: PASS (cursor plane, handoff, partial presents, guides, capture and fallback)");
}
