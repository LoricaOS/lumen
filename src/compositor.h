/* compositor.h -- Lumen window management and dirty-rect compositing */
#ifndef LUMEN_COMPOSITOR_H
#define LUMEN_COMPOSITOR_H

#include <glyph.h>
#include <glyph_cursor.h>
#include <launch.h>
#include <theme.h>
#include <lumen_proto.h>
#include <stdint.h>

#define MAX_WINDOWS     16
#define MAX_DIRTY_RECTS 32
#define MAX_PRESENT_RECTS 16
#define WORK_BOTTOM_RESERVE 96   /* Citadel: 80px dock + 10px inset + breathing room */
#define GLASS_RADIUS 10
#define MAX_PINS 6
typedef struct {
    char id[64];
    int x, y;
    surface_t image;
} desktop_pin_t;

#define DESK_COUNT 4
#define DESK_NAME 32

enum snap_edge { SNAP_NONE = -1, SNAP_LEFT, SNAP_RIGHT, SNAP_TOP,
                 SNAP_NW, SNAP_NE, SNAP_SW, SNAP_SE };
typedef struct {
    unsigned gid;
    int desk;
    enum snap_edge tile;
} window_layout_t;
enum control { CONTROL_NONE, CONTROL_CLOSE, CONTROL_MAXIMIZE, CONTROL_MINIMIZE };
enum frame_mode { FRAME_NONE, FRAME_MOVE, FRAME_RESIZE, FRAME_DESKS };
enum motion_kind { MOTION_MINIMIZE, MOTION_RESTORE, MOTION_CLOSE, MOTION_RESIZE };

/* Only one transient image. The client can resize or disconnect immediately. */
typedef struct {
    surface_t image;
    glyph_rect_t from, to, frame;
    enum motion_kind kind;
    uint64_t started;
    unsigned gid;
    int slot, alpha;
} window_motion_t;
enum session_action { SESSION_NONE, SESSION_SIGN_OUT, SESSION_RESTART, SESSION_POWER_OFF,
                      APP_FORCE_QUIT };

/* No borrowed pointers survive a trip through the event loop. */
typedef struct {
    uint64_t attempt, sent_ms;
    pid_t pid;
    unsigned gid;
    int offered;
    char app[64];
} quit_watch_t;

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
    /* Layout belongs to a gid, not a position in the mutable z-order. */
    window_layout_t layouts[MAX_WINDOWS];
    int desk, split[DESK_COUNT];
    char desk_names[DESK_COUNT][DESK_NAME];
    int desk_selection, desk_renaming, desk_press;
    char desk_edit[DESK_NAME];
    uint64_t desk_started;
    int desk_direction, desk_ease;
    /* Only windows minimized together by Show Desktop may be restored together. */
    unsigned desktop_gids[MAX_WINDOWS];
    int ndesktop;
    glyph_window_t *focused;
    int cursor_x, cursor_y;
    /* Display writes are independent of the scene's repaint regions.
     * The device cursor contributes no framebuffer damage. */
    glyph_rect_t updates[MAX_PRESENT_RECTS];
    int nupdates, full_only;
    const glyph_cursor_image_t *shown_image;
    glyph_rect_t shown_cursor;
    int software_cursor;
    unsigned dim, level_visible, blanked;
    int dragging;
    glyph_window_t *drag_win;
    int drag_dx, drag_dy;
    enum control pressed;
    int resizing;
    /* Pointer grip and keyboard adjustment share a single outline. Keyboard
     * capture belongs to the focus, never a retained window pointer. */
    enum frame_mode frame;
    int fine, preview_dirty;
    glyph_rect_t preview, last_outline, last_badge;
    uint64_t focus_started;
    int focus_glow;
    uint64_t shot_started;
    int shot_flash;
    surface_t shot_thumb;
    glyph_rect_t last_thumb;
    window_motion_t motion;
    enum snap_edge snap;
    glyph_window_t *content_drag_win; /* window receiving mouse drag events */
    int prev_buttons;
    enum session_action confirmed; /* set only by local confirmation */
    quit_watch_t quit;
    glyph_launches_t launches; /* only this compositor's direct app children */
    lumen_clip_t clipboard;

    /* Double-click detection on titlebars (toggles maximize on resizables). */
    unsigned long long last_tb_click_ms;
    int             last_tb_click_x, last_tb_click_y;
    glyph_window_t *last_tb_click_win;

    /* Desktop selection box (click+drag on empty desktop) */
    desktop_pin_t pins[MAX_PINS];
    int npins, pin_pressed; /* one-based while a left click is armed */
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
    int dirty_from;  /* lowest stack slot touched by pending geometry changes */
    /* Optional single-snapshot hint. Glyph still tracks the full union. */
    unsigned band_gid;
    glyph_rect_t bands[2];

    int full_redraw; /* stacking/geometry/background changed; invalidate glass */
    int repaint;     /* repaint overlays/animations, keep unchanged backdrops */

    int disable_software_blur; /* set at startup; use the solid fallback */

    /* Wallpaper (optional) */
    wallpaper_t wallpaper;
    unsigned long long dawn_started;
    int from_greeter;

    /* Global window ids + a dirty flag so the dock gets an updated window list
     * (open/minimized/focused) once per frame when the set or its state changes. */
    unsigned next_gid;
    int      windows_changed;
} compositor_t;

void comp_init(compositor_t *c, uint32_t *fb, uint32_t *backbuf, int w, int h, int pitch);
int comp_add_window(compositor_t *c, glyph_window_t *win);
void comp_focus_top(compositor_t *c);
/* True if a side preference determined the initial floating position. */
int comp_place_window(compositor_t *c, glyph_window_t *win, unsigned flags);
int comp_scale_quarters(int width, int height);
int comp_ui_width(compositor_t *c);
void comp_adapt_size(compositor_t *c, int *width, int *height);
void comp_start_open_anim(glyph_window_t *win);
void comp_start_motion(compositor_t *c, glyph_window_t *w, enum motion_kind kind, glyph_rect_t target);
void comp_finish_motion(compositor_t *c);
void comp_start_focus_anim(compositor_t *c);
int  comp_has_anim(compositor_t *c);
void comp_remove_window(compositor_t *c, glyph_window_t *win);
void comp_raise_window(compositor_t *c, glyph_window_t *win);
/* Toggle a resizable window between maximized (fills the work area) and its
 * saved geometry. No-op for non-resizable windows. */
void comp_toggle_maximize(compositor_t *c, glyph_window_t *win);
/* Desk numbers are zero based. Panels and the dropdown span every desk. */
int comp_window_desk(const compositor_t *c, const glyph_window_t *w);
int comp_set_desk_name(compositor_t *c, int desk, const char *name);
int comp_switch_desk(compositor_t *c, int desk);
int comp_move_to_desk(compositor_t *c, glyph_window_t *w, int desk);
void comp_restore_frame(compositor_t *c, glyph_window_t *w, glyph_rect_t r);
glyph_rect_t comp_desk_card(compositor_t *c, int desk);
glyph_window_t *comp_tile_partner(compositor_t *c, glyph_window_t *w);
/* Snap to a half, quarter, or the entire work area. */
glyph_rect_t comp_snap_rect(compositor_t *c, enum snap_edge edge);
void comp_snap_window(compositor_t *c, glyph_window_t *win, enum snap_edge edge);
/* Keyboard and Overview share the same layout actions. */
int comp_arrange_key(compositor_t *c, char key);
void comp_cancel_frame(compositor_t *c);
int comp_frame_step(compositor_t *c);
int comp_frame_key(compositor_t *c, unsigned char key);
enum glyph_cursor_shape comp_cursor_shape(compositor_t *c);
int comp_grip_at(glyph_window_t *win, int mx, int my);
enum control comp_control_at(glyph_window_t *win, int mx, int my);
/* Minimize a window to the dock (hide it, keep it alive). */
void comp_minimize_window(compositor_t *c, glyph_window_t *win);
void comp_toggle_dropdown(compositor_t *c, glyph_window_t *win);
/* Restore + raise + focus the window with this global id (from the dock). */
void comp_activate_window(compositor_t *c, unsigned gid);
glyph_window_t *comp_window_at(compositor_t *c, int x, int y);
int comp_dismiss_panel(compositor_t *c, glyph_window_t *except);
void comp_add_dirty(compositor_t *c, glyph_rect_t r);
void comp_damage_window(compositor_t *c, glyph_window_t *win);
glyph_rect_t comp_window_bounds(glyph_window_t *win);
int comp_pin_index(const compositor_t *c, const char *id);
int comp_toggle_pin(compositor_t *c, const char *id);
void comp_load_pins(compositor_t *c);
void comp_fit_wallpaper(compositor_t *c);
void comp_draw_preview(surface_t *dst, glyph_window_t *w, glyph_rect_t r, uint32_t backdrop);
#define LUMEN_DAMAGE_BANDS 1
glyph_rect_t comp_snapshot(compositor_t *c, glyph_window_t *w, const uint32_t *shared);
int comp_composite(compositor_t *c);
glyph_rect_t comp_fb_damage(compositor_t *c, glyph_rect_t r);
void comp_present(compositor_t *c, int redraw);
void comp_suspend_display(compositor_t *c);

/* Capture the last displayed cursor, even if input has since moved on. */
static inline uint32_t comp_display_pixel(const compositor_t *c, int x, int y)
{
    uint32_t bg = c->fb.buf[(size_t)y*c->fb.pitch+x];
    if (!c->shown_image || c->software_cursor) return bg;
    x -= c->shown_cursor.x;
    y -= c->shown_cursor.y;
    if ((unsigned)x >= GLYPH_CURSOR_W || (unsigned)y >= GLYPH_CURSOR_H) return bg;
    return glyph_cursor_blend(c->shown_image->pixels[y][x],bg);
}

void comp_handle_mouse(compositor_t *c, uint8_t buttons, int dx, int dy, int scroll);

/* main.c: resolve a shell action or launch a registered application. */
void comp_invoke(compositor_t *c, const char *name);
void comp_play_sound(const char *event);
void comp_levels_draw(compositor_t *c);

/* screenshot.c — PrintScreen capture + flash + corner preview. */
void screenshot_take(compositor_t *c);
void comp_start_screenshot(compositor_t *c);
void comp_show_screenshot(compositor_t *c, const surface_t *shot);
/* Owned, tightly packed client + chrome. Free the returned buffer. */
surface_t comp_snapshot_window(compositor_t *c, const glyph_window_t *w);
/* Begin drag-and-drop on behalf of src (validated by lumen_server).
 * Ignored if the left button is not currently held. */
void comp_dnd_start(compositor_t *c, glyph_window_t *src, uint8_t op,
                    const char *label, const char *path);

#endif
