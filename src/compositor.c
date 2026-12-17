/* Lumen window stack, placement and input. Painting lives in scene.c. */
#include "compositor.h"
#include "lumen_server.h"
#include "switcher.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { SNAP_EDGE_PX = 8, GRIP = 17, MIN_CLIENT_W = 398, MIN_CLIENT_H = 300,
       FRAME_W = 2 * GLYPH_BORDER_WIDTH, FRAME_H = FRAME_W + GLYPH_TITLEBAR_HEIGHT };

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void comp_init(compositor_t *c, uint32_t *fb, uint32_t *backbuf,
               int w, int h, int pitch)
{
    memset(c, 0, sizeof(*c));
    c->fb = (surface_t){ .buf = fb, .w = w, .h = h, .pitch = pitch };
    c->back = c->fb;
    c->back.buf = backbuf;
    c->cursor_x = w / 2;
    c->cursor_y = h / 2;
    c->snap = SNAP_NONE;
    c->full_redraw = 1;
    const char *no_blur = getenv("LUMEN_NO_SOFTWARE_BLUR");
    c->disable_software_blur = no_blur && strcmp(no_blur, "1") == 0;
}

/* Panels are pointer-only. Chromeless keyboards (launcher and dropdown)
 * participate in focus, but the dock and shell never do. */
static int focusable(glyph_window_t *w)
{
    return w->visible && w->presented && (!w->chromeless || w->on_key);
}

static void focus(compositor_t *c, glyph_window_t *w)
{
    if (w == c->focused) return;
    comp_cancel_frame(c);
    if (c->focus_glow) {
        c->focus_glow = 0;
        c->preview_dirty = 1;
    }
    switcher_cancel_quit(c);
    if (c->focused) {
        c->focused->focused_window = 0;
        glyph_window_mark_all_dirty(c->focused);
        lumen_proxy_notify_focus(c->focused, 0);
    }
    c->focused = w;
    if (w) {
        w->focused_window = 1;
        glyph_window_mark_all_dirty(w);
        lumen_proxy_notify_focus(w, 1);
    }
    c->windows_changed = 1;
}

void comp_focus_top(compositor_t *c)
{
    for (int i = c->nwindows - 1; i >= 0; --i)
        if (focusable(c->windows[i])) {
            focus(c, c->windows[i]);
            return;
        }
    focus(c, NULL);
}

/* The on-top group is always a contiguous suffix, including after a raise. */
static int first_ontop(compositor_t *c)
{
    int i = c->nwindows;
    while (i && c->windows[i - 1]->always_on_top) --i;
    return i;
}

int comp_add_window(compositor_t *c, glyph_window_t *w)
{
    if (c->nwindows == MAX_WINDOWS || c->next_gid == UINT32_MAX) return 0;
    int pos = w->always_on_top ? c->nwindows : first_ontop(c);
    for (int i = c->nwindows; i > pos; --i)
        c->windows[i] = c->windows[i - 1];
    c->windows[pos] = w;
    c->nwindows++;
    w->gid = ++c->next_gid;
    /* A proxy isn't part of the scene or the task list until its first
     * frame. In particular, don't invalidate every backdrop at CREATE. */
    if (!w->presented || !w->visible) return 1;
    c->windows_changed = 1;
    comp_damage_window(c,w);
    if (focusable(w)) {
        focus(c, w);
        comp_start_open_anim(w);
    }
    return 1;
}

void comp_remove_window(compositor_t *c, glyph_window_t *w)
{
    int i = 0;
    while (i < c->nwindows && c->windows[i] != w) ++i;
    if (i == c->nwindows) return;
    if (w->visible && w->presented) comp_damage_window(c,w);
    /* Even an invisible slot can shift a previous pending change. */
    if (c->ndirty && i < c->dirty_from) --c->dirty_from;
    for (; i + 1 < c->nwindows; ++i)
        c->windows[i] = c->windows[i + 1];
    c->windows[--c->nwindows] = NULL;
    if (c->focused == w) {
        comp_cancel_frame(c);
        switcher_cancel_quit(c);
        c->focused = NULL; /* don't send focus events to a closing socket */
        comp_focus_top(c);
    }
    if (c->last_tb_click_win == w) c->last_tb_click_win = NULL;
    if (c->drag_win == w) {
        if (c->dragging || c->snap != SNAP_NONE) c->repaint = 1;
        if (c->resizing) c->preview_dirty = 1;
        c->drag_win = NULL;
        c->dragging = c->resizing = 0;
        c->pressed = CONTROL_NONE;
        c->snap = SNAP_NONE;
    }
    if (c->content_drag_win == w) c->content_drag_win = NULL;
    if (c->dnd_source == w) {
        c->repaint = 1;
        c->dnd_active = 0;
        c->dnd_source = c->dnd_over = NULL;
    }
    if (c->dnd_over == w) c->dnd_over = NULL;
    glyph_window_destroy(w);
    c->windows_changed = 1;
}

void comp_raise_window(compositor_t *c, glyph_window_t *w)
{
    if (!focusable(w)) return;
    int i = 0;
    while (i < c->nwindows && c->windows[i] != w) ++i;
    if (i == c->nwindows) return;
    focus(c, w);
    int top = w->always_on_top ? c->nwindows - 1 : first_ontop(c) - 1;
    if (i == top) return;
    comp_damage_window(c,w);
    for (; i < top; ++i) c->windows[i] = c->windows[i + 1];
    c->windows[top] = w;
    c->windows_changed = 1;
}

glyph_window_t *comp_window_at(compositor_t *c, int x, int y)
{
    for (int i = c->nwindows - 1; i >= 0; --i) {
        glyph_window_t *w = c->windows[i];
        if (w->visible && w->presented && x >= w->x && x < w->x + w->surf_w &&
            y >= w->y && y < w->y + w->surf_h) {
            /* A toast grows the panel's backing rectangle. Its unpainted
             * margins are not panels and must not steal clicks. */
            if (w->chromeless && w->blit_src && !w->on_key &&
                w->blit_src[(y-w->y)*w->surface.pitch+x-w->x] == C_PANEL_CLEAR)
                continue;
            return w;
        }
    }
    return NULL;
}

/* Panels are never keyboard targets. Use a negative focus event to
 * dismiss expanded top panels without taking focus from the document. */
int comp_dismiss_panel(compositor_t *c, glyph_window_t *except)
{
    int dismissed = 0;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w != except && w->visible && w->presented && w->chromeless &&
            !w->on_key && w->y == BAR_MARGIN_TOP && w->surf_h > TOPBAR_HEIGHT) {
            lumen_proxy_notify_focus(w, 0);
            dismissed = 1;
        }
    }
    return dismissed;
}

void comp_minimize_window(compositor_t *c, glyph_window_t *w)
{
    if (!w || w->minimized || w->chromeless) return;
    w->minimized = 1;
    w->visible = w->anim = 0;
    if (c->focused == w) comp_focus_top(c);
    c->windows_changed = 1;
    comp_damage_window(c,w);
}

void comp_activate_window(compositor_t *c, unsigned gid)
{
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w->gid != gid || w->chromeless || !w->presented) continue;
        int switching = !w->minimized && w != c->focused;
        if (w->minimized) {
            w->minimized = 0;
            w->visible = 1;
            c->windows_changed = 1;
            comp_damage_window(c,w);
            comp_start_open_anim(w);
        }
        comp_raise_window(c, w);
        if (switching && c->focused == w) comp_start_focus_anim(c);
        return;
    }
}

/* The preview, actual resize request and default placement share a work area.
 * Give the right tile any odd pixel so two snapped windows meet exactly. */
glyph_rect_t comp_snap_rect(compositor_t *c, enum snap_edge edge)
{
    glyph_rect_t r = { 0, TOPBAR_HEIGHT, c->fb.w,
                       c->fb.h - TOPBAR_HEIGHT - WORK_BOTTOM_RESERVE };
    if (edge == SNAP_RIGHT) {
        r.x = r.w / 2;
        r.w -= r.x;
    } else if (edge == SNAP_LEFT) {
        r.w /= 2;
    }
    return r;
}

/* Approximate density from the mode, not physical DPI. Aim for about
 * 720 logical lines, keeping at least 800 logical pixels across and
 * preserving the familiar 1x layout through 1280x800. Cap at 3x for 4K. */
int comp_scale_quarters(int width, int height)
{
    int scale = height < 900 ? 4 : (height + 60) / 180;
    if (scale > width / 200) scale = width / 200;
    return clamp(scale, 4, 12);
}

int comp_ui_width(compositor_t *c)
{
    int scale = comp_scale_quarters(c->fb.w, c->fb.h);
    return (c->fb.w * 4 + scale / 2) / scale;
}

/* Prefer the display scale, then fit proportionally rather than falling
 * back a whole step for a few missing rows. Only compact a layout when
 * even 1x cannot fit. These are actual raster sizes, not scaled blits. */
void comp_adapt_size(compositor_t *c, int *width, int *height)
{
    glyph_rect_t area = comp_snap_rect(c, SNAP_TOP);
    int w = area.w - FRAME_W, h = area.h - FRAME_H;
    if (w <= 0 || h <= 0) return;
    int cw = clamp(*width, 1, w), ch = clamp(*height, 1, h);
    if (*width == cw && *height == ch) {
        int scale = comp_scale_quarters(c->fb.w, c->fb.h);
        int fit = clamp(cw * scale / 4, cw, w);
        if ((int64_t)fit * ch > (int64_t)h * cw)
            fit = (int)((int64_t)h * cw / ch);
        ch = (int)(((int64_t)fit * ch + cw - 1) / cw);
        cw = fit;
    }
    *width = cw;
    *height = ch;
}

void comp_place_window(compositor_t *c, glyph_window_t *w)
{
    glyph_rect_t area = comp_snap_rect(c, SNAP_TOP);
    int dx = area.w - w->surf_w, dy = area.h - w->surf_h;
    w->x = dx / 2;
    w->y = area.y + (dy > 0 ? dy / 2 : 0);
    /* Cascade only colliding titlebars. Keep the first window centered. */
    for (int tries = 0; tries < c->nwindows; ++tries) {
        int i;
        for (i = 0; i < c->nwindows; ++i) {
            glyph_window_t *v = c->windows[i];
            if (!v->chromeless && v->visible && abs(w->x - v->x) < 24 &&
                abs(w->y - v->y) < GLYPH_TITLEBAR_HEIGHT) break;
        }
        if (i == c->nwindows || dx < 32 || dy < 32) break;
        w->x = (w->x + 32) % (dx + 1);
        w->y = area.y + (w->y - area.y + 32) % (dy + 1);
    }
}

void comp_snap_window(compositor_t *c, glyph_window_t *w, enum snap_edge edge)
{
    if (!w || !w->resizable || edge == SNAP_NONE) return;
    glyph_rect_t r = comp_snap_rect(c, edge);
    int cw = r.w - FRAME_W;
    int ch = r.h - FRAME_H;
    if (cw < 64 || ch < 48) return;
    if (!w->restore_cw) {
        w->restore_x = w->x;
        w->restore_y = w->y;
        w->restore_cw = w->client_w;
        w->restore_ch = w->client_h;
    }
    w->maximized = edge == SNAP_TOP;
    w->x = r.x;
    w->y = r.y;
    lumen_proxy_request_resize(w, cw, ch);
    c->full_redraw = 1;
}

static void restore_window(compositor_t *c, glyph_window_t *w)
{
    w->x = w->restore_x;
    w->y = w->restore_y;
    w->maximized = 0;
    lumen_proxy_request_resize(w, w->restore_cw, w->restore_ch);
    w->restore_cw = 0;
    c->full_redraw = 1;
}

void comp_toggle_maximize(compositor_t *c, glyph_window_t *w)
{
    if (!w || !w->resizable) return;
    if (w->maximized) restore_window(c,w);
    else comp_snap_window(c,w,SNAP_TOP);
}

/* Stack order changes on each raise. Walk the creation IDs instead, so
 * repeated Next reaches a third window and Previous undoes Next. */
static void cycle_window(compositor_t *c, int forward)
{
    glyph_window_t *from = c->focused, *next = NULL;
    unsigned best = 0;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w == from || w->chromeless || !focusable(w)) continue;
        unsigned distance = forward ? w->gid - from->gid : from->gid - w->gid;
        if (!next || distance < best) {
            next = w;
            best = distance;
        }
    }
    if (next) comp_activate_window(c, next->gid);
}

/* Keep a frame inside the work area. If a legacy client is larger than
 * the work area, let the user pan between its two edges instead. */
static int adjust_axis(int pos, int origin, int room)
{
    return room >= 0 ? clamp(pos, origin, origin + room)
                     : clamp(pos, origin + room, origin);
}

static void position_frame(compositor_t *c, glyph_rect_t *r)
{
    glyph_rect_t area = comp_snap_rect(c, SNAP_TOP);
    r->x = adjust_axis(r->x, area.x, area.w - r->w);
    r->y = adjust_axis(r->y, area.y, area.h - r->h);
}

static void resize_frame(compositor_t *c, glyph_window_t *w, glyph_rect_t *r)
{
    glyph_rect_t area = comp_snap_rect(c, SNAP_TOP);
    /* Don't enlarge a small client just because its grip was pressed. */
    int min_w = clamp(w->surf_w, 1, MIN_CLIENT_W + FRAME_W);
    int min_h = clamp(w->surf_h, 1, MIN_CLIENT_H + FRAME_H);
    int max_w = clamp(area.w - r->x, min_w, area.w);
    int max_h = clamp(area.y + area.h - r->y, min_h, area.h);
    r->w = clamp(r->w, min_w, max_w);
    r->h = clamp(r->h, min_h, max_h);
}

void comp_cancel_frame(compositor_t *c)
{
    if (!c->frame) return;
    c->frame = FRAME_NONE;
    c->preview_dirty = 1;
}

static void begin_frame(compositor_t *c, glyph_window_t *w, enum frame_mode mode)
{
    glyph_rect_t r = {w->x,w->y,w->surf_w,w->surf_h};
    /* Moving a tile previews its saved floating frame. No changes to the
     * live window or its restore history until the user accepts. */
    if (mode == FRAME_MOVE && w->restore_cw)
        r = (glyph_rect_t){w->restore_x,w->restore_y,
                          w->restore_cw + FRAME_W,w->restore_ch + FRAME_H};
    position_frame(c, &r);
    if (mode == FRAME_RESIZE) {
        resize_frame(c, w, &r);
        position_frame(c, &r);
    }
    c->frame = mode;
    c->fine = 0;
    c->preview = r;
    c->preview_dirty = 1;
    c->last_tb_click_win = NULL;
}

static void apply_frame(compositor_t *c, glyph_window_t *w, glyph_rect_t r)
{
    int resize = r.w != w->surf_w || r.h != w->surf_h;
    /* A tile request can still be in flight when a move restores its
     * floating frame. Supersede it even if the old buffer still fits. */
    if (w->restore_cw && r.w == w->restore_cw + FRAME_W && r.h == w->restore_ch + FRAME_H)
        resize = 1;
    int moved = r.x != w->x || r.y != w->y;
    if (!moved && !resize) return;
    int repaint = moved || w->maximized;
    if (repaint) comp_damage_window(c,w);
    w->x = r.x;
    w->y = r.y;
    w->maximized = w->restore_cw = 0;
    if (moved) comp_damage_window(c,w);
    if (resize) lumen_proxy_request_resize(w,r.w - FRAME_W,r.h - FRAME_H);
}

int comp_frame_step(compositor_t *c)
{
    return c->fine ? 1 : 4 * comp_scale_quarters(c->fb.w,c->fb.h);
}

int comp_frame_key(compositor_t *c, unsigned char key)
{
    if (!c->frame) return 0;
    glyph_window_t *w = c->focused;
    glyph_rect_t r = c->preview;
    if (key == 27 || key == '\r' || key == '\n') {
        comp_cancel_frame(c);
        if (key != 27) apply_frame(c, w, r);
    } else if (key == ' ') {
        c->fine = !c->fine;
        c->preview_dirty = 1;
    } else if (key == '\t' && w->resizable) {
        c->frame = c->frame == FRAME_MOVE ? FRAME_RESIZE : FRAME_MOVE;
        c->preview_dirty = 1;
    } else if (key >= 0xf1 && key <= 0xf4) {
        int step = comp_frame_step(c);
        int dx = key == 0xf3 ? step : key == 0xf4 ? -step : 0;
        int dy = key == 0xf2 ? step : key == 0xf1 ? -step : 0;
        if (c->frame == FRAME_MOVE) {
            r.x += dx;
            r.y += dy;
            position_frame(c, &r);
        } else {
            r.w += dx;
            r.h += dy;
            resize_frame(c, w, &r);
            position_frame(c, &r);
        }
        if (r.x != c->preview.x || r.y != c->preview.y ||
            r.w != c->preview.w || r.h != c->preview.h) {
            c->preview = r;
            c->preview_dirty = 1;
        }
    }
    return 1; /* never type into a document behind the outline */
}

int comp_arrange_key(compositor_t *c, char key)
{
    glyph_window_t *w = c->focused;
    if (!w || w->chromeless || w->tag >= 0 || c->drag_win || c->content_drag_win || c->dnd_active ||
        c->selecting || switcher_active() || c->confirmed) return 0;
    if (!w->resizable && (key == 'r' || (key >= '1' && key <= '3'))) return 0;
    switch (key) {
    case 'n': case 'p': cycle_window(c, key == 'n'); break;
    case 'g': begin_frame(c, w, FRAME_MOVE); break;
    case 'r': begin_frame(c, w, FRAME_RESIZE); break;
    case 'm': comp_minimize_window(c,w); break;
    case '1': comp_snap_window(c,w,SNAP_LEFT); break;
    case '2': comp_snap_window(c,w,SNAP_RIGHT); break;
    case '3': comp_toggle_maximize(c,w); break;
    case '0':
        if (w->restore_cw) restore_window(c,w);
        else {
            glyph_rect_t area = comp_snap_rect(c,SNAP_TOP);
            int dy = area.h - w->surf_h;
            apply_frame(c,w,(glyph_rect_t){(area.w-w->surf_w)/2,
                        area.y + (dy > 0 ? dy/2 : 0),w->surf_w,w->surf_h});
        }
        break;
    default: return 0;
    }
    return 1;
}

/* Keep one capture owner. Outline the proposed size while dragging, then
 * commit once instead of flooding a client with shared buffer exchanges. */
int comp_grip_at(glyph_window_t *w, int x, int y)
{
    if (!w || !w->resizable || w->chromeless || w->maximized) return 0;
    int dx = w->x + w->surf_w - x, dy = w->y + w->surf_h - y;
    return dx > 0 && dy > 0 && dx+dy <= GRIP+3;
}

static void size_window(compositor_t *c, int left)
{
    glyph_window_t *w = c->drag_win;
    glyph_rect_t r = {w->x,w->y,c->cursor_x+c->drag_dx-w->x,c->cursor_y+c->drag_dy-w->y};
    resize_frame(c, w, &r);
    c->preview = r;
    c->preview_dirty = 1;
    if (left) return;
    c->resizing = 0;
    c->drag_win = NULL;
    apply_frame(c, w, r);
}

/* Start a drag only after real movement. A click near the top edge must
 * never maximize; a snapped window comes away at its original size. */
static void move_window(compositor_t *c, int left)
{
    glyph_window_t *w = c->drag_win;
    int x = c->cursor_x, y = c->cursor_y;
    if (!c->dragging && (abs(x - c->last_tb_click_x) > 3 ||
                         abs(y - c->last_tb_click_y) > 3)) {
        c->dragging = 1;
        c->last_tb_click_win = NULL;
        if (w->restore_cw) {
            c->drag_dx = c->drag_dx * w->restore_cw / w->surf_w;
            lumen_proxy_request_resize(w, w->restore_cw, w->restore_ch);
            w->maximized = 0;
        } else if (w->resizable) {
            /* Capture the floating geometry before moving. Retain it across
             * tiled-to-tiled drags even if the client hasn't resized yet. */
            w->restore_x = w->x;
            w->restore_y = w->y;
            w->restore_cw = w->client_w;
            w->restore_ch = w->client_h;
        }
    }
    if (c->dragging) {
        comp_damage_window(c,w);
        if (c->snap != SNAP_NONE) comp_add_dirty(c, comp_snap_rect(c, c->snap));
        int grip = w->surf_w < 80 ? w->surf_w : 80;
        w->x = clamp(x - c->drag_dx, grip - w->surf_w, c->fb.w - grip);
        w->y = clamp(y - c->drag_dy, TOPBAR_HEIGHT,
                     c->fb.h - GLYPH_TITLEBAR_HEIGHT - WORK_BOTTOM_RESERVE);
        c->snap = SNAP_NONE;
        if (w->resizable) {
            if (y <= TOPBAR_HEIGHT) c->snap = SNAP_TOP;
            else if (x <= SNAP_EDGE_PX) c->snap = SNAP_LEFT;
            else if (x >= c->fb.w - SNAP_EDGE_PX) c->snap = SNAP_RIGHT;
        }
        comp_damage_window(c,w);
        if (c->snap != SNAP_NONE) comp_add_dirty(c, comp_snap_rect(c, c->snap));
    }
    if (!left) {
        if (c->dragging) c->repaint = 1; /* restore glass; lower caches still match */
        if (c->snap != SNAP_NONE) {
            comp_snap_window(c, w, c->snap);
        } else if (c->dragging) {
            w->restore_cw = 0;
        }
        c->snap = SNAP_NONE;
        c->dragging = 0;
        c->drag_win = NULL;
    }
}

static void damage_title(glyph_window_t *w)
{
    glyph_window_mark_dirty_rect(w,(glyph_rect_t){0,0,w->surf_w,
                                 GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH});
}

static void damage_grip(glyph_window_t *w)
{
    glyph_window_mark_dirty_rect(w,(glyph_rect_t){w->surf_w-GRIP,w->surf_h-GRIP,GRIP,GRIP});
}

static void title_press(compositor_t *c, glyph_window_t *w)
{
    int x = c->cursor_x, y = c->cursor_y;
    c->pressed = comp_control_at(w,x,y);
    if (c->pressed) {
        c->drag_win = w;
        c->last_tb_click_win = NULL;
        damage_title(w);
        return;
    }
    comp_raise_window(c, w);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long now = ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000;
    if (w->resizable && c->last_tb_click_win == w &&
        now - c->last_tb_click_ms < (unsigned)g_glyph_theme.double_click_ms &&
        abs(x - c->last_tb_click_x) < 6 && abs(y - c->last_tb_click_y) < 6) {
        comp_toggle_maximize(c, w);
        c->last_tb_click_win = NULL;
        return;
    }
    c->last_tb_click_ms = now;
    c->last_tb_click_x = x;
    c->last_tb_click_y = y;
    c->last_tb_click_win = w;
    c->drag_win = w;
    c->drag_dx = x - w->x;
    c->drag_dy = y - w->y;
}

static void title_release(compositor_t *c, glyph_window_t *under)
{
    glyph_window_t *w = c->drag_win;
    enum control button = c->pressed;
    c->pressed = CONTROL_NONE;
    c->drag_win = NULL;
    damage_title(w);
    if (w != under || button != comp_control_at(w,c->cursor_x,c->cursor_y)) return;
    switch (button) {
    case CONTROL_CLOSE:
        if (w->on_close) w->on_close(w);
        else comp_remove_window(c,w);
        return;
    case CONTROL_MINIMIZE: comp_minimize_window(c,w); return;
    case CONTROL_MAXIMIZE: comp_raise_window(c,w); comp_toggle_maximize(c,w); return;
    case CONTROL_NONE: return;
    }
}

void comp_dnd_start(compositor_t *c, glyph_window_t *src, uint8_t op,
                    const char *label, const char *path)
{
    if (!(c->prev_buttons & 1) || c->content_drag_win != src) return;
    c->dnd_active = 1;
    c->dnd_op = op;
    c->dnd_source = src;
    c->dnd_over = NULL;
    snprintf(c->dnd_label, sizeof(c->dnd_label), "%s", label && *label ? label : "1 item");
    snprintf(c->dnd_path, sizeof(c->dnd_path), "%s", path ? path : "");
    c->content_drag_win = NULL;
    c->repaint = 1;
}

static void deliver_drag(compositor_t *c, glyph_window_t *over, int left)
{
    if (over && (!over->priv || over->tag >= 0)) over = NULL;
    if (over != c->dnd_over && c->dnd_over)
        lumen_proxy_send_drag_leave(c->dnd_over);
    c->dnd_over = over;
    if (over) {
        int x = c->cursor_x - over->x, y = c->cursor_y - over->y;
        if (left) lumen_proxy_send_drag_over(over, x, y, c->dnd_op);
        else lumen_proxy_send_drop(over, x, y, c->dnd_op, c->dnd_path);
    }
    if (!left) {
        c->dnd_active = 0;
        c->dnd_source = c->dnd_over = NULL;
    }
    c->repaint = 1;
}

void comp_handle_mouse(compositor_t *c, uint8_t buttons, int dx, int dy, int scroll)
{
    int left = buttons & 1, pressed = buttons & ~c->prev_buttons;
    c->prev_buttons = buttons;
    int spd = clamp(glyph_theme_pointer_speed(), 50, 400);
    int ox = c->cursor_x, oy = c->cursor_y;
    int x = c->cursor_x = clamp(ox + dx * spd / 100, 0, c->fb.w - 1);
    int y = c->cursor_y = clamp(oy + dy * spd / 100, 0, c->fb.h - 1);
    glyph_window_t *w = comp_window_at(c, x, y);
    if (switcher_active()) {
        switcher_mouse(c, pressed, scroll, x != ox || y != oy);
        return;
    }
    if (c->frame && (pressed || scroll)) {
        comp_cancel_frame(c);
        return; /* cancel without clicking through to another control */
    }
    if (pressed) comp_dismiss_panel(c, w);
    if (c->dnd_active) {
        deliver_drag(c, w, left);
        return;
    }
    if (scroll && w) {
        if (glyph_theme_natural_scroll()) scroll = -scroll;
        if (w->on_mouse_wheel) w->on_mouse_wheel(w, x - w->x, y - w->y, scroll);
        else if (w->on_scroll) w->on_scroll(w, scroll > 0 ? 1 : -1);
    }
    if (c->drag_win) {
        if (c->resizing) size_window(c,left);
        else if (c->pressed) {
            if (!left) title_release(c,w);
            else if (x != ox || y != oy) damage_title(c->drag_win);
        } else move_window(c, left);
        return;
    }
    if (c->content_drag_win) {
        glyph_window_t *v = c->content_drag_win;
        if (left) {
            if (v->on_mouse_move) v->on_mouse_move(v, x - v->x, y - v->y);
        } else {
            c->content_drag_win = NULL;
            if (v->on_mouse_up) v->on_mouse_up(v, x - v->x, y - v->y);
        }
        return;
    }
    if (c->selecting) {
        c->sel_x1 = x;
        c->sel_y1 = y;
        c->selecting = left;
        c->repaint = 1;
        return;
    }
    if (x != ox || y != oy) {
        glyph_window_t *old = comp_window_at(c, ox, oy);
        enum control before = comp_control_at(old, ox, oy);
        enum control after = comp_control_at(w, x, y);
        if (old != w || before != after) {
            if (before) damage_title(old);
            if (after) damage_title(w);
        }
        int was_grip = comp_grip_at(old,ox,oy), is_grip = comp_grip_at(w,x,y);
        if (old != w || was_grip != is_grip) {
            if (was_grip) damage_grip(old);
            if (is_grip) damage_grip(w);
        }
        /* Send a leave position so panel highlights don't stick. The PTY's
         * move callback extends a text selection, never call it on hover. */
        if (!left && old && old != w && old->tag < 0 && old->on_mouse_move)
            old->on_mouse_move(old, -1, -1);
        if (!left && w && w->tag < 0 && w->on_mouse_move)
            w->on_mouse_move(w, x - w->x, y - w->y);
    }
    if (!w) {
        if (pressed & 2) {
            switcher_open(c);
            return;
        }
        if (pressed & 1) {
            c->selecting = 1;
            c->sel_x0 = c->sel_x1 = x;
            c->sel_y0 = c->sel_y1 = y;
        }
        return;
    }
    if (!left && (pressed & 2) && w->on_mouse_rdown) {
        comp_raise_window(c, w);
        w->on_mouse_rdown(w, x - w->x, y - w->y);
    }
    if (!(pressed & 1)) return;
    if (!w->chromeless && y < w->y + GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH) {
        title_press(c, w);
        return;
    }
    comp_raise_window(c, w);
    if (comp_grip_at(w,x,y)) {
        c->drag_win = w;
        c->resizing = 1;
        c->drag_dx = w->x + w->surf_w - x;
        c->drag_dy = w->y + w->surf_h - y;
        c->last_tb_click_win = NULL;
        size_window(c,1);
        return;
    }
    if (w->on_mouse_down) {
        c->content_drag_win = w;
        w->on_mouse_down(w, x - w->x, y - w->y);
    }
}
