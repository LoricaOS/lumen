/* lumen_server.c — Lumen external window protocol server */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/mman.h>

#include <glyph.h>
#include "compositor.h"
#include "lumen_server.h"
#include "error_viewer.h"
#include "menu.h"
#include "switcher.h"
#include "studio.h"
#include "projects.h"
#include "lumen_proto.h"
#include <panel_theme.h>
#include <lumen_client.h>   /* lumen_read_full (large SET_MENU body) */

/* LUMEN_MAX_CLIENTS lives in lumen_server.h (main.c sizes its idle-poll
 * fd array with it). */
#define LUMEN_MAX_WINDOWS_PER_CLIENT 8

typedef struct proxy_window proxy_window_t;

typedef struct {
    int             fd;
    uint64_t        attempt;    /* verified at accept; never re-resolve by PID */
    proxy_window_t *windows[LUMEN_MAX_WINDOWS_PER_CLIENT];
    int             nwindows;
    uint32_t        next_id;
    int             is_panel;   /* created a panel (the dock) → gets the window list */
    int             is_shell;   /* created a top-anchored panel (the desktop
                                  * shell) → gets LUMEN_EV_MENU_STATE pushes */
    int             shell_peer; /* verified Vigil child, not inferred from panel shape */
    int             mixing;     /* opt-in lasts at most this connection */
    unsigned        menu_target; /* desktop gid at the last explicit activation */
    lumen_set_menu_t last_menu;
} lumen_client_t;

struct proxy_window {
    glyph_window_t *win;
    lumen_client_t *client;
    uint32_t        id;
    int             memfd;
    void           *shared;
    int             left_down;
    lumen_work_t    work;
    uint32_t        transfer;
    int             modified;
    int             placed;     /* explicit initial side, before first DAMAGE */
    int             navigating;
    unsigned        nav_focus;   /* focused window at Alt+/; zero for the desktop */
    lumen_set_menu_t menu;      /* shown in the top bar while focused */
    unsigned        anchor;     /* LUMEN_PANEL_* — only meaningful for panels,
                                 * remembered so RESIZE_SELF (dropdown grow/
                                 * shrink) repositions correctly. */
};

static lumen_client_t *s_clients[LUMEN_MAX_CLIENTS];
static int              s_ncli;
static int              s_pending = -1;

static void panel_theme(int fd)
{
    lumen_panel_theme_t snapshot = glyph_panel_snapshot();
    lumen_msg_hdr_t hdr = { LUMEN_EV_PANEL_THEME, sizeof(snapshot) };
    if (!lumen_write_full(fd,&hdr,sizeof(hdr)))
        lumen_write_full(fd,&snapshot,sizeof(snapshot));
}

/* ── Proxy window callbacks ─────────────────────────────────────────── */

static int request_close(proxy_window_t *pw)
{
    /* Never spin waiting for a stalled reader or start a timer after a
     * failed write. A partial frame is not a usable event stream. */
    struct {
        lumen_msg_hdr_t hdr;
        lumen_close_request_t ev;
    } frame = {{LUMEN_EV_CLOSE_REQUEST, sizeof(frame.ev)}, {pw->id}};
    ssize_t n = write(pw->client->fd, &frame, sizeof(frame));
    if (n > 0 && (size_t)n != sizeof(frame)) {
        close(pw->client->fd);
        pw->client->fd = -1; /* discard proxies at next tick, outside the callback */
    }
    return n == (ssize_t)sizeof(frame);
}

static void proxy_on_close(glyph_window_t *win)
{
    request_close(win->priv);
}

/* The callback is private to this unit and installed on every proxy.
 * Built-in windows can have an unrelated priv, including a terminal. */
static proxy_window_t *proxy_for_window(glyph_window_t *win)
{
    return win && win->on_close == proxy_on_close ? win->priv : NULL;
}

const lumen_work_t *lumen_window_work(glyph_window_t *win)
{
    proxy_window_t *pw=proxy_for_window(win);
    return pw && pw->work.kind ? &pw->work : NULL;
}

static void proxy_on_key(glyph_window_t *win, char key)
{
    proxy_window_t *pw = win->priv;
    lumen_msg_hdr_t hdr = { LUMEN_EV_KEY, sizeof(lumen_key_event_t) };
    lumen_key_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = pw->id;
    ev.keycode   = (uint32_t)(uint8_t)key;
    ev.pressed   = 1;
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

static uint8_t pointer_modifiers;
void lumen_pointer_modifiers(uint8_t bits)
{
    pointer_modifiers=bits & (LUMEN_MOD_CTRL | LUMEN_MOD_SHIFT);
}

static void send_mouse_event_scroll(proxy_window_t *pw, int win_x, int win_y,
                                    uint8_t buttons, uint8_t evtype,
                                    int8_t scroll)
{
    /* Chromeless panels: window-local coords ARE client-area coords. */
    int border = pw->win->chromeless ? 0 : GLYPH_BORDER_WIDTH;
    int titleh = pw->win->chromeless ? 0 : GLYPH_TITLEBAR_HEIGHT;
    int cx = win_x - border;
    int cy = win_y - titleh - border;
    lumen_msg_hdr_t hdr = { LUMEN_EV_MOUSE, sizeof(lumen_mouse_event_t) };
    lumen_mouse_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = pw->id;
    ev.x         = cx;
    ev.y         = cy;
    ev.buttons   = buttons;
    ev.evtype    = evtype;
    ev.scroll    = scroll;
    ev.modifiers = pointer_modifiers;
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

static void send_mouse_event(proxy_window_t *pw, int win_x, int win_y,
                              uint8_t buttons, uint8_t evtype)
{
    send_mouse_event_scroll(pw, win_x, win_y, buttons, evtype, 0);
}

static void proxy_on_mouse_down(glyph_window_t *win, int x, int y)
{
    proxy_window_t *pw = win->priv;
    if (pw->anchor == LUMEN_PANEL_TOP) {
        pw->navigating = 0;
        pw->client->menu_target = pw->client->last_menu.window_id;
    }
    pw->left_down = 1;
    send_mouse_event(pw, x, y, 1, LUMEN_MOUSE_DOWN);
}

static void proxy_on_mouse_move(glyph_window_t *win, int x, int y)
{
    proxy_window_t *pw = win->priv;
    send_mouse_event(pw, x, y, pw->left_down, LUMEN_MOUSE_MOVE);
}

static void proxy_on_mouse_up(glyph_window_t *win, int x, int y)
{
    proxy_window_t *pw = win->priv;
    pw->left_down = 0;
    send_mouse_event(pw, x, y, 0, LUMEN_MOUSE_UP);
}

/* Right-button press: same DOWN event, buttons=2 (clients that only
 * test `buttons & 1` keep ignoring it). */
static void proxy_on_mouse_rdown(glyph_window_t *win, int x, int y)
{
    send_mouse_event(win->priv, x, y, 2, LUMEN_MOUSE_DOWN);
}

/* Wheel: LUMEN_MOUSE_WHEEL with the signed delta. Clients that don't
 * handle wheel just ignore the evtype. */
static void proxy_on_mouse_wheel(glyph_window_t *win, int x, int y, int scroll)
{
    int8_t s = scroll > 127 ? 127 : (scroll < -128 ? -128 : (int8_t)scroll);
    send_mouse_event_scroll(win->priv, x, y, 0, LUMEN_MOUSE_WHEEL, s);
}

/* ── Drag-and-drop delivery (called from the compositor) ─────────────── */

/* Convert window-local coords to client-area coords (same math as
 * send_mouse_event) and emit a DnD event. */
static void dnd_client_xy(proxy_window_t *pw, int win_x, int win_y,
                          int32_t *cx, int32_t *cy)
{
    int border = pw->win->chromeless ? 0 : GLYPH_BORDER_WIDTH;
    int titleh = pw->win->chromeless ? 0 : GLYPH_TITLEBAR_HEIGHT;
    *cx = win_x - border;
    *cy = win_y - titleh - border;
}

void lumen_proxy_send_drag_over(glyph_window_t *win, int x, int y, uint8_t op)
{
    proxy_window_t *pw = proxy_for_window(win);
    if (!pw) return;
    lumen_msg_hdr_t hdr = { LUMEN_EV_DRAG_OVER, sizeof(lumen_drag_over_t) };
    lumen_drag_over_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = pw->id;
    dnd_client_xy(pw, x, y, &ev.x, &ev.y);
    ev.op = op;
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

void lumen_proxy_send_drag_leave(glyph_window_t *win)
{
    proxy_window_t *pw = proxy_for_window(win);
    if (!pw) return;
    lumen_msg_hdr_t hdr = { LUMEN_EV_DRAG_LEAVE, sizeof(lumen_drag_leave_t) };
    lumen_drag_leave_t ev = { pw->id };
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

void lumen_proxy_send_drop(glyph_window_t *win, int x, int y, uint8_t op,
                           const char *path)
{
    proxy_window_t *pw = proxy_for_window(win);
    if (!pw) return;
    lumen_msg_hdr_t hdr = { LUMEN_EV_DROP, sizeof(lumen_drop_event_t) };
    lumen_drop_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = pw->id;
    dnd_client_xy(pw, x, y, &ev.x, &ev.y);
    ev.op = op;
    snprintf(ev.path, sizeof(ev.path), "%s", path ? path : "");
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

/* ── Focus notification (public — called from compositor) ────────────── */

void lumen_proxy_notify_focus(glyph_window_t *win, int focused)
{
    proxy_window_t *pw = proxy_for_window(win);
    if (!pw) return;
    if (!focused && pw->anchor == LUMEN_PANEL_TOP) {
        pw->navigating = 0;
        pw->client->menu_target = 0;
    }
    lumen_msg_hdr_t hdr = { LUMEN_EV_FOCUS, sizeof(lumen_focus_event_t) };
    lumen_focus_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = pw->id;
    ev.focused   = (uint8_t)focused;
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

/* ── CREATE_WINDOW / CREATE_PANEL shared core ─────────────────────────── */

/* Allocate a chromeless glyph_window whose surface IS the client area.
 *
 * want_surface=0 leaves surface.buf NULL — for proxy windows that composite
 * directly from the client's shared buffer (caller sets win->blit_src).
 * This avoids glyph_window_create's chrome-padded surface alloc entirely:
 * the old path allocated a chrome-padded buffer, freed it, allocated a
 * tight one, and the proxy path then freed THAT too — ~2 full-window
 * malloc/free churns per window open, which musl couldn't fully reuse
 * (size-class mismatch) → a steady per-open VmSize leak. want_surface=1
 * (dropdown terminal) still gets a tight client-sized buffer.
 */
static glyph_window_t *make_chromeless_window(int w, int h, int want_surface)
{
    glyph_window_t *win = calloc(1, sizeof(*win));
    if (!win) return NULL;

    /* Initialize the fields glyph_window_create would have set, minus the
     * chrome-padded surface allocation. */
    win->client_w = w;
    win->client_h = h;
    win->surf_w   = w;
    win->surf_h   = h;
    win->surface.w     = w;
    win->surface.h     = h;
    win->surface.pitch = w;
    win->surface.buf   = NULL;
    if (want_surface) {
        win->surface.buf = calloc((unsigned)(w * h), sizeof(uint32_t));
        if (!win->surface.buf) { free(win); return NULL; }
    }

    win->visible    = 1;
    win->presented  = 1;   /* caller (proxy) overrides to 0 for defer-present */
    win->chromeless = 1;
    win->frosted    = 0;   /* no blur/tint — opaque blit so own pixels show */
    win->closeable  = 0;
    win->tag        = -1;  /* sentinel (matches glyph_window_create) */
    win->has_dirty  = 1;
    win->dirty_rect.x = 0;
    win->dirty_rect.y = 0;
    win->dirty_rect.w = w;
    win->dirty_rect.h = h;
    return win;
}

/* Window style for handle_create_common */
#define WSTYLE_NORMAL     0  /* chrome, centered, focused */
#define WSTYLE_PANEL      1  /* chromeless, bottom-anchored, never focused */
#define WSTYLE_FULLSCREEN 2  /* chromeless, fb-sized at 0,0, focused */

/* Build a proxy_window + glyph_window, register with compositor, send the
 * lumen_window_created_t reply with SCM_RIGHTS memfd. style selects
 * geometry, chrome, and focus behavior (WSTYLE_*). anchor (LUMEN_PANEL_*)
 * only matters when style == WSTYLE_PANEL. */
static int handle_create_common(compositor_t *comp, lumen_client_t *cli,
                                int w, int h, const char *title, int style,
                                unsigned flags, unsigned anchor)
{
    if (cli->nwindows >= LUMEN_MAX_WINDOWS_PER_CLIENT || comp->nwindows == MAX_WINDOWS ||
        !cli->next_id || comp->next_gid == UINT32_MAX)
        goto err_reply;

    if (style == WSTYLE_FULLSCREEN) {
        /* Request dims are ignored; the reply tells the client the real
         * size and recv_created_reply sizes its buffers from the reply. */
        w = comp->fb.w;
        h = comp->fb.h;
    } else if (style == WSTYLE_PANEL) {
        /* Clamp to the screen (mirrors handle_resize_self) — also lets a
         * panel client learn the real fb dimensions by requesting an
         * oversized panel and reading back the clamped reply, the same way
         * a fullscreen window's reply reveals fb.w/fb.h. */
        if (w > comp->fb.w) w = comp->fb.w;
        if (h > comp->fb.h) h = comp->fb.h;
    }

    size_t bufsz = (size_t)w * h * sizeof(uint32_t);

    int memfd = memfd_create("lumen_win", 0);
    if (memfd < 0) {
        dprintf(2, "[LUMEN-SRV] memfd_create failed errno=%d\n", errno);
        goto err_reply;
    }
    if (ftruncate(memfd, (off_t)bufsz) < 0) {
        dprintf(2, "[LUMEN-SRV] ftruncate(%lu) failed errno=%d\n",
            (unsigned long)bufsz, errno);
        close(memfd); goto err_reply;
    }

    void *shared = mmap(NULL, bufsz, PROT_READ, MAP_SHARED, memfd, 0);
    if (shared == MAP_FAILED) {
        dprintf(2, "[LUMEN-SRV] mmap failed errno=%d bufsz=%lu\n",
            errno, (unsigned long)bufsz);
        close(memfd); goto err_reply;
    }

    proxy_window_t *pw = calloc(1, sizeof(*pw));
    if (!pw) { munmap(shared, bufsz); close(memfd); goto err_reply; }

    pw->client = cli;
    pw->id     = cli->next_id++;
    pw->memfd  = memfd;
    pw->shared = shared;
    pw->anchor = anchor;

    if (style == WSTYLE_PANEL || style == WSTYLE_FULLSCREEN) {
        /* No surface.buf: the compositor reads the client's shared buffer
         * directly (blit_src). Chromeless windows have no chrome to draw,
         * so this needs no second copy and no per-frame memcpy — a
         * fullscreen launcher avoids a ~4 MB buffer plus the alloc churn. */
        pw->win = make_chromeless_window(w, h, 0 /* want_surface */);
        if (pw->win) {
            /* Panels and fullscreen clients can use the same backdrop. */
            pw->win->frosted = 1;
            pw->win->blit_src = pw->shared;
        }
    } else {
        char tbuf[64];
        memset(tbuf, 0, sizeof(tbuf));
        if (title) strncpy(tbuf, title, sizeof(tbuf) - 1);
        pw->win = glyph_window_create(tbuf, w, h);
    }
    if (!pw->win) {
        dprintf(2, "[LUMEN-SRV] window alloc failed (style=%d)\n", style);
        free(pw); munmap(shared, bufsz); close(memfd); goto err_reply;
    }

    /* Chromeless panels/launcher can't resize; only chromed windows opt in. */
    pw->win->resizable = (flags & LUMEN_WIN_FLAG_RESIZABLE) && !pw->win->chromeless;
    pw->win->glass_pixels = !!(flags & LUMEN_WIN_FLAG_GLASS);
    /* Panels are system chrome (the dock) — always on top; regular windows
     * opt in via LUMEN_WIN_FLAG_ONTOP. The fullscreen launcher stays normal. */
    pw->win->always_on_top = style == WSTYLE_PANEL || (flags & LUMEN_WIN_FLAG_ONTOP);
    if (style == WSTYLE_PANEL) {
        if (anchor == LUMEN_PANEL_TOP) {
            cli->is_shell = 1;  /* the desktop shell wants focused-menu pushes */
            memset(&cli->last_menu, 0, sizeof(cli->last_menu));
        } else
            cli->is_panel = 1; /* the dock wants the window list */
    }

    /* Created but not yet drawn: stay unpresented until the first DAMAGE so
     * the uninitialized (zero) buffer never flashes — fixes the launcher's
     * black-flash-on-open. */
    pw->win->presented     = 0;

    pw->win->priv          = pw;
    pw->win->on_close      = proxy_on_close;
    pw->win->on_mouse_down  = proxy_on_mouse_down;
    pw->win->on_mouse_move  = proxy_on_mouse_move;
    pw->win->on_mouse_up    = proxy_on_mouse_up;
    pw->win->on_mouse_rdown = proxy_on_mouse_rdown;
    pw->win->on_mouse_wheel = proxy_on_mouse_wheel;
    /* Panels never own focus or receive ordinary typing. Alt+/ is
     * routed explicitly to the verified shell, not via on_key. */
    if (style != WSTYLE_PANEL)
        pw->win->on_key = proxy_on_key;

    if (style == WSTYLE_PANEL && anchor == LUMEN_PANEL_TOP) {
        /* Stay flush with the top even while a popup is open. C_PANEL_CLEAR
         * leaves unused parts of the expanded panel untouched. */
        pw->win->x = (comp->fb.w - pw->win->surf_w) / 2;
        pw->win->y = BAR_MARGIN_TOP;
    } else if (style == WSTYLE_PANEL) {
        /* Bottom-anchored, horizontally centered. Margin matches old dock. */
        pw->win->x = (comp->fb.w - pw->win->surf_w) / 2;
        pw->win->y = comp->fb.h - pw->win->surf_h - 10;
    } else if (style == WSTYLE_FULLSCREEN) {
        pw->win->x = 0;
        pw->win->y = 0;
    } else {
        pw->placed = comp_place_window(comp, pw->win, flags);
    }

    comp_add_window(comp, pw->win);
    glyph_window_mark_all_dirty(pw->win);

    cli->windows[cli->nwindows++] = pw;

    /* Reply: lumen_window_created_t + memfd via SCM_RIGHTS */
    lumen_window_created_t reply_data = {
        .status    = 0,
        .window_id = pw->id,
        .width     = (uint32_t)w,
        .height    = (uint32_t)h,
        .x         = pw->win->x,
        .y         = pw->win->y,
    };
    lumen_msg_hdr_t rhdr = { 0, sizeof(reply_data) };

    char cmsgbuf[CMSG_SPACE(sizeof(int))];
    struct iovec iov[2] = {
        { .iov_base = &rhdr,       .iov_len = sizeof(rhdr)       },
        { .iov_base = &reply_data, .iov_len = sizeof(reply_data) },
    };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov        = iov;
    msg.msg_iovlen     = 2;
    msg.msg_control    = cmsgbuf;
    msg.msg_controllen = sizeof(cmsgbuf);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &memfd, sizeof(int));
    msg.msg_controllen = cmsg->cmsg_len;

    if (sendmsg(cli->fd, &msg, 0) < 0)
        dprintf(2, "[LUMEN-SRV] sendmsg reply failed errno=%d\n", errno);
    else if (style == WSTYLE_PANEL && pw->win->glass_pixels)
        panel_theme(cli->fd);
    return 1;

err_reply: {
        lumen_window_created_t err_data = { .status = EIO };
        lumen_msg_hdr_t ehdr = { 0, sizeof(err_data) };
        write(cli->fd, &ehdr,     sizeof(ehdr));
        write(cli->fd, &err_data, sizeof(err_data));
        return 0;
    }
}

static int handle_create_window(compositor_t *comp, lumen_client_t *cli,
                                  const lumen_create_window_t *req)
{
    int style = (req->flags & LUMEN_WIN_FLAG_FULLSCREEN)
                    ? WSTYLE_FULLSCREEN : WSTYLE_NORMAL;
    int w = req->width, h = req->height;
#ifdef LUMEN_WIN_FLAG_ADAPTIVE
    /* The published 1.x SDK predates this optional flag. */
    if (style == WSTYLE_NORMAL && (req->flags & LUMEN_WIN_FLAG_ADAPTIVE))
        comp_adapt_size(comp, &w, &h);
#endif
    return handle_create_common(comp, cli, w, h, req->title, style,
                                req->flags, LUMEN_PANEL_BOTTOM);
}

static int handle_create_panel(compositor_t *comp, lumen_client_t *cli,
                                 const lumen_create_panel_t *req)
{
    return handle_create_common(comp, cli, req->width, req->height, NULL,
                                WSTYLE_PANEL, req->flags & LUMEN_WIN_FLAG_GLASS, req->anchor);
}

static int handle_invoke(compositor_t *comp, lumen_client_t *cli, const lumen_invoke_t *req)
{
    char name[33];
    memcpy(name, req->name, 32);
    name[32] = '\0';
    if (!strcmp(name,"project-here")) {
        proxy_window_t *pw=proxy_for_window(comp->focused);
        if (pw && pw->client==cli && pw->work.kind==LUMEN_WORK_FILES)
            projects_new(comp,pw->work.paths[pw->work.active]);
        return 1;
    }
    comp_invoke(comp, name);
    return 1;
}

/* ── Helpers ─────────────────────────────────────────────────────────── */

static proxy_window_t *find_proxy(lumen_client_t *cli, uint32_t id)
{
    for (int i = 0; i < cli->nwindows; i++)
        if (cli->windows[i]->id == id)
            return cli->windows[i];
    return NULL;
}

static int handle_damage(compositor_t *comp, lumen_client_t *cli,
                           uint32_t window_id)
{
    proxy_window_t *pw = find_proxy(cli, window_id);
    if (!pw) return 0;
    /* First DAMAGE = first frame is ready → reveal the window (it was
     * created unpresented so its uninitialized buffer never flashed). The
     * 0→1 transition also kicks off the window's open (scale+fade) animation.
     * Its first paint damages the new footprint like any other frame.
     * comp_raise_window handles any actual change in stacking order. */
    if (!pw->win->presented) {
        pw->win->presented = 1;
        if (cli->attempt && glyph_launch_present(&comp->launches,cli->attempt,pw->win->gid))
            dprintf(2,"[LUMEN] first frame attempt=%llu gid=%u\n",
                    (unsigned long long)cli->attempt,pw->win->gid);
        comp->windows_changed = 1;
        projects_present(comp,pw->win,cli->attempt,pw->placed);
        if (pw->win->visible && !pw->win->minimized) {
            comp_raise_window(comp, pw->win);
            comp_start_open_anim(pw->win);
        }
    }
    if (pw->win->blit_src) {
        /* Panels and the launcher are direct-mapped, with no local copy. */
        glyph_window_mark_all_dirty(pw->win);
    } else {
        glyph_rect_t r = comp_snapshot(comp,pw->win,pw->shared);
        if (glyph_rect_empty(r)) return pw->win->has_dirty;
        glyph_window_mark_dirty_rect(pw->win,r);
    }
    return 1;
}

static int handle_set_admin(compositor_t *comp, lumen_client_t *cli,
                            const lumen_set_admin_t *req)
{
    proxy_window_t *pw = find_proxy(cli, req->window_id);
    if (!pw) return 0;  /* not this client's window — ignore */
    int admin = req->admin ? 1 : 0;
    if (pw->win->admin == admin) return 0;  /* no change */
    pw->win->admin = admin;
    glyph_window_mark_all_dirty(pw->win);
    comp->full_redraw = 1;
    dprintf(2, "[LUMEN] window %u admin=%d\n", req->window_id, admin);
    return 1;
}

static int handle_set_menu(compositor_t *comp, lumen_client_t *cli,
                           const lumen_set_menu_t *req)
{
    proxy_window_t *pw = find_proxy(cli, req->window_id);
    if (!pw) return 0;  /* not this client's window — ignore */
    if (!memcmp(&pw->menu,req,sizeof(*req))) return 0;
    pw->menu = *req;
    /* A focused app can publish after its first DAMAGE, without another
     * stack change. The shell owns the pixels; no full repaint is needed. */
    if (comp->focused == pw->win) {
        lumen_shell_key(comp,0);
        for (int i = 0; i < s_ncli; ++i) s_clients[i]->menu_target = 0;
        lumen_server_push_focused_menu(comp);
        if (switcher_active()) switcher_refresh(comp);
    }
    return 1;
}

/* ── Top-bar app-menu accessors (used by main.c's compositor loop) ────── */

int lumen_window_dirty_document(glyph_window_t *win)
{
    proxy_window_t *pw = proxy_for_window(win);
    return pw && pw->modified;
}

/* Zero selects the whole session. Quit, like sign-out, never queues
 * another close behind a user's pending review. */
static int review_changes(compositor_t *comp, uint64_t attempt)
{
    for (int i = comp->nwindows-1; i >= 0; --i) {
        proxy_window_t *pw = proxy_for_window(comp->windows[i]);
        if (pw && pw->modified && !pw->win->chromeless &&
            (!attempt || pw->client->attempt == attempt)) {
            comp_activate_window(comp,pw->win->gid);
            proxy_on_close(pw->win);
            dprintf(2,"[LUMEN] review unsaved document\n");
            return 1;
        }
    }
    return 0;
}

int lumen_review_changes(compositor_t *comp)
{
    return review_changes(comp,0);
}

const lumen_set_menu_t *lumen_focused_menu(compositor_t *comp)
{
    proxy_window_t *pw = proxy_for_window(comp->focused);
    return pw && !pw->win->chromeless && pw->menu.col_count ? &pw->menu : NULL;
}

int lumen_run_command(compositor_t *comp, uint32_t command)
{
    if (comp->drag_win || comp->content_drag_win || comp->dnd_active || comp->selecting)
        return 0;
    const lumen_set_menu_t *menu = lumen_focused_menu(comp);
    if (!menu) return 0;
    proxy_window_t *pw = proxy_for_window(comp->focused);
    /* Use this window's own published menu, in its local ID namespace. */
    if (!menu_matches(menu,pw->id,pw->id,command)) return 0;
    if (menu_invoke(pw->client->fd,pw->id,command))
        dprintf(2,"[LUMEN-SRV] shortcut: write errno=%d\n",errno);
    return 1;
}

/* Keep the document focused so its menu remains valid while navigating.
 * A notification can also expand the panel; height alone must never
 * divert input. Only an explicit local chord enables navigation. */
int lumen_shell_key(compositor_t *comp, unsigned key)
{
    unsigned focus = comp->focused ? comp->focused->gid : 0;
    int accept = key == '\r' || key == '\n' || key == ' ';
    int navigate = accept || key == '\t' || (key >= 0xf1 && key <= 0xf4);
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (!cli->shell_peer || !cli->is_shell || cli->fd < 0) continue;
        for (int j = 0; j < cli->nwindows; ++j) {
            proxy_window_t *pw = cli->windows[j];
            if (pw->anchor != LUMEN_PANEL_TOP || !pw->win->presented) continue;
            if (!pw->navigating) {
                if (key != SHELL_MENU_KEY || comp->drag_win || comp->content_drag_win ||
                    comp->selecting || comp->dnd_active || switcher_active() ||
                    (comp->focused && comp->focused->tag >= 0)) return 0;
                pw->navigating = 1;
                pw->nav_focus = focus;
            } else if (!navigate || pw->nav_focus != focus || switcher_active()) {
                lumen_proxy_notify_focus(pw->win,0);
                return key == 27 || key == SHELL_MENU_KEY;
            }
            if (accept) cli->menu_target = cli->last_menu.window_id;
            proxy_on_key(pw->win,(char)key);
            return 1;
        }
    }
    return 0;
}

/* Push the currently-focused window's menu to every is_shell client (the
 * desktop shell's top-bar app-menu). Called whenever comp->windows_changed
 * (focus/stacking changed) — same trigger as lumen_server_push_window_list,
 * see main.c's main loop. col_count=0 (window_id=0) if nothing is focused or
 * the focused window never published a menu — the shell shows nothing. */
void lumen_server_push_focused_menu(compositor_t *comp)
{
    /* Two different apps can both own local window 1. The shell compares
     * IDs to close its dropdown on focus changes, so send the desktop gid.
     * A new shell needs the current menu even if the last shell saw it. */
    proxy_window_t *pw = proxy_for_window(comp->focused);
    for (int i = 0; i < s_ncli; i++) {
        lumen_client_t *cli = s_clients[i];
        if (!cli || !cli->is_shell) continue;
        unsigned focus = comp->focused ? comp->focused->gid : 0;
        if (cli->menu_target != focus) cli->menu_target = 0;
        for (int j = 0; j < cli->nwindows; ++j) {
            proxy_window_t *panel = cli->windows[j];
            if (panel->navigating && panel->nav_focus != focus)
                lumen_proxy_notify_focus(panel->win,0);
        }
        if (menu_publish(cli->fd, &cli->last_menu, pw ? pw->win->gid : 0,
                         pw ? &pw->menu : NULL))
            dprintf(2, "[LUMEN-SRV] push_focused_menu: write errno=%d\n", errno);
    }
}

static int handle_drag_start(compositor_t *comp, lumen_client_t *cli,
                             const lumen_drag_start_t *req)
{
    proxy_window_t *pw = find_proxy(cli, req->window_id);
    if (!pw) return 0;  /* not this client's window — ignore */
    if (req->op != LUMEN_DND_MOVE && req->op != LUMEN_DND_COPY &&
        req->op != LUMEN_DND_EXTRACT) return 0;
    /* Labels can be elided. Never act on a truncated path. */
    if (req->path[0] != '/' || !memchr(req->path,0,sizeof(req->path))) return 0;
    char label[64];
    memcpy(label, req->label, sizeof(label)); label[sizeof(label) - 1] = '\0';
    comp_dnd_start(comp, pw->win, req->op, label, req->path);
    if (comp->dnd_source == pw->win) pw->left_down = 0;
    return 1;
}

static void stop_transfer(compositor_t *,uint32_t);

static int handle_destroy_window(compositor_t *comp, lumen_client_t *cli,
                                   uint32_t window_id)
{
    for (int i = 0; i < cli->nwindows; i++) {
        proxy_window_t *pw = cli->windows[i];
        if (pw->id != window_id) continue;
        if (pw->transfer) stop_transfer(comp,pw->transfer);

        /* Snapshot dimensions before comp_remove_window frees pw->win. */
        size_t bufsz = (size_t)pw->win->client_w * pw->win->client_h
                       * sizeof(uint32_t);

        /* comp_remove_window calls glyph_window_destroy(pw->win); after this
         * pw->win is dangling and must not be touched. */
        projects_forget(pw->win,pw->placed);
        comp_remove_window(comp, pw->win);

        munmap(pw->shared, bufsz);
        close(pw->memfd);
        free(pw);

        cli->windows[i] = cli->windows[--cli->nwindows];
        return 1;
    }
    return 0;
}

/* Send a lumen_window_created_t reply carrying `memfd` via SCM_RIGHTS (the
 * create/resize reply shape). memfd < 0 sends no ancillary fd (error reply). */
/* Send a reply frame (header + body) plus, optionally, a memfd.
 *
 * Client sockets are O_NONBLOCK (see the accept path), so sendmsg can send
 * FEWER bytes than asked — and a truncated frame desyncs the client for good:
 * it reads the partial body as the next header, sees op=0/len=0, consumes
 * nothing, and spins. That is the top-bar-freeze bug. Loop until the whole
 * frame is out, exactly like lumen_write_full does for pushes; SCM_RIGHTS
 * rides the first chunk (it needs at least one data byte with it). */
static void send_window_reply(int fd, const lumen_window_created_t *data, int memfd)
{
    lumen_msg_hdr_t rhdr = { 0, sizeof(*data) };
    uint8_t frame[sizeof(rhdr) + sizeof(*data)];
    memcpy(frame, &rhdr, sizeof(rhdr));
    memcpy(frame + sizeof(rhdr), data, sizeof(*data));

    size_t off = 0;
    while (off < sizeof(frame)) {
        struct iovec iov = { .iov_base = frame + off,
                             .iov_len  = sizeof(frame) - off };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov; msg.msg_iovlen = 1;

        char cmsgbuf[CMSG_SPACE(sizeof(int))];
        if (memfd >= 0 && off == 0) {
            msg.msg_control = cmsgbuf;
            msg.msg_controllen = sizeof(cmsgbuf);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type  = SCM_RIGHTS;
            cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &memfd, sizeof(int));
            msg.msg_controllen = cmsg->cmsg_len;
        }

        ssize_t n = sendmsg(fd, &msg, 0);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            continue;                     /* buffer full: the client is behind */
        dprintf(2, "[LUMEN-SRV] sendmsg reply failed errno=%d\n", errno);
        return;
    }
}

/* Client acked a LUMEN_EV_RESIZED: hand back a fresh buffer at the new client
 * size + resize the server-side chrome surface. Reply mirrors CREATE_WINDOW. */
static int handle_resize_buffer(compositor_t *comp, lumen_client_t *cli,
                                const lumen_resize_buffer_t *req)
{
    proxy_window_t *pw = find_proxy(cli, req->window_id);
    if (!pw || pw->win->chromeless) goto err;   /* panels/launcher: never resize */

    int nw = (int)req->width, nh = (int)req->height;
    if (nw < 64) nw = 64;
    if (nh < 48) nh = 48;
    if (nw > comp->fb.w) nw = comp->fb.w;
    if (nh > comp->fb.h) nh = comp->fb.h;

    size_t nbufsz = (size_t)nw * nh * sizeof(uint32_t);
    int memfd = memfd_create("lumen_win", 0);
    if (memfd < 0) goto err;
    if (ftruncate(memfd, (off_t)nbufsz) < 0) { close(memfd); goto err; }
    void *nshared = mmap(NULL, nbufsz, PROT_READ, MAP_SHARED, memfd, 0);
    if (nshared == MAP_FAILED) { close(memfd); goto err; }

    /* Capture old client-buffer size BEFORE glyph_window_resize overwrites it. */
    size_t obufsz = (size_t)pw->win->client_w * pw->win->client_h * sizeof(uint32_t);
    if (!glyph_window_resize(pw->win, nw, nh)) {
        munmap(nshared, nbufsz); close(memfd); goto err;
    }
    munmap(pw->shared, obufsz);
    close(pw->memfd);
    pw->shared = nshared;
    pw->memfd  = memfd;

    lumen_window_created_t reply = {
        .status = 0, .window_id = pw->id,
        .width = (uint32_t)nw, .height = (uint32_t)nh,
        .x = pw->win->x, .y = pw->win->y,
    };
    send_window_reply(cli->fd, &reply, memfd);

    glyph_window_mark_all_dirty(pw->win);
    comp->full_redraw = 1;
    return 1;

err: {
        lumen_window_created_t er = { (uint32_t)EIO, 0, 0, 0, 0, 0 };
        send_window_reply(cli->fd, &er, -1);
        return 0;
    }
}

/* Compositor-facing: initiate a resize by telling the client its new client-area
 * size (LUMEN_EV_RESIZED). The client answers with LUMEN_OP_RESIZE_BUFFER. Only
 * valid for proxy windows (win->priv is a proxy_window_t). */
void lumen_proxy_request_resize(glyph_window_t *win, int cw, int ch)
{
    proxy_window_t *pw = proxy_for_window(win);
    if (!pw || win->chromeless || !win->resizable) return;
    lumen_msg_hdr_t hdr = { LUMEN_EV_RESIZED, sizeof(lumen_resized_event_t) };
    lumen_resized_event_t ev = { pw->id, (uint32_t)cw, (uint32_t)ch };
    write(pw->client->fd, &hdr, sizeof(hdr));
    write(pw->client->fd, &ev,  sizeof(ev));
}

/* Send the open-window list to every panel client (the dock). Called once per
 * frame when comp->windows_changed. Includes chromed windows that are visible or
 * minimized (skips the dock/launcher, which are chromeless). */
void lumen_server_push_window_list(compositor_t *comp)
{
    lumen_window_info_t items[MAX_WINDOWS];
    int n = 0;
    for (int i = 0; i < comp->nwindows && n < MAX_WINDOWS; i++) {
        glyph_window_t *w = comp->windows[i];
        if (!w->presented || w->chromeless || comp_window_desk(comp,w)!=comp->desk ||
            (!w->visible && !w->minimized))
            continue;
        lumen_window_info_t *it = &items[n++];
        memset(it, 0, sizeof(*it));
        it->gid       = w->gid;
        it->minimized = w->minimized ? 1 : 0;
        it->focused   = (w == comp->focused) ? 1 : 0;
        snprintf(it->title, sizeof(it->title), "%s", w->title);
    }
    lumen_msg_hdr_t hdr = { LUMEN_EV_WINDOW_LIST,
                            (uint32_t)(n * sizeof(lumen_window_info_t)) };
    for (int i = 0; i < s_ncli; i++) {
        lumen_client_t *cli = s_clients[i];
        if (!cli || !cli->is_panel)
            continue;
        write(cli->fd, &hdr, sizeof(hdr));
        if (n)
            write(cli->fd, items, hdr.len);
    }
}

/* Route a shot to just one active writer. Drop a cue if the nonblocking
 * socket is full. Never start a competing output stream on backpressure. */
int lumen_server_shutter(void)
{
    lumen_msg_hdr_t hdr = { LUMEN_EV_SHUTTER, 0 };
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (cli->mixing != 1 || !cli->nwindows || cli->fd < 0) continue;
        ssize_t n = write(cli->fd,&hdr,sizeof(hdr));
        if (n > 0 && (size_t)n != sizeof(hdr)) {
            close(cli->fd);
            cli->fd = -1;
        }
        return 1;
    }
    return 0;
}

/* One notification per connection. Ordinary clients reload their own
 * theme. The persistent panel services need the active display values. */
void lumen_server_theme_changed(void)
{
    lumen_msg_hdr_t hdr = { LUMEN_EV_THEME, 0 };
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (!cli) continue;
        for (int j = 0; j < cli->nwindows; ++j) {
            if (!cli->windows[j]->win->glass_pixels) continue;
            if (cli->is_panel || cli->is_shell) panel_theme(cli->fd);
            else lumen_write_full(cli->fd,&hdr,sizeof(hdr));
            break;
        }
    }
}

static int handle_activate_window(compositor_t *comp, lumen_client_t *cli,
                                  const lumen_activate_window_t *req)
{
    /* Zero is never a global ID. A single-window client can request its
     * own window after an explicit jump from an associated tool. Per-client
     * IDs are not global window IDs and must never be used as such. */
    unsigned gid = req->gid;
    if (!gid && cli->nwindows == 1 && !cli->windows[0]->win->chromeless)
        gid = cli->windows[0]->win->gid;
    if (gid) comp_activate_window(comp, gid);
    return 1;
}

/* Resize the client's own (chromeless) panel to w×h. Unlike RESIZE_BUFFER this
 * has no chrome surface — the compositor reads the shared buffer directly via
 * blit_src — so we swap the shared buffer + re-point blit_src, update the
 * dimensions, re-center at the bottom, and reply with the new memfd. */
static int handle_resize_self(compositor_t *comp, lumen_client_t *cli,
                              const lumen_resize_self_t *req)
{
    proxy_window_t *pw = NULL;
    for (int i = 0; i < cli->nwindows; i++)
        if (cli->windows[i]->win->chromeless) { pw = cli->windows[i]; break; }
    if (!pw) goto err;

    int nw = (int)req->width, nh = (int)req->height;
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw > comp->fb.w) nw = comp->fb.w;
    if (nh > comp->fb.h) nh = comp->fb.h;

    size_t nbuf = (size_t)nw * nh * sizeof(uint32_t);
    int memfd = memfd_create("lumen_win", 0);
    if (memfd < 0) goto err;
    if (ftruncate(memfd, (off_t)nbuf) < 0) { close(memfd); goto err; }
    void *nshared = mmap(NULL, nbuf, PROT_READ, MAP_SHARED, memfd, 0);
    if (nshared == MAP_FAILED) { close(memfd); goto err; }

    size_t obuf = (size_t)pw->win->client_w * pw->win->client_h * sizeof(uint32_t);
    munmap(pw->shared, obuf);
    close(pw->memfd);
    pw->shared = nshared;
    pw->memfd  = memfd;
    pw->win->blit_src = pw->shared;   /* chromeless: compositor reads this */
    pw->win->client_w = nw; pw->win->client_h = nh;
    pw->win->surf_w   = nw; pw->win->surf_h   = nh;
    pw->win->surface.w = pw->win->surface.pitch = nw;
    pw->win->surface.h = nh;
    if (pw->anchor == LUMEN_PANEL_TOP) {
        if (nh <= BAR_H) {
            pw->navigating = 0;
            cli->menu_target = 0;
        }
        pw->win->x = (comp->fb.w - nw) / 2;  /* re-center on the new width */
        pw->win->y = BAR_MARGIN_TOP;
    } else {
        pw->win->x = (comp->fb.w - nw) / 2;  /* re-center like the dock */
        pw->win->y = comp->fb.h - nh - 10;
    }

    lumen_window_created_t reply = {
        .status = 0, .window_id = pw->id,
        .width = (uint32_t)nw, .height = (uint32_t)nh,
        .x = pw->win->x, .y = pw->win->y,
    };
    send_window_reply(cli->fd, &reply, memfd);
    comp->full_redraw = 1;
    return 1;

err: {
        lumen_window_created_t er = { (uint32_t)EIO, 0, 0, 0, 0, 0 };
        send_window_reply(cli->fd, &er, -1);
        return 0;
    }
}

/* ── Client read + hangup ───────────────────────────────────────────── */

/* The panel can only reveal a specific recent event. Never interpret the
 * application's message as a launcher name. A progress update replaces
 * its own entry, keeping older actions attached to their original paths. */
enum { ACTIVITY_MAX = 16 };
static lumen_activity_t history[ACTIVITY_MAX];
static uint32_t next_activity;
void lumen_activity_post(compositor_t *comp,lumen_activity_t *a)
{
    (void)comp;
    if (!a->id || history[a->id%ACTIVITY_MAX].id!=a->id) {
        if (!++next_activity) ++next_activity;
        a->id=next_activity;
    }
    history[a->id%ACTIVITY_MAX]=*a;
    for (int i=0; i<s_ncli; ++i) {
        lumen_client_t *s=s_clients[i];
        if (!s->is_shell) continue;
        lumen_msg_hdr_t hdr={LUMEN_EV_ACTIVITY,sizeof(*a)};
        if (!lumen_write_full(s->fd,&hdr,sizeof(hdr)))
            lumen_write_full(s->fd,a,sizeof(*a));
    }
}

/* A disconnected client cannot post the final progress event. Preserve the
 * last counts and avoid reviving an old item after the history wraps. */
static void stop_transfer(compositor_t *c,uint32_t id)
{
    lumen_activity_t a=history[id%ACTIVITY_MAX];
    if (a.id!=id || a.kind!=LUMEN_TRANSFER) return;
    a.kind=LUMEN_STOPPED;
    lumen_activity_post(c,&a);
}

void lumen_media_key(void)
{
    /* PCM writers take priority over paused players and silent videos. */
    for (int state=1; state<=2; ++state) {
        for (int i=s_ncli-1; i>=0; --i) {
            lumen_client_t *s=s_clients[i];
            if (s->mixing != state || !s->nwindows || s->fd<0) continue;
            lumen_msg_hdr_t hdr={LUMEN_EV_MEDIA_KEY,0};
            if (!lumen_write_full(s->fd,&hdr,sizeof(hdr))) return;
        }
    }
}

static int lumen_server_read(compositor_t *comp, lumen_client_t *cli)
{
    lumen_msg_hdr_t hdr;
    ssize_t n = read(cli->fd, &hdr, sizeof(hdr));
    if (n == 0) return -1;
    if (n < 0)  return (errno == EAGAIN) ? 0 : -1;
    if (n != (ssize_t)sizeof(hdr)) {
        /* Short read of the header: a message has genuinely started
         * arriving (the EAGAIN/0 cases above already covered "nothing
         * ready"), so finish it rather than silently desyncing the framed
         * stream against whatever the client sends next — a client sends
         * the header and body as two separate write()s (see
         * lumen_window_resize_self and friends in glyph's lumen_client.c),
         * so a short read here isn't hypothetical. Same reasoning as
         * lumen_read_full (the client-side equivalent), just resuming from
         * an already-partial buffer instead of empty. */
        size_t got = (size_t)n;
        while (got < sizeof(hdr)) {
            ssize_t r = read(cli->fd, (char *)&hdr + got, sizeof(hdr) - got);
            if (r > 0) { got += (size_t)r; continue; }
            if (r == 0) return -1;
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
    }

    /* For every fixed-size opcode, require the client-declared hdr.len to
     * exactly match the kernel-side struct size before reading the body.
     * Without this the handler reads sizeof(req) regardless of what hdr.len
     * claimed, so a malformed hdr.len silently desyncs the stream against
     * the wire framing. Drop the connection on mismatch (safer than guessing).
     * The default path below still honours hdr.len for forward extensibility. */
    switch (hdr.op) {
    case LUMEN_OP_CREATE_WINDOW: {
        if (hdr.len != (uint32_t)sizeof(lumen_create_window_t)) return -1;
        lumen_create_window_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_create_window(comp, cli, &req);
    }
    case LUMEN_OP_DAMAGE: {
        if (hdr.len != (uint32_t)sizeof(lumen_damage_t)) return -1;
        lumen_damage_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_damage(comp, cli, req.window_id);
    }
    case LUMEN_OP_SET_TITLE: {
        if (hdr.len != (uint32_t)sizeof(lumen_set_title_t)) return -1;
        lumen_set_title_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        proxy_window_t *pw = find_proxy(cli, req.window_id);
        if (!pw || pw->win->chromeless) return 0;
        req.title[sizeof(req.title) - 1] = 0;
        if (!strcmp(pw->win->title, req.title)) return 0;
        snprintf(pw->win->title, sizeof(pw->win->title), "%s", req.title);
        glyph_window_mark_all_dirty(pw->win);
        comp->windows_changed = 1;
        return 1;
    }
    case LUMEN_OP_DESTROY_WINDOW: {
        if (hdr.len != (uint32_t)sizeof(lumen_destroy_window_t)) return -1;
        lumen_destroy_window_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_destroy_window(comp, cli, req.window_id);
    }
    case LUMEN_OP_CREATE_PANEL: {
        if (hdr.len != (uint32_t)sizeof(lumen_create_panel_t)) return -1;
        lumen_create_panel_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_create_panel(comp, cli, &req);
    }
    case LUMEN_OP_MEDIA_MIX: {
        uint32_t active;
        if (hdr.len != sizeof(active) || lumen_read_full(cli->fd,&active,sizeof(active))) return -1;
        if (active <= 2 && cli->nwindows && !cli->is_shell && !cli->is_panel)
            cli->mixing = active;
        return 0;
    }
    case LUMEN_OP_MEDIA_VOLUME: {
        uint32_t level;
        if (hdr.len != sizeof(level) || lumen_read_full(cli->fd,&level,sizeof(level))) return -1;
        if (!cli->is_shell || level > 100) return 0;
        /* The panel doesn't own the session's config. Merge on release,
         * then let the ordinary theme tick notify clients and redraw. */
        glyph_theme_t before = g_glyph_theme;
        glyph_theme_load();
        g_glyph_theme.media_volume = (int)level;
        int saved = glyph_theme_save();
        g_glyph_theme = before;
        if (!saved) {
            panel_theme(cli->fd);
            error_viewer_report(comp,"Media volume","Could not save the playback level.");
        }
        return 1;
    }
    case LUMEN_OP_INVOKE: {
        if (hdr.len != (uint32_t)sizeof(lumen_invoke_t)) return -1;
        lumen_invoke_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_invoke(comp,cli,&req);
    }
    case LUMEN_OP_DRAG_START: {
        if (hdr.len != (uint32_t)sizeof(lumen_drag_start_t)) return -1;
        lumen_drag_start_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_drag_start(comp, cli, &req);
    }
    case LUMEN_OP_WORK: {
        lumen_work_t state;
        if (hdr.len!=sizeof(state) || lumen_read_full(cli->fd,&state,sizeof(state))) return -1;
        proxy_window_t *pw=find_proxy(cli,state.window_id);
        if (pw && !pw->win->chromeless)
            pw->work=project_valid(&state) ? state : (lumen_work_t){0};
        return 0;
    }
    case LUMEN_OP_ACTIVITY: {
        lumen_activity_t a;
        if (hdr.len!=sizeof(a) || lumen_read_full(cli->fd,&a,sizeof(a))) return -1;
        proxy_window_t *pw=find_proxy(cli,a.window_id);
        if (!pw || pw->win->chromeless || a.path[0]!='/' ||
            !memchr(a.path,0,sizeof(a.path)) ||
            (a.kind!=LUMEN_TRANSFER && a.kind!=LUMEN_FINISHED &&
             a.kind!=LUMEN_STOPPED && a.kind!=LUMEN_DOWNLOAD)) return 0;
        a.id=pw->transfer;
        lumen_activity_post(comp,&a);
        pw->transfer=a.kind==LUMEN_TRANSFER ? a.id : 0;
        return 0;
    }
    case LUMEN_OP_REVEAL: {
        uint32_t id;
        if (hdr.len!=sizeof(id) || lumen_read_full(cli->fd,&id,sizeof(id))) return -1;
        if (cli->is_shell && id && history[id%ACTIVITY_MAX].id==id)
            studio_reveal(comp,history[id%ACTIVITY_MAX].path);
        return 0;
    }
    case LUMEN_OP_MODIFIED: {
        lumen_modified_t state;
        if (hdr.len != sizeof(state) || lumen_read_full(cli->fd,&state,sizeof(state))) return -1;
        proxy_window_t *pw = find_proxy(cli,state.window_id);
        if (!pw || pw->modified == !!state.modified) return 0;
        pw->modified = !!state.modified;
        glyph_window_mark_all_dirty(pw->win);
        return 1;
    }
    case LUMEN_OP_COPY: {
        lumen_clip_t clip;
        if (hdr.len != sizeof(clip) || lumen_read_full(cli->fd,&clip,sizeof(clip))) return -1;
        proxy_window_t *pw = find_proxy(cli,clip.window_id);
        if (!pw || comp->focused != pw->win) return 0;
        if (clip.kind > LUMEN_CLIP_BATCH_CUT || !memchr(clip.data,0,sizeof(clip.data))) return -1;
        if (clip.kind && (clip.data[0] != '/' || strlen(clip.data) >= 256)) return -1;
        comp->clipboard = clip;
        studio_clip(comp);
        return 0;
    }
    case LUMEN_OP_PASTE: {
        uint32_t id;
        if (hdr.len != sizeof(id) || lumen_read_full(cli->fd,&id,sizeof(id))) return -1;
        proxy_window_t *pw = find_proxy(cli,id);
        if (!pw || comp->focused != pw->win) return 0;
        lumen_clip_t reply = comp->clipboard;
        reply.window_id = id;
        lumen_msg_hdr_t event = {LUMEN_EV_PASTE,sizeof(reply)};
        if (lumen_write_full(cli->fd,&event,sizeof(event)) ||
            lumen_write_full(cli->fd,&reply,sizeof(reply))) return -1;
        return 0;
    }
    case LUMEN_OP_SET_ADMIN: {
        if (hdr.len != (uint32_t)sizeof(lumen_set_admin_t)) return -1;
        lumen_set_admin_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_set_admin(comp, cli, &req);
    }
    case LUMEN_OP_SET_MENU: {
        lumen_set_menu_t req;
        if (menu_read(cli->fd, hdr.len, &req)) return -1;
        return handle_set_menu(comp, cli, &req);
    }
    case LUMEN_OP_INVOKE_FOCUSED_MENU: {
        if (hdr.len != (uint32_t)sizeof(lumen_invoke_focused_menu_t)) return -1;
        lumen_invoke_focused_menu_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        proxy_window_t *pw = proxy_for_window(comp->focused);
        if (!cli->shell_peer || !cli->is_shell || !pw ||
            !menu_matches(&cli->last_menu,cli->menu_target,pw->win->gid,req.command))
            return 0;
        cli->menu_target = 0;
        if (menu_invoke(pw->client->fd,pw->id,req.command))
            dprintf(2, "[LUMEN-SRV] menu invoke: write errno=%d\n", errno);
        return 1;
    }
    case LUMEN_OP_RESIZE_BUFFER: {
        if (hdr.len != (uint32_t)sizeof(lumen_resize_buffer_t)) return -1;
        lumen_resize_buffer_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_resize_buffer(comp, cli, &req);
    }
    case LUMEN_OP_ACTIVATE_WINDOW: {
        if (hdr.len != (uint32_t)sizeof(lumen_activate_window_t)) return -1;
        lumen_activate_window_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_activate_window(comp, cli, &req);
    }
    case LUMEN_OP_RESIZE_SELF: {
        if (hdr.len != (uint32_t)sizeof(lumen_resize_self_t)) return -1;
        lumen_resize_self_t req;
        if (lumen_read_full(cli->fd, &req, sizeof(req)) != 0) return -1;
        return handle_resize_self(comp, cli, &req);
    }
    default: {
        char tmp[256];
        uint32_t rem = hdr.len;
        while (rem > 0) {
            ssize_t r = read(cli->fd, tmp,
                             rem < (uint32_t)sizeof(tmp)
                             ? rem : (uint32_t)sizeof(tmp));
            if (r <= 0) return -1;
            rem -= (uint32_t)r;
        }
        return 0;
    }
    }
}

static void lumen_server_hangup(compositor_t *comp, lumen_client_t *cli)
{
    while (cli->nwindows)
        handle_destroy_window(comp,cli,cli->windows[cli->nwindows-1]->id);
    if (cli->fd >= 0) close(cli->fd);

    for (int i = 0; i < s_ncli; i++) {
        if (s_clients[i] == cli) {
            s_clients[i] = s_clients[--s_ncli];
            break;
        }
    }
    free(cli);
}

void lumen_server_disconnect(int reviewed)
{
    if (s_pending >= 0) {
        close(s_pending);
        s_pending = -1;
    }
    /* Stay out of the event dispatcher during teardown: no new launches,
     * lock transitions or blocking reads. Never ask a panel to quit. */
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (reviewed && !cli->is_panel && !cli->is_shell)
            for (int j = 0; j < cli->nwindows; ++j) {
                proxy_window_t *pw = cli->windows[j];
                if (!pw->modified) proxy_on_close(pw->win);
            }
        close(cli->fd);
    }
    /* Do not run normal hangup callbacks: they can refocus another
     * client and send events. The process exits after its final waits. */
    s_ncli = 0;
}

/* Credentials are captured at connect. A matching UID admits a client,
 * but does NOT link it to a launch. Only bind a pending direct child with
 * matching executable and parent; helper threads can remain window-only. */
static int session_peer(compositor_t *comp, int fd, glyph_launch_t **verified, int *shell)
{
    *verified = NULL;
    if (shell) *shell = 0;
    struct ucred peer;
    socklen_t len = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) || len != sizeof(peer))
        return 0;
    int local = peer.uid == getuid();
    glyph_launch_t *child = glyph_launch_child(&comp->launches,peer.pid);
    if (local && !child && peer.uid != 0) return 1;
    if ((!local && peer.uid != 0) || peer.pid <= 0) return 0;

    /* Only the two system panels and the in-place Disk Utility admin
     * re-exec may cross this boundary. Require the expected parent too:
     * an old session's Disk Utility cannot join a new display. */
    char path[48], exe[258];
    snprintf(path,sizeof(path),"/proc/%d/exe",peer.pid);
    FILE *f = fopen(path,"r");
    if (!f) return local;
    size_t n = fread(exe,1,sizeof(exe),f);
    int ok = !ferror(f) && feof(f);
    fclose(f);
    if (!ok || n < 2 || n >= sizeof(exe) || memchr(exe,0,n) || exe[n-1]!='\n') return local;
    exe[n-1] = 0;
    pid_t parent;
    if (peer.uid == 0 && (!strcmp(exe,"/bin/lumen-shell") || !strcmp(exe,"/bin/citadel-dock")))
        parent = 1;
    else if (child && !strcmp(child->exec,exe) &&
             (local || !strcmp(exe,"/apps/disk-utility/disk-utility")))
        parent = getpid();
    else return local;

    snprintf(path,sizeof(path),"/proc/%d/status",peer.pid);
    f = fopen(path,"r");
    if (!f) return local;
    char line[128], expected[40], uid[40], leader[40];
    snprintf(expected,sizeof(expected),"PPid:\t%d\n",parent);
    snprintf(uid,sizeof(uid),"Uid:\t%u\n",(unsigned)peer.uid);
    snprintf(leader,sizeof(leader),"Tgid:\t%d\n",peer.pid);
    int match = 0, same_uid = 0, same_leader = 0, live = 0;
    while (fgets(line,sizeof(line),f)) {
        if (!strcmp(line,expected)) match = 1;
        if (!strcmp(line,uid)) same_uid = 1;
        if (!strcmp(line,leader)) same_leader = 1;
        if (!strncmp(line,"State:\tR ",9) || !strncmp(line,"State:\tS ",9)) live = 1;
    }
    ok = match && !ferror(f);
    fclose(f);
    if (shell && ok && parent == 1 && same_uid && same_leader && live)
        *shell = !strcmp(exe,"/bin/lumen-shell");
    if (ok && parent != 1 && same_uid && same_leader && live) *verified = child;
    return local || ok;
}

/* Revalidate the original binding. Multi-connection apps can be closed
 * cooperatively, but no one socket proves the whole app stopped replying. */
static glyph_launch_t *quit_target(compositor_t *comp, int force)
{
    glyph_window_t *w = comp->focused;
    proxy_window_t *pw = proxy_for_window(w);
    if (!pw || !w->presented || !w->visible || w->minimized || w->chromeless ||
        !pw->client->attempt) return NULL;
    glyph_launch_t *child = NULL;
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (cli->attempt != pw->client->attempt) continue;
        if ((force && cli != pw->client) || cli->is_shell || cli->is_panel ||
            !session_peer(comp,cli->fd,&child,NULL) || !child || child->pid <= 1 ||
            child->attempt != cli->attempt || child->expected_signal ||
            !strcmp(child->app,"gui-installer") || !strcmp(child->app,"disk-utility"))
            return NULL;
        for (int j = 0; j < cli->nwindows; ++j) {
            proxy_window_t *p = cli->windows[j];
            if (!p->win->presented || p->win->chromeless || p->win->admin ||
                (force && p->modified)) return NULL;
        }
        if (force) {
            /* Don't race a queued reply or hangup. Terminal has a separate
             * shell/job lifetime which an individual signal can't settle. */
            struct pollfd fd = { .fd = cli->fd, .events = POLLIN };
            if (poll(&fd,1,0) != 0 || !strcmp(child->app,"terminal")) return NULL;
        }
    }
    return child;
}

static uint64_t quit_time(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t) || t.tv_sec < 0) return 0;
    return (uint64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}

void lumen_quit_app(compositor_t *comp)
{
    if (comp->quit.attempt || comp->confirmed || switcher_active() ||
        comp->drag_win || comp->content_drag_win || comp->dnd_active) return;
    glyph_launch_t *child = quit_target(comp,0);
    if (!child) {
        dprintf(2,"[LUMEN] quit unavailable\n");
        return;
    }
    if (review_changes(comp,child->attempt)) return;
    int sent = 0;
    for (int i = 0; i < s_ncli; ++i) {
        lumen_client_t *cli = s_clients[i];
        if (cli->attempt != child->attempt) continue;
        for (int j = 0; j < cli->nwindows; ++j) {
            if (!request_close(cli->windows[j])) return;
            ++sent;
        }
    }
    dprintf(2,"[LUMEN] quit attempt=%llu windows=%d\n",
            (unsigned long long)child->attempt,sent);
    uint64_t now = quit_time();
    if (!now || !sent || !quit_target(comp,1)) return;
    comp->quit = (quit_watch_t){.attempt=child->attempt,.sent_ms=now,
                                .pid=child->pid,.gid=comp->focused->gid};
    strcpy(comp->quit.app,child->app);
}

void lumen_check_quit(compositor_t *comp)
{
    quit_watch_t *q = &comp->quit;
    int confirmed = comp->confirmed == APP_FORCE_QUIT;
    if (!q->attempt && !confirmed) return;
    uint64_t now = quit_time();
    if (!q->attempt || !q->sent_ms || now < q->sent_ms ||
        !comp->focused || comp->focused->gid != q->gid ||
        (confirmed && !q->offered)) {
        switcher_cancel_quit(comp);
        return;
    }
    /* v2 has no ping. Measure only silence after a complete local Quit.
     * Never time a save decision, an idle desktop or time in Bastion. */
    if (now - q->sent_ms < 5000 || (q->offered && !confirmed)) return;
    glyph_launch_t *child = quit_target(comp,1);
    if (!child || child->attempt != q->attempt || child->pid != q->pid) {
        switcher_cancel_quit(comp);
        return;
    }
    if (!confirmed) {
        if (switcher_active() || comp->drag_win || comp->content_drag_win || comp->dnd_active) {
            switcher_cancel_quit(comp);
            return;
        }
        q->offered = 1;
        switcher_confirm(comp,APP_FORCE_QUIT);
        return;
    }
    switcher_cancel_quit(comp);
    /* The sole waiter is this event loop. A direct child cannot be reaped
     * and its PID reused between the check and this single positive send. */
    if (kill(child->pid,SIGKILL) != 0) {
        error_viewer_report(comp,"Force Quit","Request failed. No retry was sent.");
        return;
    }
    child->expected_signal = SIGKILL;
    dprintf(2,"[LUMEN] force requested attempt=%llu\n",(unsigned long long)child->attempt);
}

/* Both paths use the same credentials and protocol checks. During the
 * first paint only service a hello that's already readable. Leave a
 * slower client at the front of the queue for the normal timeout. */
static void lumen_server_accept(compositor_t *comp, int listen_fd, int early)
{
    int fd = s_pending;
    s_pending = -1;
    if (fd < 0)
        fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        if (early && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        dprintf(2, "[LUMEN-SRV] accept failed: errno=%d\n", errno);
        return;
    }
    glyph_launch_t *child;
    int shell;
    if (!session_peer(comp,fd,&child,&shell)) {
        close(fd);
        return;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr = poll(&pfd, 1, early ? 0 : 500);
    if (early && (pr == 0 || (pr < 0 && errno == EINTR))) {
        s_pending = fd;
        return;
    }
    dprintf(2, "[LUMEN-SRV] accepted fd=%d\n", fd);
    if (pr <= 0) {
        dprintf(2, "[LUMEN-SRV] poll(hello) returned %d errno=%d, closing\n", pr, errno);
        close(fd);
        return;
    }

    lumen_hello_t hello;
    ssize_t rn = read(fd, &hello, sizeof(hello));
    if (rn != (ssize_t)sizeof(hello)) {
        dprintf(2, "[LUMEN-SRV] read(hello) returned %ld errno=%d, closing\n",
                (long)rn, errno);
        close(fd);
        return;
    }
    dprintf(2, "[LUMEN-SRV] hello read: magic=0x%x version=%u\n",
            hello.magic, hello.version);

    lumen_hello_reply_t reply;
    reply.magic   = LUMEN_MAGIC;
    reply.version = LUMEN_VERSION;

    if (!lumen_hello_supported(hello.magic, hello.version)) {
        reply.status = 1;
        write(fd, &reply, sizeof(reply));
        close(fd);
        return;
    }

    if (s_ncli >= LUMEN_MAX_CLIENTS) {
        reply.status = 2;
        write(fd, &reply, sizeof(reply));
        close(fd);
        return;
    }

    reply.status = 0;
    write(fd, &reply, sizeof(reply));

    lumen_client_t *cli = calloc(1, sizeof(*cli));
    if (!cli) { close(fd); return; }
    cli->fd      = fd;
    cli->shell_peer = shell;
    cli->attempt = child ? child->attempt : 0;
    if (cli->attempt && cli->attempt == comp->quit.attempt)
        switcher_cancel_quit(comp);
    cli->next_id = 1;
    s_clients[s_ncli++] = cli;
}

/* Let the two panels prepare their requests during the first paint.
 * The main loop still handles all window requests. */
void lumen_server_greet(compositor_t *comp, int listen_fd)
{
    for (int i = 0; i < 2 && s_pending < 0; ++i)
        lumen_server_accept(comp, listen_fd, 1);
}

/* For the boot timestamp, count a panel only once its first DAMAGE
 * has revealed the client buffer. Merely creating a window isn't enough. */
int lumen_server_panels_visible(void)
{
    int top = 0, bottom = 0;
    for (int i = 0; i < s_ncli; i++) {
        lumen_client_t *cli = s_clients[i];
        if (!cli->is_shell && !cli->is_panel) continue;
        for (int j = 0; j < cli->nwindows; j++) {
            proxy_window_t *p = cli->windows[j];
            glyph_window_t *w = p->win;
            if (!w->chromeless || !w->always_on_top || !w->presented ||
                !w->visible || w->minimized) continue;
            if (p->anchor == LUMEN_PANEL_TOP) top = 1;
            if (p->anchor == LUMEN_PANEL_BOTTOM) bottom = 1;
        }
    }
    return top && bottom;
}

int lumen_server_init(int fd)
{
    /* Bastion reserved the name before login. Start accepting only after
     * switching identity, with a fresh listener and empty queue each time. */
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || listen(fd, 8) < 0) {
        dprintf(2, "[LUMEN-SRV] display listener failed: errno=%d\n", errno);
        close(fd);
        return -1;
    }
    dprintf(2, "[LUMEN-SRV] listening on /run/lumen.sock fd=%d\n", fd);
    return 0;
}

int lumen_server_collect_fds(int *fds, int max)
{
    int n = 0;
    for (int i = 0; i < s_ncli && n < max; i++)
        fds[n++] = s_clients[i]->fd;
    return n;
}

int lumen_server_tick(compositor_t *comp, int listen_fd)
{
    int dirtied = 0;
    if (s_pending >= 0) lumen_server_accept(comp, listen_fd, 0);
    struct pollfd fds[1 + LUMEN_MAX_CLIENTS];
    for (int i = s_ncli - 1; i >= 0; --i)
        if (s_clients[i]->fd < 0) lumen_server_hangup(comp,s_clients[i]);
    int count = s_ncli;
    fds[0] = (struct pollfd){ .fd = listen_fd, .events = POLLIN };
    for (int i = 0; i < count; ++i)
        fds[i+1] = (struct pollfd){ .fd = s_clients[i]->fd, .events = POLLIN };
    if (poll(fds, count + 1, 0) <= 0) return 0;

    /* Hangup moves the last client into the vacated slot. Walking backward
     * means the swapped-in client has already had its turn this frame. */
    for (int i = count - 1; i >= 0; --i) {
        if (!fds[i+1].revents) continue;
        if (comp->quit.attempt && s_clients[i]->attempt == comp->quit.attempt)
            switcher_cancel_quit(comp);
        int r = lumen_server_read(comp, s_clients[i]);
        if (r < 0) lumen_server_hangup(comp, s_clients[i]);
        if (r > 0) dirtied = 1;
    }
    if (fds[0].revents & POLLIN)
        lumen_server_accept(comp, listen_fd, 0);
    return dirtied;
}
