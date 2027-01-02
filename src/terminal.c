/* terminal.c -- Lumen dropdown terminal (thin wrapper over glyph_term)
 *
 * Phase 47b subsystem peeling, terminal step: regular terminal windows
 * are now the standalone /bin/terminal external-protocol client
 * (user/bin/terminal). Only the quake-style dropdown terminal remains
 * in-process; it wraps the shared emulator core in
 * user/lib/glyph/glyph_term.{c,h}.
 */

#include "terminal.h"
#include "compositor.h"
#include <glyph.h>
#include <glyph_term.h>
#include <controls.h>
#include <font.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>

/* The single in-process terminal window (the dropdown). The selection /
 * write helpers below are called from main.c with comp.focused, which
 * may be a PROXY window whose ->priv is a proxy_window_t — NOT a
 * glyph_term_t. Guard every entry point against that. */
static glyph_window_t *s_dropdown_win;

static glyph_term_t *
term_of(glyph_window_t *win)
{
    if (!win || win != s_dropdown_win)
        return NULL;
    return win->priv;
}

/* ---- Window callbacks ---- */

static void term_on_key(glyph_window_t *self, char key)
{
    glyph_term_t *tp = term_of(self);
    if (tp && tp->master_fd >= 0)
        write(tp->master_fd, &key, 1);
}

static void
term_mouse_down(glyph_window_t *win, int x, int y)
{
    glyph_term_t *tp = term_of(win);
    if (tp && glyph_term_mouse_down(tp, x, y))
        glyph_window_mark_all_dirty(win);
}

static void
term_mouse_move(glyph_window_t *win, int x, int y)
{
    glyph_term_t *tp = term_of(win);
    if (tp && glyph_term_mouse_move(tp, x, y))
        glyph_window_mark_all_dirty(win);
}

static void
term_mouse_up(glyph_window_t *win, int x, int y)
{
    glyph_term_t *tp = term_of(win);
    if (tp && glyph_term_mouse_up(tp, x, y))
        glyph_window_mark_all_dirty(win);
}

static long scroll_time(void)
{
    struct timespec t = {0};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void
term_scroll_cb(glyph_window_t *win, int direction)
{
    glyph_term_t *tp = term_of(win);
    if (tp && glyph_term_wheel(tp, direction, scroll_time()))
        glyph_window_mark_all_dirty(win);
}

/* Include one row on either side for ink crossing cell boundaries. */
static void damage_row(glyph_window_t *win, glyph_term_t *tp, int row)
{
    if (row < 0 || row >= tp->rows || tp->sel_active ||
        tp->pad_y + tp->rows*tp->cell_h > win->surf_h) {
        glyph_window_mark_all_dirty(win);
        return;
    }
    int y = tp->pad_y + (row ? row-1 : 0)*tp->cell_h;
    int bottom = tp->pad_y + (row+2 < tp->rows ? row+2 : tp->rows)*tp->cell_h;
    glyph_window_mark_dirty_rect(win,(glyph_rect_t){0,y,win->surf_w,bottom-y});
}

int terminal_scroll_tick(glyph_window_t *win)
{
    glyph_term_t *tp = term_of(win);
    if (!tp || !win->visible) return 0;
    if (tp->scrolling && glyph_term_scroll_tick(tp, scroll_time()))
        glyph_window_mark_all_dirty(win);
    /* The regular idle poll is sufficient for blinking. Only scrolling
     * should keep the compositor on the animation clock. */
    int style = glyph_theme_term_cursor();
    int restyle = tp->cursor_style != style;
    glyph_term_set_cursor_style(tp,style);
    glyph_term_set_cursor_blink(tp,glyph_theme_term_blink());
    if (restyle || glyph_term_cursor_changed(tp))
        damage_row(win,tp,tp->cy);
    return tp->scrolling;
}

/* ---- Public API (called from main.c) ---- */

void terminal_write(glyph_window_t *win, const char *data, int len)
{
    glyph_term_t *tp = term_of(win);
    if (!tp)
        return;
    int row = glyph_term_feed_row(tp,data,len);
    /* The dropdown has no titlebar, so its own header carries this state. */
    int admin_now;
    if (glyph_term_admin_take_change(tp, &admin_now)) {
        win->admin = admin_now;
        row = -1;
    }
    damage_row(win,tp,row);
}

int
terminal_has_selection(glyph_window_t *win)
{
    glyph_term_t *tp = term_of(win);
    return tp ? glyph_term_has_selection(tp) : 0;
}

int
terminal_copy_selection(glyph_window_t *win, char *buf, int max)
{
    glyph_term_t *tp = term_of(win);
    return tp ? glyph_term_copy_selection(tp, buf, max) : 0;
}

void
terminal_clear_selection(glyph_window_t *win)
{
    glyph_term_t *tp = term_of(win);
    if (!tp)
        return;
    glyph_term_clear_selection(tp);
    glyph_window_mark_all_dirty(win);
}

/* ---- Dropdown terminal ---- */

enum { HEADER_H = 32, CELL_FONT = 16 };

static void
dropdown_render_content(glyph_window_t *win)
{
    surface_t *s = &win->surface;
    glyph_term_t *tp = win->priv;
    /* The compositor may have combined several updates. Keep the glass
     * and header only if the cursor band covers the entire dirty area. */
    int y, h;
    glyph_rect_t dirty;
    if (glyph_window_get_dirty_rect(win,&dirty) && dirty.h < s->h &&
        glyph_term_render_cursor_row(tp,s,&y,&h) &&
        dirty.y >= y && dirty.y+dirty.h <= y+h)
        return;
    glyph_term_render(tp, s, 0, 0, s->w, s->h);
    glyph_ui_t ui = {0};
    glyph_ui_begin_glass(&ui,s,s->w*CELL_FONT/tp->font_px);
    int header = glyph_px(&ui,HEADER_H);
    draw_fill_rect(s, 0, 0, s->w, header,
                   win->admin ? 0xb0202a : glyph_glass(THEME_SURFACE_2, GLYPH_GLASS_TITLE));
    glyph_ui_symbol(&ui,(glyph_rect_t){14,5,22,22},GLYPH_TERMINAL,
                    win->admin ? 0xffffff : ui.colors.accent);
    glyph_ui_heading(&ui,(glyph_rect_t){45,0,ui.width-175,HEADER_H},17,GLYPH_LEFT,
                     win->admin ? "Administrator terminal" : "Quick Terminal",
                     win->admin ? 0xffffff : ui.colors.ink);
    glyph_ui_text(&ui,(glyph_rect_t){ui.width-125,0,110,HEADER_H},15,GLYPH_RIGHT,
                  "Ctrl + Alt + T",win->admin ? 0xffffff : ui.colors.muted);
    draw_fill_rect(s,0,header-1,s->w,1,ui.colors.line);
}

glyph_window_t *
terminal_create_dropdown(int screen_w, int screen_h, int *shell_pid)
{
    int scale = comp_scale_quarters(screen_w,screen_h);
    int margin = 20*scale/4, max_w = 1000*scale/4;
    if (screen_w > max_w + 2*margin) margin = (screen_w-max_w)/2;
    int dd_w = screen_w - 2 * margin;
    int dd_h = screen_h * 45 / 100;

    /* Compute terminal grid size from pixel dimensions with padding */
    int pad_x = 16*scale/4;
    int pad_y = (HEADER_H+10)*scale/4;
    int font = CELL_FONT*scale/4;
    int mono_w = g_font_mono ? font_text_width(g_font_mono, font, "M") : FONT_W;
    int mono_h = g_font_mono ? font_height(g_font_mono, font) : FONT_H;
    int cols = (dd_w - 2 * pad_x) / mono_w;
    int rows = (dd_h - pad_y - 10*scale/4) / mono_h;
    if (cols < 10) cols = 10;
    if (rows < 4) rows = 4;

    /* Allocate the shared emulator core */
    glyph_term_t *tp = glyph_term_create(cols, rows, mono_w, mono_h,
                                         pad_x, pad_y);
    if (!tp) return NULL;
    tp->glass = 1;
    tp->font_px = font;
    glyph_term_set_cursor_style(tp,glyph_theme_term_cursor());
    glyph_term_set_cursor_blink(tp,glyph_theme_term_blink());

    /* Create a glyph window */
    glyph_window_t *win = glyph_window_create("Dropdown", dd_w - 2 * GLYPH_BORDER_WIDTH,
                                              dd_h - 2 * GLYPH_BORDER_WIDTH - GLYPH_TITLEBAR_HEIGHT);
    if (!win) {
        glyph_term_destroy(tp);
        return NULL;
    }

    win->on_key = term_on_key;
    win->on_render = dropdown_render_content;
    win->priv = tp;
    win->closeable = 0;
    win->frosted = 1;
    win->glass_pixels = 1;
    win->chromeless = 1;  /* no titlebar — pure terminal surface */
    win->visible = 0;  /* starts hidden */
    win->on_mouse_down = term_mouse_down;
    win->on_mouse_move = term_mouse_move;
    win->on_mouse_up = term_mouse_up;
    win->on_scroll = term_scroll_cb;

    /* Keep the top panel accessible even while the terminal is open. */
    win->x = margin;
    win->y = TOPBAR_HEIGHT + SP_2;

    /* Register before any terminal_* helper can be called on it */
    s_dropdown_win = win;

    /* Open PTY and spawn shell */
    const char *fail_reason = NULL;
    int mfd = glyph_pty_open_and_spawn(&fail_reason, shell_pid);
    if (mfd >= 0) {
        tp->master_fd = mfd;
        glyph_term_apply_winsize(tp);
        win->tag = mfd;  /* for PTY polling in main loop */
    } else {
        glyph_term_puts(tp, "Dropdown: PTY unavailable\n");
        if (fail_reason)
            glyph_term_puts(tp, fail_reason);
    }

    return win;
}
