/* compositor.h -- Lumen window management and dirty-rect compositing */
#ifndef LUMEN_COMPOSITOR_H
#define LUMEN_COMPOSITOR_H

#include <glyph.h>
#include <theme.h>
#include <stdint.h>

#define MAX_WINDOWS     16
#define MAX_DIRTY_RECTS 32

/* Wallpaper */
typedef struct {
    uint32_t *pixels;
    uint32_t w, h;
} wallpaper_t;

typedef struct {
    surface_t fb;
    surface_t back;
    glyph_window_t *windows[MAX_WINDOWS];
    int nwindows;
    glyph_window_t *focused;
    int cursor_x, cursor_y;
    int dragging;
    glyph_window_t *drag_win;
    int drag_dx, drag_dy;
    glyph_window_t *content_drag_win; /* window receiving mouse drag events */
    int prev_buttons;

    /* Double-click detection on titlebars (toggles maximize on resizables). */
    unsigned long long last_tb_click_ms;
    int             last_tb_click_x, last_tb_click_y;
    glyph_window_t *last_tb_click_win;

    /* Desktop selection box (click+drag on empty desktop) */
    int selecting;
    int sel_x0, sel_y0;  /* anchor point */
    int sel_x1, sel_y1;  /* current drag point */

    /* Compositor-brokered drag-and-drop (LUMEN_OP_DRAG_START).
     * The compositor owns the gesture: draws the ghost label at the
     * cursor, sends DRAG_OVER/LEAVE to the proxy window under the
     * pointer, and delivers DROP (with dnd_path) on release. */
    int             dnd_active;
    uint8_t         dnd_op;          /* LUMEN_DND_* */
    glyph_window_t *dnd_source;
    glyph_window_t *dnd_over;        /* proxy currently under pointer */
    char            dnd_label[64];
    char            dnd_path[256];

    /* Dirty rect accumulator */
    glyph_rect_t dirty_rects[MAX_DIRTY_RECTS];
    int ndirty;
    int full_redraw; /* force full frame composite */

    /* Background rendered flag -- skip gradient after first frame */
    int bg_rendered;
    int disable_software_blur; /* set at startup; keep tint and panel cache */

    /* Wallpaper (optional) */
    wallpaper_t wallpaper;

    /* Desktop background callback -- called after bg fill, before windows */
    void (*on_draw_desktop)(surface_t *back, int w, int h);

    /* Overlay callback -- called after windows, before flip (for frosted glass dock) */
    void (*on_draw_overlay)(surface_t *back, int w, int h);

    /* Global window ids + a dirty flag so the dock gets an updated window list
     * (open/minimized/focused) once per frame when the set or its state changes. */
    unsigned next_gid;
    int      windows_changed;
} compositor_t;

void comp_init(compositor_t *c, uint32_t *fb, uint32_t *backbuf, int w, int h, int pitch);
void comp_add_window(compositor_t *c, glyph_window_t *win);
void comp_start_open_anim(glyph_window_t *win);
int  comp_has_anim(compositor_t *c);
void comp_remove_window(compositor_t *c, glyph_window_t *win);
void comp_raise_window(compositor_t *c, glyph_window_t *win);
/* Toggle a resizable window between maximized (fills the work area) and its
 * saved geometry. No-op for non-resizable windows. */
void comp_toggle_maximize(compositor_t *c, glyph_window_t *win);
/* Snap a resizable window to a screen edge: 0=left half, 1=right half,
 * 2=maximize (top). No-op for non-resizable windows. */
void comp_snap_window(compositor_t *c, glyph_window_t *win, int edge);
/* Minimize a window to the dock (hide it, keep it alive). */
void comp_minimize_window(compositor_t *c, glyph_window_t *win);
/* Restore + raise + focus the window with this global id (from the dock). */
void comp_activate_window(compositor_t *c, unsigned gid);
glyph_window_t *comp_window_at(compositor_t *c, int x, int y);
void comp_add_dirty(compositor_t *c, glyph_rect_t r);
int comp_composite(compositor_t *c);
void comp_handle_mouse(compositor_t *c, uint8_t buttons, int16_t dx, int16_t dy,
                       int16_t scroll);

/* screenshot.c — PrintScreen capture + flash + corner preview. */
void screenshot_take(compositor_t *c);
void screenshot_draw_overlay(compositor_t *c);
int  screenshot_active(void);
/* Begin drag-and-drop on behalf of src (validated by lumen_server).
 * Ignored if the left button is not currently held. */
void comp_dnd_start(compositor_t *c, glyph_window_t *src, uint8_t op,
                    const char *label, const char *path);

#endif
