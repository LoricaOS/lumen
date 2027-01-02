/* The compositor owns the framebuffer only between Bastion handoffs.
 * Device cursor and partial presents are independent, optional operations. */
#include "compositor.h"
#include <unistd.h>
#include <errno.h>
#include <string.h>

#ifdef LUMEN_DISPLAY_TEST
long display_test_call(long number, ...);
#define syscall display_test_call
#endif

enum { FB_PRESENT = 515, FB_CURSOR = 524, FB_PRESENT_RECTS = 525 };
enum { CURSOR_HIDE, CURSOR_MOVE, CURSOR_UPDATE };
_Static_assert(sizeof(glyph_rect_t) == 4 * sizeof(uint32_t), "framebuffer rect layout");
_Static_assert(GLYPH_CURSOR_W == 16 && GLYPH_CURSOR_H == 20 &&
               sizeof(glyph_cursor_image_t) == 1288, "cursor image layout");

static void flush(compositor_t *c)
{
    int n = c->nupdates;
    if (!n) return;
    c->nupdates = 0;
    if (!c->full_only) {
        /* All coordinates were clipped to nonnegative 32-bit pixels. */
        if (syscall(FB_PRESENT_RECTS,c->updates,(long)n) == 0) return;
        if (errno == ENOSYS) c->full_only = 1;
    }
    syscall(FB_PRESENT,0L);
}

void comp_suspend_display(compositor_t *c)
{
    if (!c->shown_image) return;
    if (!c->software_cursor) {
        syscall(FB_CURSOR,CURSOR_HIDE,0,0,NULL);
    } else {
        glyph_cursor_hide();
        comp_fb_damage(c,c->shown_cursor);
        flush(c);
    }
    c->shown_image = NULL;  /* re-upload after Bastion releases the display */
    c->shown_cursor = (glyph_rect_t){0};
}

void comp_present(compositor_t *c, int redraw)
{
    if (c->dim==256) {
        /* Blank once, then avoid compositing hidden frames. The wake event
         * invalidates the entire scene, including damage accrued in the dark. */
        if (!c->blanked) {
            comp_suspend_display(c);
            for (int row=0;row<c->fb.h;++row)
                memset(c->fb.buf+(size_t)row*c->fb.pitch,0,c->fb.w*sizeof(uint32_t));
            comp_fb_damage(c,(glyph_rect_t){0,0,c->fb.w,c->fb.h});
            flush(c);
            c->blanked=1;
        }
        return;
    }
    c->blanked=0;
    int x = c->cursor_x, y = c->cursor_y;
    enum glyph_cursor_shape shape = comp_cursor_shape(c);
    glyph_rect_t arrow = glyph_cursor_bounds(shape,x,y), old = c->shown_cursor;
    const glyph_cursor_image_t *image = glyph_cursor_image(shape);
    int upload = c->shown_image != image;
    int changed = upload || arrow.x != old.x || arrow.y != old.y;

    /* A pointer-only move needs neither a scene repair nor a scanout transfer.
     * Update the pointer before an expensive paint during a drag. */
    if (c->software_cursor) {
        glyph_cursor_hide();
    } else if (changed) {
        if (syscall(FB_CURSOR,upload ? CURSOR_UPDATE : CURSOR_MOVE,
                    x,y,upload ? image : NULL) != 0) {
            syscall(FB_CURSOR,CURSOR_HIDE,0,0,NULL);
            c->software_cursor = 1;
            old.w = 0; /* no saved pixels to restore when leaving device mode */
        }
    }

    if (redraw) comp_composite(c);
    if (c->software_cursor) {
        /* Night light and direct guides are absent from the clean RAM scene. */
        int direct = c->dim || glyph_theme_night_light() ||
                     glyph_rect_intersects(arrow,c->last_outline) ||
                     glyph_rect_intersects(arrow,c->last_badge) ||
                     glyph_rect_intersects(arrow,c->last_thumb);
        glyph_cursor_draw(shape,x,y,direct ? NULL : &c->back);
        /* For a stationary pointer the scene damage already covers every
         * changed pixel, including those beneath its translucent shadow. */
        if (changed) {
            if (old.w) comp_fb_damage(c,old);
            comp_fb_damage(c,arrow);
        }
    }
    c->shown_image = image;
    c->shown_cursor = arrow;
    flush(c);
}
