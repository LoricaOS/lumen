/* Lumen window stack, placement and input. Painting lives in scene.c. */
#include "compositor.h"
#include "lumen_server.h"
#include "switcher.h"
#include "studio.h"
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
    for (int i = 0; i < DESK_COUNT; ++i)
        snprintf(c->desk_names[i],DESK_NAME,"Desk %d",i+1);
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

/* A zero gid is an unused slot. Never use the stack index as a desk ID:
 * focus and launch both reorder the stack. */
static int layout_index(const compositor_t *c, unsigned gid)
{
    for (int i = 0; i < MAX_WINDOWS; ++i)
        if (c->layouts[i].gid == gid) return i;
    return -1;
}

int comp_window_desk(const compositor_t *c, const glyph_window_t *w)
{
    if (w->chromeless) return c->desk;
    int i = layout_index(c,w->gid);
    return i < 0 ? -1 : c->layouts[i].desk;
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
    c->layouts[layout_index(c,0)] = (window_layout_t){w->gid,c->desk,SNAP_NONE};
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

/* A closed window or one restored individually leaves the group. */
static int leave_desktop_group(compositor_t *c, unsigned gid)
{
    for (int i = 0; i < c->ndesktop; ++i) {
        if (c->desktop_gids[i] != gid) continue;
        c->desktop_gids[i] = c->desktop_gids[--c->ndesktop];
        return 1;
    }
    return 0;
}

void comp_remove_window(compositor_t *c, glyph_window_t *w)
{
    int i = 0;
    while (i < c->nwindows && c->windows[i] != w) ++i;
    if (i == c->nwindows) return;
    leave_desktop_group(c,w->gid);
    if (w->visible && w->presented) {
        comp_damage_window(c,w);
        if (!w->chromeless)
            comp_start_motion(c,w,MOTION_CLOSE,(glyph_rect_t){0});
    }
    /* Even an invisible slot can shift a previous pending change. */
    if (c->ndirty && i < c->dirty_from) --c->dirty_from;
    for (; i + 1 < c->nwindows; ++i)
        c->windows[i] = c->windows[i + 1];
    c->windows[--c->nwindows] = NULL;
    c->layouts[layout_index(c,w->gid)].gid = 0;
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
    for (int i = c->nwindows-1; i>=0; --i) {
        glyph_window_t *w = c->windows[i];
        /* A USB toast behind full-screen Setup is not visible. Let Escape
         * reach its hardware check instead of dismissing a hidden panel. */
        if (w==c->focused && w->chromeless && w->on_key && w->visible &&
            w->presented && !w->x && !w->y && w->surf_w==c->fb.w &&
            w->surf_h==c->fb.h) break;
        if (w != except && w->visible && w->presented && w->chromeless &&
            !w->on_key && w->y == BAR_MARGIN_TOP && w->surf_h > TOPBAR_HEIGHT) {
            lumen_proxy_notify_focus(w, 0);
            dismissed = 1;
        }
    }
    return dismissed;
}

static void set_minimized(compositor_t *c, glyph_window_t *w, int minimized)
{
    w->minimized = minimized;
    w->visible = !minimized && comp_window_desk(c,w) == c->desk;
    if (minimized) w->anim = 0;
    c->windows_changed = 1;
    comp_damage_window(c,w);
}

void comp_minimize_window(compositor_t *c, glyph_window_t *w)
{
    if (!w || w->minimized || w->chromeless) return;
    comp_start_motion(c,w,MOTION_MINIMIZE,(glyph_rect_t){0});
    set_minimized(c,w,1);
    if (c->focused == w) comp_focus_top(c);
}

/* Keep the stacking order intact. Change focus once, without activating
 * every window in turn or taking a full animation snapshot per client. */
static void toggle_desktop(compositor_t *c)
{
    comp_finish_motion(c);
    int restore = 0;
    for (int i = 0; i < c->ndesktop; ++i) {
        int slot = layout_index(c,c->desktop_gids[i]);
        if (slot >= 0 && c->layouts[slot].desk == c->desk) restore = 1;
    }
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (restore) {
            if (c->layouts[layout_index(c,w->gid)].desk != c->desk) continue;
            if (!leave_desktop_group(c,w->gid)) continue;
        } else {
            /* A visible Quick Terminal behind a document must not take
             * focus when that document disappears. Keep the panels up. */
            if ((w->chromeless && w->tag < 0) || !w->visible || !w->presented) continue;
            c->layouts[layout_index(c,w->gid)].desk = c->desk;
            c->desktop_gids[c->ndesktop++] = w->gid;
        }
        set_minimized(c,w,!restore);
    }
    comp_focus_top(c);
}

void comp_toggle_dropdown(compositor_t *c, glyph_window_t *w)
{
    leave_desktop_group(c,w->gid);
    w->minimized = 0;
    w->visible = !w->visible;
    if (w->visible) comp_raise_window(c,w);
    else comp_focus_top(c);
    c->full_redraw = 1;
}

int comp_set_desk_name(compositor_t *c, int desk, const char *name)
{
    if ((unsigned)desk >= DESK_COUNT || !name) return 0;
    int length = 0, text = 0;
    while (name[length]) {
        if (length >= DESK_NAME-1 || name[length] < 32 || name[length] > 126) return 0;
        if (name[length] != ' ') text = 1;
        ++length;
    }
    if (!text) return 0;
    memmove(c->desk_names[desk],name,length+1);
    if (c->frame == FRAME_DESKS) c->repaint = 1;
    return 1;
}

int comp_switch_desk(compositor_t *c, int desk)
{
    if ((unsigned)desk >= DESK_COUNT) return 0;
    if (desk == c->desk) return 1;
    if (c->drag_win || c->content_drag_win || c->dnd_active || c->selecting) return 0;
    comp_cancel_frame(c);
    comp_finish_motion(c);
    comp_dismiss_panel(c,NULL);
    c->desk_direction = desk > c->desk ? 1 : -1;
    c->desk = desk;
    c->last_tb_click_win = NULL;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w->chromeless) continue;
        w->visible = !w->minimized && comp_window_desk(c,w) == desk;
        w->anim = 0;
    }
    comp_focus_top(c);
    c->windows_changed = c->full_redraw = 1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    c->desk_started = now.tv_sec*1000ULL + now.tv_nsec/1000000;
    c->desk_ease = glyph_theme_animations() ? 256 : 0;
    return 1;
}

int comp_move_to_desk(compositor_t *c, glyph_window_t *w, int desk)
{
    if (!w || w->chromeless || !w->gid || (unsigned)desk >= DESK_COUNT) return 0;
    int slot = layout_index(c,w->gid);
    if (slot < 0 || c->drag_win == w || c->content_drag_win == w ||
        c->dnd_source == w || c->dnd_over == w) return 0;
    if (c->layouts[slot].desk == desk) return 1;
    comp_finish_motion(c);
    leave_desktop_group(c,w->gid);
    int resplit = c->split[c->layouts[slot].desk] != c->split[desk];
    c->layouts[slot].desk = desk;
    w->visible = !w->minimized && desk == c->desk;
    if (resplit && c->layouts[slot].tile != SNAP_NONE)
        comp_snap_window(c,w,c->layouts[slot].tile);
    w->anim = 0;
    if (c->last_tb_click_win == w) c->last_tb_click_win = NULL;
    if (c->focused == w || (!c->focused && w->visible)) comp_focus_top(c);
    c->windows_changed = c->full_redraw = 1;
    return 1;
}

void comp_activate_window(compositor_t *c, unsigned gid)
{
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w->gid != gid || w->chromeless || !w->presented) continue;
        /* Unsaved-document review and launch activation can target an
         * off-desk window. Bring its desk forward before asking for input. */
        if (!comp_switch_desk(c,comp_window_desk(c,w))) return;
        int restoring = w->minimized;
        int switching = !restoring && w != c->focused;
        if (restoring) {
            leave_desktop_group(c,w->gid);
            set_minimized(c,w,0);
        }
        comp_raise_window(c, w);
        if (restoring) comp_start_motion(c,w,MOTION_RESTORE,(glyph_rect_t){0});
        if (switching && c->focused == w) comp_start_focus_anim(c);
        return;
    }
}

/* All previews, restores and resize requests share exact partition
 * boundaries. Right and bottom take any extra pixel on odd-sized modes. */
static glyph_rect_t tile_rect(compositor_t *c, int desk, enum snap_edge edge)
{
    glyph_rect_t r = {0, TOPBAR_HEIGHT, c->fb.w,
                      c->fb.h - TOPBAR_HEIGHT - WORK_BOTTOM_RESERVE};
    if (edge == SNAP_TOP || edge == SNAP_NONE) return r;
    int split = c->split[desk];
    int left = split < 0 ? r.w/3 : split > 0 ? r.w-r.w/3 : r.w/2;
    if (edge == SNAP_RIGHT || edge == SNAP_NE || edge == SNAP_SE) {
        r.x = left;
        r.w -= left;
    } else r.w = left;
    if (edge == SNAP_SW || edge == SNAP_SE) {
        r.y += r.h/2;
        r.h -= r.h/2;
    } else if (edge == SNAP_NW || edge == SNAP_NE) r.h /= 2;
    return r;
}

glyph_rect_t comp_snap_rect(compositor_t *c, enum snap_edge edge)
{
    return tile_rect(c,c->desk,edge);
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

int comp_place_window(compositor_t *c, glyph_window_t *w, unsigned flags)
{
    glyph_rect_t area = comp_snap_rect(c, SNAP_TOP);
    int dx = area.w - w->surf_w, dy = area.h - w->surf_h;
    w->x = dx / 2;
    w->y = area.y + (dy > 0 ? dy / 2 : 0);
    /* Center a floating frame in one half regardless of the desk's tile
     * ratio. A wide frame hugs its outer edge with up to 8px of inset. */
    unsigned side = flags & (LUMEN_WIN_FLAG_PREFER_LEFT | LUMEN_WIN_FLAG_PREFER_RIGHT);
    if (side == LUMEN_WIN_FLAG_PREFER_LEFT || side == LUMEN_WIN_FLAG_PREFER_RIGHT) {
        int right = side == LUMEN_WIN_FLAG_PREFER_RIGHT;
        int mid = area.w / 2;
        int space = (right ? area.w - mid : mid) - w->surf_w;
        if (space >= 0)
            w->x = (right ? mid : 0) + space / 2;
        else {
            int inset = clamp(dx / 2, 0, 8);
            w->x = right && dx > 0 ? dx - inset : inset;
        }
        return 1;
    }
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
    return 0;
}

void comp_snap_window(compositor_t *c, glyph_window_t *w, enum snap_edge edge)
{
    if (!w || !w->resizable || edge == SNAP_NONE) return;
    int slot = layout_index(c,w->gid);
    if (slot < 0) return;
    glyph_rect_t r = tile_rect(c,c->layouts[slot].desk,edge);
    int cw = r.w - FRAME_W;
    int ch = r.h - FRAME_H;
    if (cw < 64 || ch < 48) return;
    c->layouts[slot].tile = edge;
    comp_start_motion(c,w,MOTION_RESIZE,r);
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
    comp_start_motion(c,w,MOTION_RESIZE,(glyph_rect_t){w->restore_x,w->restore_y,
                      w->restore_cw+FRAME_W,w->restore_ch+FRAME_H});
    c->layouts[layout_index(c,w->gid)].tile = SNAP_NONE;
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
    if (c->frame == FRAME_DESKS) {
        c->repaint = 1;
        c->desk_renaming = c->desk_press = 0;
    }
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
    c->layouts[layout_index(c,w->gid)].tile = SNAP_NONE;
    w->maximized = w->restore_cw = 0;
    if (moved) comp_damage_window(c,w);
    if (resize) lumen_proxy_request_resize(w,r.w - FRAME_W,r.h - FRAME_H);
}

/* Session geometry is untrusted with respect to the current mode. Keep
 * the title reachable, and reestablish restore history for exact tiles. */
void comp_restore_frame(compositor_t *c, glyph_window_t *w, glyph_rect_t r)
{
    if (!w || w->chromeless || !w->gid) return;
    int desk = comp_window_desk(c,w);
    if (desk < 0 || r.w < 1 || r.h < 1) return;
    if (w->resizable) {
        glyph_rect_t area = comp_snap_rect(c,SNAP_TOP);
        if (area.w < FRAME_W+64 || area.h < FRAME_H+48) return;
        r.w = clamp(r.w,FRAME_W+64,area.w);
        r.h = clamp(r.h,FRAME_H+48,area.h);
        for (int i = SNAP_LEFT; i <= SNAP_SE; ++i) {
            glyph_rect_t a = tile_rect(c,desk,i);
            if (r.x == a.x && r.y == a.y && r.w == a.w && r.h == a.h) {
                comp_snap_window(c,w,i);
                return;
            }
        }
    } else {
        r.w = w->surf_w;
        r.h = w->surf_h;
    }
    position_frame(c,&r);
    apply_frame(c,w,r);
}

int comp_frame_step(compositor_t *c)
{
    return c->fine ? 1 : 4 * comp_scale_quarters(c->fb.w,c->fb.h);
}

/* Logical coordinates, shared by painting and hit testing. */
glyph_rect_t comp_desk_card(compositor_t *c, int desk)
{
    int width = comp_ui_width(c), height = c->fb.h*width/c->fb.w;
    int gap = 12, w = clamp((width-84)/DESK_COUNT,1,218);
    int h = clamp(height-144,72,166);
    int x = (width-(w+gap)*DESK_COUNT+gap)/2;
    return (glyph_rect_t){x+desk*(w+gap),(height-h)/2,w,h};
}

static void desk_key(compositor_t *c, unsigned char key)
{
    int d = c->desk_selection;
    int enter = key == '\r' || key == '\n';
    c->repaint = 1;
    if (c->desk_renaming) {
        size_t n = strlen(c->desk_edit);
        if (key == 27 || (enter && comp_set_desk_name(c,d,c->desk_edit)))
            c->desk_renaming = 0;
        else if ((key == 8 || key == 127) && n) c->desk_edit[n-1] = 0;
        else if (key >= ' ' && key <= '~' && n < DESK_NAME-1) {
            c->desk_edit[n] = key;
            c->desk_edit[n+1] = 0;
        }
    } else if (key == 27 || enter) {
        comp_cancel_frame(c);
        if (enter) comp_switch_desk(c,d);
    } else if (key == 'm' && c->focused && d != c->desk) {
        comp_cancel_frame(c);
        comp_move_to_desk(c,c->focused,d);
    } else if (key == 'r') {
        c->desk_renaming = 1;
        c->desk_edit[0] = 0;
    } else if (key >= '1' && key < '1'+DESK_COUNT) {
        c->desk_selection = key-'1';
    } else if (key == 0xf3 || key == 0xf2 || key == '\t') {
        c->desk_selection = (d+1)%DESK_COUNT;
    } else if (key == 0xf4 || key == 0xf1) {
        c->desk_selection = (d+DESK_COUNT-1)%DESK_COUNT;
    }
}

static void desk_pointer(compositor_t *c, int pressed, int left, int scroll, int moved)
{
    if (c->desk_renaming) {
        if (pressed) {
            c->desk_renaming = 0;
            c->repaint = 1;
        }
        return;
    }
    if (scroll) {
        desk_key(c,scroll > 0 ? 0xf4 : 0xf3);
        return;
    }
    int width = comp_ui_width(c);
    int x = c->cursor_x*width/c->fb.w, y = c->cursor_y*width/c->fb.w;
    int hit = 0;
    for (int i = 0; i < DESK_COUNT; ++i) {
        glyph_rect_t r = comp_desk_card(c,i);
        if (x >= r.x && x < r.x+r.w && y >= r.y && y < r.y+r.h) hit = i+1;
    }
    if (hit && (pressed || moved) && c->desk_selection != hit-1) {
        c->desk_selection = hit-1;
        c->repaint = 1;
    }
    if (pressed) {
        if (!hit || !(pressed & 1)) comp_cancel_frame(c);
        else c->desk_press = hit;
    } else if (!left && c->desk_press) {
        if (hit == c->desk_press) desk_key(c,'\r');
        c->desk_press = 0;
    }
}

int comp_frame_key(compositor_t *c, unsigned char key)
{
    if (!c->frame) return 0;
    if (c->frame == FRAME_DESKS) {
        desk_key(c,key);
        return 1;
    }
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

/* Suggest the frontmost eligible floating window. Never retile another
 * pair, unminimize something, or reach into a different desk. */
glyph_window_t *comp_tile_partner(compositor_t *c, glyph_window_t *w)
{
    for (int i = c->nwindows-1; i >= 0; --i) {
        glyph_window_t *v = c->windows[i];
        if (v != w && v->resizable && !v->chromeless && focusable(v) && !v->restore_cw)
            return v;
    }
    return NULL;
}

static void pair_tiles(compositor_t *c, glyph_window_t *w)
{
    glyph_window_t *other = comp_tile_partner(c,w);
    if (!other) return;
    enum snap_edge edge = c->layouts[layout_index(c,w->gid)].tile;
    if (edge == SNAP_NONE || edge == SNAP_TOP) {
        comp_snap_window(c,w,SNAP_LEFT);
        edge = SNAP_LEFT;
    }
    /* Horizontal neighbors are consecutive in enum snap_edge. */
    comp_snap_window(c,other,edge == SNAP_LEFT || edge == SNAP_NW || edge == SNAP_SW ?
                             edge+1 : edge-1);
}

static void resplit(compositor_t *c, int step)
{
    int *split = &c->split[c->desk];
    if (*split+step < -1 || *split+step > 1) return;
    *split += step;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        window_layout_t layout = c->layouts[layout_index(c,w->gid)];
        if (layout.desk == c->desk && layout.tile != SNAP_NONE && layout.tile != SNAP_TOP)
            comp_snap_window(c,w,layout.tile);
    }
}

int comp_arrange_key(compositor_t *c, char key)
{
    glyph_window_t *w = c->focused;
    if ((w && (w->chromeless || w->tag >= 0)) || c->drag_win || c->content_drag_win ||
        c->dnd_active || c->selecting || switcher_active() || c->confirmed) return 0;
    if (key == 'j') {
        comp_finish_motion(c);
        c->frame = FRAME_DESKS;
        c->desk_selection = c->desk;
        c->desk_renaming = c->desk_press = 0;
        c->last_tb_click_win = NULL;
        c->repaint = 1;
        return 1;
    }
    if (key == 'd') {
        toggle_desktop(c);
        return 1;
    }
    if (!w) return 0;
    if (!w->resizable && (key == 'r' || key == 'h' || (key >= '1' && key <= '9'))) return 0;
    switch (key) {
    case 'n': case 'p': cycle_window(c, key == 'n'); break;
    case 'g': begin_frame(c, w, FRAME_MOVE); break;
    case 'r': begin_frame(c, w, FRAME_RESIZE); break;
    case 'm': comp_minimize_window(c,w); break;
    case '1': comp_snap_window(c,w,SNAP_LEFT); break;
    case '2': comp_snap_window(c,w,SNAP_RIGHT); break;
    case '3': comp_toggle_maximize(c,w); break;
    case '4': case '5': case '6': case '7': comp_snap_window(c,w,SNAP_NW+key-'4'); break;
    case '8': case '9': resplit(c,key == '8' ? -1 : 1); break;
    case 'h': pair_tiles(c,w); break;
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

enum { WEST=1, EAST=2, NORTH=4, SOUTH=8 };

static int resize_edges(glyph_window_t *w, int x, int y)
{
    if (!w || w->chromeless || !w->resizable || w->maximized || comp_control_at(w,x,y))
        return 0;
    if (comp_grip_at(w,x,y)) return EAST | SOUTH;
    int dx = x-w->x, dy = y-w->y;
    return (dx < 4 ? WEST : dx >= w->surf_w-4 ? EAST : 0) |
           (dy < 4 ? NORTH : dy >= w->surf_h-4 ? SOUTH : 0);
}

static int pin_at(const compositor_t *c, int x, int y)
{
    for (int i=0; i<c->npins; ++i) {
        const desktop_pin_t *p = &c->pins[i];
        if (x>=p->x && x<p->x+p->image.w && y>=p->y && y<p->y+p->image.h) return i+1;
    }
    return 0;
}

enum glyph_cursor_shape comp_cursor_shape(compositor_t *c)
{
    if (studio_active() || switcher_active() || c->frame) return GLYPH_CURSOR_ARROW;
    if (c->selecting) return GLYPH_CURSOR_SELECT;
    if (c->dragging || c->dnd_active) return GLYPH_CURSOR_MOVE;
    if (c->pressed) return GLYPH_CURSOR_HAND;
    int x = c->cursor_x, y = c->cursor_y;
    glyph_window_t *w = c->content_drag_win ? c->content_drag_win : comp_window_at(c,x,y);
    if (!w && pin_at(c,x,y)) return GLYPH_CURSOR_HAND;
    if (!c->content_drag_win) {
        switch (c->resizing ? c->resizing : resize_edges(w,x,y)) {
        case WEST: case EAST: return GLYPH_CURSOR_EW;
        case NORTH: case SOUTH: return GLYPH_CURSOR_NS;
        case NORTH|WEST: case SOUTH|EAST: return GLYPH_CURSOR_NWSE;
        case NORTH|EAST: case SOUTH|WEST: return GLYPH_CURSOR_NESW;
        }
        if (comp_control_at(w,x,y)) return GLYPH_CURSOR_HAND;
    }
    /* Only the built-in PTY and the standalone Terminal have a known text
     * grid. Avoid the latter's title, footer and scrollbar. */
    if (w && (w->tag >= 0 || (!w->chromeless && !strcmp(w->title,"Terminal"))) &&
        (c->content_drag_win || (y >= w->y+GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH &&
        y < w->y+w->surf_h-(w->chromeless ? 0 : 36) && x < w->x+w->surf_w-14)))
        return GLYPH_CURSOR_TEXT;
    return GLYPH_CURSOR_ARROW;
}

static void size_window(compositor_t *c, int left)
{
    glyph_window_t *w = c->drag_win;
    int edges = c->resizing, dx = c->cursor_x-c->drag_dx, dy = c->cursor_y-c->drag_dy;
    glyph_rect_t r = {w->x,w->y,w->surf_w,w->surf_h};
    /* Mirror leading edges into the same work area for size constraints.
     * Anchor the far side after clamping and preserve the untouched axis. */
    glyph_rect_t area = comp_snap_rect(c,SNAP_TOP);
    if (edges & WEST) r.x = area.w - (w->x+w->surf_w);
    if (edges & NORTH) r.y = 2*area.y+area.h - (w->y+w->surf_h);
    r.w += edges & WEST ? -dx : dx;
    r.h += edges & NORTH ? -dy : dy;
    resize_frame(c, w, &r);
    if (!(edges & (EAST|WEST))) r.w = w->surf_w;
    if (!(edges & (NORTH|SOUTH))) r.h = w->surf_h;
    if (edges & WEST) r.x = w->x+w->surf_w-r.w;
    if (edges & NORTH) r.y = w->y+w->surf_h-r.h;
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
            int east = x >= c->fb.w-SNAP_EDGE_PX;
            if (east || x <= SNAP_EDGE_PX) {
                if (y <= TOPBAR_HEIGHT+24) c->snap = east ? SNAP_NE : SNAP_NW;
                else if (y >= c->fb.h-WORK_BOTTOM_RESERVE) c->snap = east ? SNAP_SE : SNAP_SW;
                else c->snap = east ? SNAP_RIGHT : SNAP_LEFT;
            } else if (y <= TOPBAR_HEIGHT) c->snap = SNAP_TOP;
        }
        comp_damage_window(c,w);
        if (c->snap != SNAP_NONE) comp_add_dirty(c, comp_snap_rect(c, c->snap));
    }
    if (!left) {
        if (c->dragging) c->repaint = 1; /* restore glass; lower caches still match */
        if (c->snap != SNAP_NONE) {
            comp_snap_window(c, w, c->snap);
        } else if (c->dragging) {
            c->layouts[layout_index(c,w->gid)].tile = SNAP_NONE;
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
    if (pressed || scroll) comp_finish_motion(c);
    c->prev_buttons = buttons;
    int spd = clamp(glyph_theme_pointer_speed(), 50, 400);
    int ox = c->cursor_x, oy = c->cursor_y;
    int x = c->cursor_x = clamp(ox + dx * spd / 100, 0, c->fb.w - 1);
    int y = c->cursor_y = clamp(oy + dy * spd / 100, 0, c->fb.h - 1);
    glyph_window_t *w = comp_window_at(c, x, y);
    if (studio_active()) {
        studio_mouse(c,pressed,scroll,x != ox || y != oy);
        return;
    }
    if (switcher_active()) {
        switcher_mouse(c, pressed, scroll, x != ox || y != oy);
        return;
    }
    if (c->frame == FRAME_DESKS) {
        desk_pointer(c,pressed,left,scroll,x != ox || y != oy);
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
    if (c->pin_pressed) {
        if (!left) {
            int pressed_pin = c->pin_pressed;
            c->pin_pressed = 0;
            if (!w && pressed_pin == pin_at(c,x,y))
                comp_invoke(c,c->pins[pressed_pin-1].id);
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
            c->pin_pressed = pin_at(c,x,y);
            if (c->pin_pressed) return;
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
    int edges = resize_edges(w,x,y);
    if (!edges && !w->chromeless && y < w->y + GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH) {
        title_press(c, w);
        return;
    }
    comp_raise_window(c, w);
    if (edges) {
        c->drag_win = w;
        c->resizing = edges;
        c->drag_dx = x;
        c->drag_dy = y;
        c->last_tb_click_win = NULL;
        size_window(c,1);
        return;
    }
    if (w->on_mouse_down) {
        c->content_drag_win = w;
        w->on_mouse_down(w, x - w->x, y - w->y);
    }
}
