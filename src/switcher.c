/* Alt+Space: a transient, keyboard-first window switcher and app search.
 * No extra client, socket, or focus change until a result is accepted. */
#include "switcher.h"
#include "lumen_server.h"
#include <apps.h>
#include <controls.h>
#include <layout.h>
#include <stdio.h>
#include <ctype.h>
#include <font.h>
#include <icons.h>
#include <string.h>
#include <strings.h>

enum { HEADER = 86, ROW = 54, FOOTER = 48, WINDOW_FOOTER = 70, MAX_ROWS = 6 };
typedef struct {
    unsigned gid;   /* zero for an application launch */
    char label[64];
    const char *id; /* for launches only */
    const char *hint;
} result_t;

static struct {
    int active, napps, count, selected, first, rows;
    int windows, columns, cell_h, armed, hovered;
    int width; /* logical screen width; all hit boxes use the same Glyph transform */
    enum session_action confirm;
    glyph_rect_t box;
    char query[48];
    glyph_app_t apps[GLYPH_APPS_MAX];
    result_t matches[GLYPH_APPS_MAX + MAX_WINDOWS];
} sw;

int switcher_active(void) { return sw.active; }

static const struct { const char *name, *title, *button; } actions[] = {
    [SESSION_SIGN_OUT] = {"sign-out", "Sign out of LoricaOS?", "Sign out"},
    [SESSION_RESTART] = {"restart", "Restart this computer?", "Restart"},
    [SESSION_POWER_OFF] = {"shutdown", "Power off this computer?", "Power off"},
    [APP_FORCE_QUIT] = {"force-quit", "No reply to Quit", "Force Quit"},
};

void switcher_cancel_quit(compositor_t *c)
{
    c->quit = (quit_watch_t){0};
    if (c->confirmed == APP_FORCE_QUIT) c->confirmed = SESSION_NONE;
    if (sw.confirm == APP_FORCE_QUIT) {
        sw.active = 0;
        sw.confirm = SESSION_NONE;
        c->repaint = 1;
        dprintf(2,"[LUMEN] withdrawn force-quit\n");
    }
}

void switcher_confirm(compositor_t *c, enum session_action action)
{
    if (!action || sw.active || c->confirmed || c->drag_win || c->content_drag_win || c->dnd_active) return;
    if (action == APP_FORCE_QUIT) {
        if (!c->quit.attempt || !c->quit.offered) return;
    } else switcher_cancel_quit(c);
    comp_cancel_frame(c);
    sw.active = 1;
    sw.confirm = action;
    sw.armed = sw.hovered = 0;
    sw.selected = 0;
    sw.width = comp_ui_width(c);
    int height = c->fb.h * sw.width / c->fb.w;
    sw.box = (glyph_rect_t){ (sw.width-420)/2,(height-224)/2,420,224 };
    c->repaint = 1;
    dprintf(2,"[LUMEN] confirm %s\n",actions[action].name);
}

static glyph_rect_t choice(int index)
{
    return (glyph_rect_t){sw.box.x+24+index*192,sw.box.y+158,180,42};
}

static void confirm(compositor_t *c)
{
    if (sw.selected) c->confirmed = sw.confirm;
    else {
        if (sw.confirm == APP_FORCE_QUIT) c->quit = (quit_watch_t){0};
        dprintf(2,"[LUMEN] cancelled %s\n",actions[sw.confirm].name);
    }
    sw.active = 0;
    sw.confirm = SESSION_NONE;
    c->repaint = 1;
}

/* Search and the live window gallery share ordering, filtering, scrolling
 * and activation. Do not retain pointers into windows between frames. */
static void rebuild(compositor_t *c, unsigned keep)
{
    sw.armed = sw.hovered = 0;
    sw.count = sw.first = sw.selected = 0;
    /* Minimizing doesn't reorder the stack. Put live windows first even
     * when the last focused window was just sent to the dock. */
    for (int minimized = 0; minimized <= 1; ++minimized) {
        for (int i = c->nwindows - 1; i >= 0; --i) {
            glyph_window_t *w = c->windows[i];
            if (w->chromeless || !w->presented || w->minimized != minimized ||
                (!w->visible && !minimized) || !glyph_name_matches(w->title,sw.query)) continue;
            if (keep && w->gid == keep) sw.selected = sw.count;
            result_t *item = &sw.matches[sw.count++];
            item->gid = w->gid;
            item->id = NULL;
            item->hint = minimized ? "Restore" : w == c->focused ? "Current" : "Switch";
            snprintf(item->label,sizeof(item->label),"%s",*w->title ? w->title : "Untitled window");
        }
    }
    for (int i = 0; !sw.windows && i < sw.napps; ++i) {
        glyph_app_t *a = &sw.apps[i];
        if (!glyph_app_matches(a, sw.query)) continue;
        result_t *item = &sw.matches[sw.count++];
        item->gid = 0;
        item->id = a->id;
        item->hint = "Open";
        memcpy(item->label,a->name,sizeof(item->label));
    }
    sw.width = comp_ui_width(c);
    glyph_rect_t area = comp_snap_rect(c,SNAP_TOP);
    int y = (area.y*sw.width + c->fb.w-1)/c->fb.w;
    int h = (area.y+area.h)*sw.width/c->fb.w - y;
    int w = sw.width - 40;
    int max_w = !sw.windows ? 590 : sw.count <= 1 ? 600 : sw.count == 2 ? 850 : 1000;
    if (w > max_w) w = max_w;
    sw.columns = !sw.windows ? 1 : w >= 810 ? 3 : w >= 520 ? 2 : 1;
    if (sw.count && sw.columns > sw.count) sw.columns = sw.count;
    /* One or two windows should be large enough to recognize documents,
     * not tiny previews in a row sized for a full grid. */
    int footer = sw.windows ? WINDOW_FOOTER : FOOTER;
    int available = h - HEADER - footer;
    sw.cell_h = ROW;
    if (sw.windows) {
        int rows = (sw.count + sw.columns-1)/sw.columns;
        if (rows > 3) rows = 3;
        sw.cell_h = available / (rows ? rows : 1);
        if (sw.cell_h > 354) sw.cell_h = 354;
        if (sw.cell_h < 170) sw.cell_h = 170;
        if (!sw.count) sw.cell_h = 110;
    }
    sw.rows = available / sw.cell_h;
    int limit = sw.windows ? 3 : MAX_ROWS;
    if (sw.rows > limit) sw.rows = limit;
    if (sw.rows < 1) sw.rows = 1;
    if (sw.selected >= sw.rows*sw.columns)
        sw.first = (sw.selected/sw.columns - sw.rows + 1)*sw.columns;
    int shown = (sw.count + sw.columns-1)/sw.columns;
    if (shown > sw.rows) shown = sw.rows;
    int height = HEADER + (shown ? shown : 1) * sw.cell_h + footer;
    int top = y + (available - sw.rows*sw.cell_h)/3;
    if (sw.windows) top = y + (h-height)/2;
    sw.box = (glyph_rect_t){(sw.width-w)/2,top,w,height};
    c->repaint = 1;
}

void switcher_refresh(compositor_t *c)
{
    if (!sw.active || sw.confirm) return;
    rebuild(c,sw.count ? sw.matches[sw.selected].gid : 0);
}

static void open_view(compositor_t *c, int windows)
{
    if (sw.confirm || c->confirmed || c->drag_win || c->content_drag_win || c->dnd_active || c->selecting) return;
    switcher_cancel_quit(c);
    comp_cancel_frame(c);
    sw.active = 1;
    sw.windows = windows;
    sw.query[0] = '\0';
    if (!windows) sw.napps = glyph_apps_scan(sw.apps, GLYPH_APPS_MAX);
    rebuild(c,0);
}

void switcher_open(compositor_t *c) { open_view(c,0); }

static void select_row(compositor_t *c, int index)
{
    if (!sw.count) return;
    index = (index + sw.count) % sw.count;
    if (index == sw.selected) return;
    sw.selected = index;
    if (index < sw.first) sw.first = index/sw.columns*sw.columns;
    if (index >= sw.first + sw.rows*sw.columns)
        sw.first = (index/sw.columns - sw.rows + 1)*sw.columns;
    c->repaint = 1;
}

void switcher_windows(compositor_t *c)
{
    if (sw.confirm) return;
    if (sw.active && sw.windows) {
        sw.armed = 0;
        select_row(c,sw.selected+1);
        return;
    }
    open_view(c,1);
    if (sw.active && sw.count > 1 && c->focused && sw.matches[0].gid == c->focused->gid)
        select_row(c,1);
}

void switcher_key(compositor_t *c, unsigned char key)
{
    sw.armed = 0;
    if (sw.confirm) {
        if (key == 27) { sw.selected = 0; confirm(c); }
        else if (key == '\r' || key == '\n') confirm(c);
        else if (key == '\t' || key == 0xf3 || key == 0xf4) {
            sw.selected = key == '\t' ? !sw.selected : key == 0xf3;
            c->repaint = 1;
        }
        return;
    }
    size_t len = strlen(sw.query);
    switch (key) {
    case 27:
        sw.active = 0;
        c->repaint = 1;
        return;
    case '\n': case '\r':
        if (sw.count) {
            result_t item = sw.matches[sw.selected];
            sw.active = 0;
            c->repaint = 1;
            if (item.gid) comp_activate_window(c, item.gid);
            else comp_invoke(c, item.id);
        }
        return;
    case SWITCHER_HOME: select_row(c,0); return;
    case SWITCHER_END: select_row(c,sw.count-1); return;
    case 0xf1: {
        if (sw.count <= sw.columns) { select_row(c,sw.selected-1); return; }
        int i = sw.selected - sw.columns;
        if (i < 0) i = sw.selected + (sw.count-1-sw.selected)/sw.columns*sw.columns;
        select_row(c,i);
        return;
    }
    case 0xf2:
        if (sw.count <= sw.columns) select_row(c,sw.selected+1);
        else select_row(c,sw.selected+sw.columns < sw.count ?
                        sw.selected+sw.columns : sw.selected%sw.columns);
        return;
    case 0xf4: select_row(c, sw.selected-1); return;
    case 0xf3: case '\t': select_row(c, sw.selected+1); return;
    case 23: open_view(c,!sw.windows); return; /* Ctrl+W */
    case 8: case 127:
        if (!len) return;
        sw.query[len - 1] = '\0';
        break;
    case 21: sw.query[0] = 0; break;
    default:
        if (!isprint(key) || len >= sizeof(sw.query) - 1) return;
        sw.query[len] = key;
        sw.query[len + 1] = '\0';
    }
    rebuild(c,0);
}

static glyph_rect_t item_rect(int index)
{
    int i = index - sw.first;
    int w = (sw.box.w-24)/sw.columns;
    glyph_rect_t r = {sw.box.x+12+i%sw.columns*w,sw.box.y+HEADER+i/sw.columns*sw.cell_h,w,sw.cell_h};
    return glyph_inset(r,sw.windows ? 5 : 1);
}

static glyph_rect_t mode_button(void)
{
    return (glyph_rect_t){sw.box.x+sw.box.w-136,sw.box.y+20,114,42};
}

static int inside(compositor_t *c, glyph_rect_t b)
{
    glyph_ui_t ui = {.surface=&c->back,.width=sw.width};
    b = glyph_pixels(&ui,b);
    return c->cursor_x >= b.x && c->cursor_x < b.x+b.w &&
           c->cursor_y >= b.y && c->cursor_y < b.y+b.h;
}

void switcher_mouse(compositor_t *c, int pressed, int scroll, int moved)
{
    int hit = 0;
    glyph_rect_t r = sw.box;
    if (sw.confirm) {
        if (inside(c,choice(0))) hit = 1;
        if (inside(c,choice(1))) hit = 2;
    } else if (pressed && !inside(c,r)) {
        switcher_key(c, 27);
        return;
    } else if (scroll) {
        select_row(c,sw.selected + (scroll > 0 ? -1 : 1));
        sw.armed = 0;
        return;
    } else if (inside(c,mode_button())) {
        hit = -1;
    } else {
        for (int i = sw.first; i < sw.count && i < sw.first+sw.rows*sw.columns; ++i)
            if (inside(c,item_rect(i))) {
                hit = i+1;
                if (moved || pressed) select_row(c,i);
                break;
            }
    }
    if (hit != sw.hovered || pressed) c->repaint = 1;
    sw.hovered = hit;
    if (pressed & 1) sw.armed = hit;
    if (!(c->prev_buttons & 1) && sw.armed) {
        int target = sw.armed;
        sw.armed = 0;
        c->repaint = 1;
        if (hit != target) return;
        if (hit < 0) open_view(c,!sw.windows);
        else {
            sw.selected = hit-1;
            switcher_key(c,'\r');
        }
    }
}

/* Sample only the compositor's last painted client surface. No client IPC,
 * screenshot files or retained copies of document contents. */
static void thumbnail(compositor_t *c, glyph_ui_t *ui, unsigned gid, glyph_rect_t r)
{
    glyph_window_t *win = NULL;
    for (int i = 0; i < c->nwindows; ++i)
        if (c->windows[i]->gid == gid) win = c->windows[i];
    if (!win || win->chromeless || !win->surface.buf || !win->presented) return;
    int w = win->client_w, h = win->client_h;
    if (w <= 0 || h <= 0 || r.w <= 16 || r.h <= 12) return;
    glyph_ui_box(ui,r,9,ui->colors.recessed);
    int dw = r.w - 16, dh = r.h - 12;
    if (w * dh > h * dw) dh = h * dw / w;
    else dw = w * dh / h;
    int x = r.x+(r.w-dw)/2, y = r.y+(r.h-dh)/2;
    glyph_rect_t pixels = glyph_pixels(ui,(glyph_rect_t){x,y,dw,dh});
    comp_draw_preview(ui->surface,win,pixels,ui->colors.canvas);
    glyph_ui_outline(ui,(glyph_rect_t){x-1,y-1,dw+2,dh+2},2,1,ui->colors.line);
    if (lumen_window_dirty_document(win))
        draw_circle_filled(ui->surface,r.x+10,r.y+10,4,ui->colors.accent);
}

static void draw_item(compositor_t *c, glyph_ui_t *ui, int i)
{
    glyph_rect_t r = item_rect(i);
    result_t *item = &sw.matches[i];
    int selected = i == sw.selected;
    int size = sw.windows ? 24 : 36;
    glyph_colors_t p = ui->colors;
    if (selected || sw.windows)
        glyph_ui_box(ui,r,13,selected ? p.tint : p.raised);
    if (selected)
        glyph_ui_outline(ui,r,13,1,p.accent);
    if (sw.windows) {
        thumbnail(c,ui,item->gid,glyph_inset4(r,9,9,44,9));
        r.y += r.h-44;
        r.h = 44;
    }
    const char *id = item->gid ? glyph_window_icon_id(item->label) : item->id;
    int left = r.x+13, top = r.y+(r.h-size)/2;
    if (id) glyph_icon_draw(ui->surface,id,item->label,
                            glyph_px(ui,left),glyph_px(ui,top),glyph_px(ui,size));
    else glyph_ui_symbol(ui,(glyph_rect_t){left,top,size,size},GLYPH_WINDOW,p.accent);
    int detail = sw.windows ? 70 : 104;
    int lead = 24 + size;
    glyph_ui_heading(ui,(glyph_rect_t){r.x+lead,r.y,r.w-lead-detail,r.h},
                     sw.windows ? 16 : 19,GLYPH_LEFT,item->label,p.ink);
    glyph_ui_text(ui,(glyph_rect_t){r.x+r.w-detail,r.y,detail-14,r.h},
                  sw.windows ? 14 : 16,GLYPH_RIGHT,item->hint,selected ? p.accent : p.muted);
}

void switcher_draw(compositor_t *c)
{
    surface_t *s = &c->back;
    glyph_rect_t r = sw.box;
    int x = r.x, y = r.y, w = r.w;
    glyph_ui_t ui = {0};
    glyph_ui_begin(&ui,s,sw.width);
    glyph_rect_t px = glyph_pixels(&ui,r);
    int radius = glyph_px(&ui,22);
    draw_blend_rect(s, 0, 0, s->w, s->h, 0x06091b, 105);
    for (int pad = 18; pad > 0; pad -= 3)
        draw_blend_rounded_rect(s,px.x-pad,px.y-pad+10,px.w+2*pad,px.h+2*pad,radius+pad,0x050922,15);
    /* This overlay paints directly on the compositor backbuffer. Blur the
     * backdrop before drawing any controls. Confirmations stay opaque. */
    if (c->disable_software_blur || sw.confirm || g_glyph_theme.glass == GLYPH_SOLID ||
        !draw_box_blur(s,px.x,px.y,px.w,px.h,GLASS_RADIUS)) {
        glyph_ui_box(&ui,r,22,THEME_SURFACE);
    } else {
        draw_blend_rounded_rect(s,px.x,px.y,px.w,px.h,radius,THEME_SURFACE,
                                255 - glyph_glass_strength(GLYPH_GLASS_BODY));
    }
    glyph_ui_outline(&ui,r,22,1,glyph_theme_light() ? 0xffffff : 0x646f90);
    if (!sw.confirm) ui.colors.muted = glyph_glass_muted();
    if (sw.confirm) {
        int force = sw.confirm == APP_FORCE_QUIT;
        char target[112];
        if (force)
            snprintf(target,sizeof(target),"Launch #%llu: %s",
                     (unsigned long long)c->quit.attempt,c->quit.app);
        ui.focus = sw.selected+1;
        ui.hover = sw.hovered;
        ui.pressed = sw.armed;
        glyph_ui_symbol(&ui,(glyph_rect_t){x+22,y+26,32,32},force ? GLYPH_WARNING :
                        sw.confirm == SESSION_SIGN_OUT ? GLYPH_LOGOUT : GLYPH_POWER,
                        force ? ui.colors.error : ui.colors.accent);
        glyph_ui_heading(&ui,(glyph_rect_t){x+65,y+20,w-85,42},27,GLYPH_LEFT,
                      actions[sw.confirm].title,ui.colors.ink);
        glyph_ui_text(&ui,(glyph_rect_t){x+24,y+69,w-48,24},17,GLYPH_LEFT,
                      force ? target : "Open windows will close.",ui.colors.ink);
        glyph_ui_text(&ui,(glyph_rect_t){x+24,y+94,w-48,24},17,GLYPH_LEFT,
                      force ? "Unsaved changes may be lost." :
                              "Save your work before continuing.",ui.colors.muted);
        glyph_ui_text(&ui,(glyph_rect_t){x+24,y+123,w-48,22},15,GLYPH_LEFT,
                      "Tab  Change choice     Enter  Select     Esc  Cancel",ui.colors.muted);
        glyph_ui_button(&ui,1,choice(0),GLYPH_NEUTRAL,0,"Cancel",17,GLYPH_NONE);
        glyph_ui_button(&ui,2,choice(1),GLYPH_DANGER,0,actions[sw.confirm].button,17,GLYPH_NONE);
        return;
    }
    ui.focus = 1;
    glyph_ui_field(&ui,1,(glyph_rect_t){x+18,y+17,w-166,48},0,sw.query,
                   sw.windows ? "Search open windows" : "Find apps and windows",GLYPH_SEARCH);
    ui.pressed = sw.armed < 0 ? 2 : 0;
    ui.hover = sw.hovered < 0 ? 2 : 0;
    glyph_ui_button(&ui,2,mode_button(),GLYPH_TINTED,0,sw.windows ? "All" : "Windows",
                    16,sw.windows ? GLYPH_GRID : GLYPH_WINDOW);
    if (!sw.count)
        glyph_ui_text(&ui,(glyph_rect_t){x+20,y+HEADER,w-40,sw.cell_h},18,GLYPH_CENTER,
                      sw.windows ? (*sw.query ? "No matching windows" : "No open windows") :
                      "No matching apps or windows",ui.colors.muted);
    for (int i = sw.first; i < sw.count && i < sw.first+sw.rows*sw.columns; ++i)
        draw_item(c,&ui,i);
    int footer = r.y + r.h - (sw.windows ? WINDOW_FOOTER : FOOTER);
    char count[48];
    snprintf(count,sizeof(count),"%d of %d %s",sw.count ? sw.selected+1 : 0,sw.count,
             sw.windows ? (sw.count == 1 ? "window" : "windows") :
             (sw.count == 1 ? "result" : "results"));
    int line = sw.windows ? 32 : FOOTER;
    glyph_ui_text(&ui,(glyph_rect_t){x+24,footer,145,line},15,GLYPH_LEFT,count,ui.colors.muted);
    glyph_ui_text(&ui,(glyph_rect_t){x+170,footer,w-194,line},15,GLYPH_RIGHT,
                  "Tab  Next     Ctrl W  View     Enter  Select     Esc  Close",ui.colors.muted);
    if (sw.windows)
        glyph_ui_text(&ui,(glyph_rect_t){x+24,footer+line,w-48,26},15,GLYPH_CENTER,
                      "On desktop:   Alt G  Move     Alt R  Resize     Alt N / P  Cycle",ui.colors.ink);
}
