/* The desktop owns the selection and the clipboard. Both overlays are
 * transient and never take focus away from the destination application. */
#define _GNU_SOURCE
#include "studio.h"
#include "error_viewer.h"
#include "shot_png.h"
#include "switcher.h"
#include <controls.h>
#include <layout.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

enum { FULL = 1, WINDOW, REGION, POINTER, MARK, UNDO, SAVE, COPY, SHOW, CANCEL,
       HISTORY, SEARCH, PIN, FORGET, CLEAR, USE, ROW };
enum { MAX_CLIPS = 20, MAX_PINS_SAVED = 8, MAX_MARKS = 16, TW = 48, TH = 32 };
typedef struct {
    lumen_clip_t clip;
    int pinned, w, h;
    uint32_t thumb[TW*TH];
} snippet_t;

static snippet_t clips[MAX_CLIPS];
static int nclips;
static struct {
    int mode;
    glyph_ui_t ui;
    glyph_rect_t panel;
    /* Only the screen and the selected window retain pixels. Never retain
     * a client pointer after the frame in which the user picked a window. */
    surface_t still, window;
    const glyph_cursor_image_t *cursor;
    glyph_rect_t cursor_box, crop, region, marks[MAX_MARKS];
    int pointer, top, mark, nmarks, drag, x0, y0;
    const char *message;
    char query[64];
    int match[MAX_CLIPS], count, selected, first;
} view;

static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }

static int inside(glyph_rect_t r, int x, int y)
{
    return x >= r.x && y >= r.y && x < r.x+r.w && y < r.y+r.h;
}

int studio_active(void) { return view.mode != 0; }

static void dismiss(compositor_t *c)
{
    free(view.still.buf);
    free(view.window.buf);
    memset(&view,0,sizeof(view));
    c->repaint = 1;
}

void studio_reset(compositor_t *c)
{
    dismiss(c);
    free(c->shot_thumb.buf);
    c->shot_thumb = (surface_t){0};
    c->shot_flash = 0;
    c->clipboard = (lumen_clip_t){0};
    memset(clips,0,sizeof(clips));
    nclips = 0;
}

static int can_open(compositor_t *c)
{
    return !studio_active() && !switcher_active() && !c->confirmed && !c->frame &&
           !c->drag_win && !c->content_drag_win && !c->dnd_active && !c->selecting &&
           !c->prev_buttons && c->back.buf && c->back.w > 0 && c->back.h > 0;
}

/* Session-local clipboard. Cuts remain one-shot on the active clipboard.
 * Recalling their history entry always makes an ordinary copy. */
static int image_path(const char *path)
{
    const char *dot = strrchr(path,'.');
    return dot && (!strcasecmp(dot,".png") || !strcasecmp(dot,".jpeg") ||
                   !strcasecmp(dot,".jpg") || !strcasecmp(dot,".bmp"));
}

static const char *kind(const snippet_t *s)
{
    if (!s->clip.kind) return "Text";
    if (s->clip.kind==LUMEN_CLIP_BATCH_COPY) return "Files";
    return image_path(s->clip.data) ? "Image" : "File";
}

static void filter(int keep)
{
    view.count = view.first = view.selected = 0;
    view.ui.pressed = view.ui.hover = 0;
    for (int pin = 1; pin >= 0; --pin) {
        for (int i = 0; i < nclips; ++i) {
            if (clips[i].pinned != pin || (!strcasestr(clips[i].clip.data,view.query) &&
                !strcasestr(kind(&clips[i]),view.query))) continue;
            if (i == keep) view.selected = view.count;
            view.match[view.count++] = i;
        }
    }
}

static void forget(int i)
{
    --nclips;
    memmove(clips+i,clips+i+1,(nclips-i)*sizeof(*clips));
    memset(clips+nclips,0,sizeof(*clips));
}

static void remember(compositor_t *c, lumen_clip_t clip, const surface_t *shot)
{
    if (!clip.data[0]) return;
    clip.window_id = 0;
    if (clip.kind == LUMEN_CLIP_CUT) clip.kind = LUMEN_CLIP_FILE;
    if (clip.kind == LUMEN_CLIP_BATCH_CUT) clip.kind = LUMEN_CLIP_BATCH_COPY;
    int i = 0;
    while (i < nclips && (clips[i].clip.kind != clip.kind ||
                           strcmp(clip.data,clips[i].clip.data))) ++i;
    snippet_t item = {.clip = clip};
    if (i < nclips) {
        item = clips[i];
        forget(i);
    } else if (nclips == MAX_CLIPS) {
        /* The pin limit always leaves room for a new item. */
        i = nclips-1;
        while (clips[i].pinned) --i;
        forget(i);
    }
    if (shot) {
        item.w = TW;
        item.h = max(1,TW*shot->h/shot->w);
        if (item.h > TH) { item.h = TH; item.w = max(1,TH*shot->w/shot->h); }
        for (int y = 0; y < item.h; ++y)
            for (int x = 0; x < item.w; ++x)
                item.thumb[y*item.w+x] = shot->buf[(y*shot->h/item.h)*shot->pitch+x*shot->w/item.w];
    }
    memmove(clips+1,clips,nclips*sizeof(*clips));
    clips[0] = item;
    ++nclips;
    if (view.mode == HISTORY) {
        filter(0);
        c->repaint = 1;
    }
}

void studio_clip(compositor_t *c)
{
    remember(c,c->clipboard,NULL);
}

void studio_history(compositor_t *c)
{
    if (!can_open(c)) return;
    view.mode = HISTORY;
    filter(0);
    c->repaint = 1;
    dprintf(2,"[LUMEN] clipboard opened items=%d\n",nclips);
}

static void history_action(compositor_t *c, int id)
{
    view.message = NULL;
    if (id == CLEAR) {
        for (int i = nclips-1; i >= 0; --i)
            if (!clips[i].pinned) forget(i);
        filter(-1);
        return;
    }
    if (id >= ROW && id-ROW < view.count) {
        view.selected = id-ROW;
        return;
    }
    if (!view.count) return;
    int index = view.match[view.selected];
    snippet_t *s = &clips[index];
    if (id == USE) {
        c->clipboard = s->clip;
        dprintf(2,"[LUMEN] clipboard recalled kind=%s bytes=%zu\n",kind(s),strlen(s->clip.data));
        dismiss(c);
        studio_clip(c);
    } else if (id == SHOW && s->clip.kind) {
        lumen_clip_t clip = s->clip;
        dismiss(c);
        if (clip.kind==LUMEN_CLIP_BATCH_COPY) clip.data[strcspn(clip.data,"\n")]=0;
        studio_reveal(c,clip.data);
    } else if (id == PIN) {
        int count = 0;
        for (int i = 0; i < nclips; ++i) count += clips[i].pinned;
        if (!s->pinned && count >= MAX_PINS_SAVED) {
            view.message = "Eight pins in use. Unpin one first.";
            return;
        }
        s->pinned = !s->pinned;
        dprintf(2,"[LUMEN] clipboard pinned=%d\n",s->pinned);
        filter(index);
    } else if (id == FORGET && !s->pinned) {
        forget(index);
        filter(-1);
    }
}

static void history_key(compositor_t *c, unsigned char key)
{
    size_t len = strlen(view.query);
    view.message = NULL;
    switch (key) {
    case '\n': case '\r': history_action(c,USE); return;
    case 16: history_action(c,PIN); return;      /* Ctrl+P */
    case 4: history_action(c,FORGET); return;   /* Ctrl+D */
    case 0xf1: case 0xf4:
        if (view.count) view.selected = (view.selected+view.count-1)%view.count;
        return;
    case 0xf2: case 0xf3: case '\t':
        if (view.count) view.selected = (view.selected+1)%view.count;
        return;
    case 8: case 127: if (len) view.query[len-1] = 0; break;
    case 21: view.query[0] = 0; break;
    default:
        if (key < 32 || key > 126 || len+1 >= sizeof(view.query)) return;
        view.query[len] = key;
        view.query[len+1] = 0;
    }
    filter(-1);
}

/* Capture the clean scene, before the picker or the device cursor. */
void screenshot_take(compositor_t *c)
{
    if (!can_open(c) || c->shot_flash) return;
    surface_t s = c->back;
    uint32_t *buf = malloc((size_t)s.w*s.h*sizeof(*buf));
    if (!buf) {
        error_viewer_report(c,"Screenshot","Not enough memory to capture this display.");
        return;
    }
    for (int y = 0; y < s.h; ++y)
        memcpy(buf+y*s.w,s.buf+y*s.pitch,s.w*sizeof(*buf));
    free(c->shot_thumb.buf);
    c->shot_thumb = (surface_t){0};
    view.still = (surface_t){buf,s.w,s.h,s.w};
    view.crop = (glyph_rect_t){0,0,s.w,s.h};
    view.region = (glyph_rect_t){s.w/4,s.h/4,max(1,s.w/2),max(1,s.h/2)};
    view.cursor = c->shown_image;
    view.cursor_box = c->shown_cursor;
    view.mode = FULL;
    c->repaint = 1;
    dprintf(2,"[LUMEN] screenshot picker\n");
}

static void choose_window(compositor_t *c, int clicked)
{
    for (int i = c->nwindows-1; i >= 0; --i) {
        glyph_window_t *w = c->windows[i];
        if (!w->visible || !w->presented || w->chromeless) continue;
        glyph_rect_t r = {w->x,w->y,w->surf_w,w->surf_h};
        if (clicked && !inside(r,c->cursor_x,c->cursor_y)) continue;
        if (r.w > c->back.w || r.h > c->back.h) continue;
        surface_t shot = comp_snapshot_window(c,w);
        if (!shot.buf) break;
        free(view.window.buf);
        view.window = shot;
        r.x = max(0,min(r.x,c->back.w-r.w));
        r.y = max(0,min(r.y,c->back.h-r.h));
        view.crop = r;
        view.mode = WINDOW;
        view.mark = view.nmarks = 0;
        view.message = NULL;
        return;
    }
    view.message = "Choose a visible app window.";
}

/* Compose once for display and again on Save, keeping the selection rim,
 * live cursor and controls entirely out of the exported pixels. */
static surface_t compose(compositor_t *c)
{
    surface_t *s = &c->back;
    glyph_rect_t r = view.crop;
    draw_blit(s,0,0,view.still.buf,s->w,s->h);
    if (view.mode == WINDOW)
        draw_blit(s,r.x,r.y,view.window.buf,r.w,r.h);
    if (view.pointer && view.cursor)
        draw_blit_alpha_scaled(s,view.cursor_box.x,view.cursor_box.y,GLYPH_CURSOR_W,GLYPH_CURSOR_H,
                               &view.cursor->pixels[0][0],GLYPH_CURSOR_W,GLYPH_CURSOR_H);
    for (int i = 0; i < view.nmarks; ++i) {
        glyph_rect_t b = view.marks[i];
        draw_blend_rect(s,b.x,b.y,b.w,b.h,THEME_TL_YELLOW,60);
        draw_rounded_outline(s,b.x,b.y,b.w,b.h,4,2,THEME_TL_YELLOW);
    }
    return (surface_t){s->buf+r.y*s->pitch+r.x,r.w,r.h,s->pitch};
}

/* Reserve a unique file even for rapid captures within one second. */
static int write_shot(char *path, size_t cap, const surface_t *shot)
{
    const char *home = getenv("HOME");
    if (!home || *home != '/') return 0;
    char dir[256], stamp[32];
    time_t now = time(NULL);
    struct tm t;
    if (!localtime_r(&now,&t) || !strftime(stamp,sizeof(stamp),"%Y%m%d-%H%M%S",&t)) return 0;
    if (snprintf(dir,sizeof(dir),"%s/Pictures",home) >= (int)sizeof(dir)) return 0;
    if (mkdir(dir,0755) && errno != EEXIST) return 0;
    if (snprintf(dir,sizeof(dir),"%s/Pictures/screenshots",home) >= (int)sizeof(dir)) return 0;
    if (mkdir(dir,0755) && errno != EEXIST) return 0;
    for (int i = 0; i < 100; ++i) {
        if (snprintf(path,cap,"%s/screenshot-%s-%02d.png",dir,stamp,i) >= (int)cap) return 0;
        int fd = open(path,O_WRONLY|O_CREAT|O_EXCL,0644);
        if (fd < 0 && errno == EEXIST) continue;
        if (fd < 0) return 0;
        FILE *out = fdopen(fd,"wb");
        if (!out) { close(fd); unlink(path); return 0; }
        int ok = shot_png(out,shot);
        if (fclose(out) || !ok) { unlink(path); return 0; }
        return 1;
    }
    return 0;
}

static void save(compositor_t *c, int action)
{
    surface_t shot = compose(c);
    lumen_clip_t clip = {.kind = LUMEN_CLIP_FILE};
    if (!write_shot(clip.data,256,&shot)) {
        view.message = "Could not save in Pictures/screenshots.";
        return;
    }
    dprintf(2,"[LUMEN] screenshot saved %dx%d marks=%d pointer=%d copied=%d path=%s\n",
            shot.w,shot.h,view.nmarks,view.pointer,action==COPY,clip.data);
    if (action == COPY) c->clipboard = clip;
    remember(c,clip,&shot);
    comp_show_screenshot(c,&shot);
    dismiss(c);
    comp_play_sound("screenshot");
    studio_saved(c,clip.data);
    if (action == SHOW) studio_reveal(c,clip.data);
}

static void capture_action(compositor_t *c, int id)
{
    view.message = NULL;
    switch (id) {
    case FULL: case REGION:
        if (view.mode != id) {
            view.mode = id;
            view.crop = id == FULL ? (glyph_rect_t){0,0,c->back.w,c->back.h} : view.region;
            free(view.window.buf);
            view.window = (surface_t){0};
            view.nmarks = 0;
        }
        view.mark = 0;
        break;
    case WINDOW: choose_window(c,0); break;
    case POINTER: view.pointer = !view.pointer; break;
    case MARK: view.mark = !view.mark; break;
    case UNDO: if (view.nmarks) --view.nmarks; break;
    case SAVE: case COPY: case SHOW: save(c,id); break;
    }
}

void studio_key(compositor_t *c, unsigned char key)
{
    if (!view.mode) return;
    c->repaint = 1;
    if (key == 27) { dismiss(c); return; }
    if (view.mode == HISTORY) { history_key(c,key); return; }
    if (view.drag) return;
    if (key >= 'A' && key <= 'Z') key += 'a'-'A';
    switch (key) {
    case '\t': view.top = !view.top; break;
    case 'f': capture_action(c,FULL); break;
    case 'r': capture_action(c,REGION); break;
    case 'w': capture_action(c,WINDOW); break;
    case 'p': capture_action(c,POINTER); break;
    case 'm': capture_action(c,MARK); break;
    case 'u': case 26: capture_action(c,UNDO); break;
    case 'c': capture_action(c,COPY); break;
    case 'o': capture_action(c,SHOW); break;
    case '\r': case '\n': capture_action(c,SAVE); break;
    }
}

static void drag(int x, int y, int held)
{
    glyph_rect_t limit = view.mark ? view.crop : (glyph_rect_t){0,0,view.still.w,view.still.h};
    x = min(max(x,limit.x),limit.x+limit.w-1);
    y = min(max(y,limit.y),limit.y+limit.h-1);
    glyph_rect_t box = {min(x,view.x0),min(y,view.y0),abs(x-view.x0)+1,abs(y-view.y0)+1};
    if (view.mark) {
        view.marks[view.nmarks-1] = box;
        if (!held && (box.w < 4 || box.h < 4)) --view.nmarks;
    } else {
        if (!held && box.w >= 2 && box.h >= 2) view.region = box;
        view.crop = held ? box : view.region;
    }
    view.drag = held;
}

void studio_mouse(compositor_t *c, int pressed, int scroll, int moved)
{
    if (!view.mode) return;
    int x = c->cursor_x, y = c->cursor_y, held = c->prev_buttons & 1;
    int down = pressed & 1;
    if (view.drag) {
        drag(x,y,held);
        c->repaint = 1;
        return;
    }
    glyph_ui_t *u = &view.ui;
    int prior = u->hover;
    int event = down ? LUMEN_MOUSE_DOWN : !held && u->pressed ? LUMEN_MOUSE_UP : LUMEN_MOUSE_MOVE;
    int id = glyph_ui_pointer(u,x,y,event,c->prev_buttons);
    if (event != LUMEN_MOUSE_MOVE || (moved && prior != u->hover)) c->repaint = 1;
    if (id == CANCEL || (pressed & 2)) { dismiss(c); return; }
    if (view.mode == HISTORY) {
        if (down && !inside(view.panel,x,y)) { dismiss(c); return; }
        if (scroll) studio_key(c,scroll > 0 ? 0xf1 : 0xf2);
        if (id) history_action(c,id);
    } else if (id) capture_action(c,id);
    else if (down && !inside(view.panel,x,y)) {
        view.message = NULL;
        if (!view.mark && view.mode == WINDOW) { choose_window(c,1); return; }
        if (view.mark) {
            if (!inside(view.crop,x,y)) return;
            if (view.nmarks == MAX_MARKS) { view.message = "Undo a mark to add another."; return; }
            ++view.nmarks;
        } else {
            view.mode = REGION;
            view.nmarks = 0;
        }
        view.x0 = x;
        view.y0 = y;
        drag(x,y,1);
    }
}

static void panel(glyph_ui_t *u, glyph_rect_t r)
{
    view.panel = glyph_pixels(u,r);
    glyph_rect_t p = view.panel;
    for (int i = 16; i > 0; i -= 4)
        draw_blend_rounded_rect(u->surface,p.x-i,p.y+6-i,p.w+2*i,p.h+2*i,
                                glyph_px(u,19)+i,0x050922,18);
    glyph_ui_box(u,r,19,u->colors.canvas);
    glyph_ui_outline(u,r,19,1,u->colors.line);
}

static void capture_bar(glyph_ui_t *u)
{
    int width = min(u->width-24,918), compact = width < 832;
    int height = compact ? 142 : 102;
    glyph_rect_t r = {(u->width-width)/2,view.top ? 16 : u->height-height-16,width,height};
    panel(u,r);
    glyph_colors_t p = u->colors;
    r = glyph_inset(r,14);
    glyph_rect_t title = glyph_cut_top(&r,30,8);
    glyph_ui_button(u,CANCEL,glyph_cut_right(&title,30,8),GLYPH_SUBTLE,0,"",15,GLYPH_CLOSE);
    char dims[60];
    snprintf(dims,sizeof(dims),"Capture   %d × %d",view.crop.w,view.crop.h);
    glyph_ui_heading(u,glyph_cut_left(&title,min(title.w/2,205),4),17,GLYPH_LEFT,dims,p.ink);
    const char *hint = view.mark ? "Drag a highlight   ·   U  Undo" :
                       view.mode == WINDOW ? "Click an app window" : "Drag to select a region";
    char info[128];
    snprintf(info,sizeof(info),"%s%s",hint,!compact ? "     Tab  Move bar     Enter  Save" : "");
    glyph_ui_text(u,title,15,GLYPH_RIGHT,view.message ? view.message : info,
                  view.message ? p.error : p.muted);

    const struct { int id; const char *label; enum glyph_symbol icon; } buttons[] = {
        {FULL,"Screen",GLYPH_DISPLAY}, {WINDOW,"Window",GLYPH_WINDOW},
        {REGION,"Region",GLYPH_NONE}, {POINTER,"Pointer",GLYPH_POINTER},
        {MARK,"Mark",GLYPH_NONE}, {UNDO,"Undo",GLYPH_NONE},
        {COPY,"Save + copy",GLYPH_NONE}, {SHOW,"Save + show",GLYPH_NONE},
        {SAVE,"Save PNG",GLYPH_NONE}
    };
    for (int i = 0; i < 9; ++i) {
        int id = buttons[i].id;
        glyph_rect_t b = compact && i < 5 ? glyph_grid_cell(r,5,2,6,i,0) :
                        compact ? glyph_grid_cell(r,4,2,6,i-5,1) :
                        glyph_grid_cell(r,9,1,5,i,0);
        int on = view.mode == id || (id == POINTER && view.pointer) || (id == MARK && view.mark);
        int disabled = (id == UNDO && !view.nmarks) || (id == POINTER && !view.cursor);
        enum glyph_role role = id == SAVE ? GLYPH_PRIMARY : on ? GLYPH_TINTED :
                               id < UNDO ? GLYPH_SUBTLE : GLYPH_NEUTRAL;
        glyph_ui_button(u,id,b,role,disabled ? GLYPH_DISABLED : 0,buttons[i].label,15,buttons[i].icon);
    }
}

static void capture_draw(compositor_t *c, glyph_ui_t *u)
{
    compose(c);
    glyph_rect_t r = view.crop;
    if (view.mode != FULL) {
        surface_t *s = &c->back;
        draw_blend_rect(s,0,0,s->w,r.y,0x06091b,150);
        draw_blend_rect(s,0,r.y+r.h,s->w,s->h-r.y-r.h,0x06091b,150);
        draw_blend_rect(s,0,r.y,r.x,r.h,0x06091b,150);
        draw_blend_rect(s,r.x+r.w,r.y,s->w-r.x-r.w,r.h,0x06091b,150);
        draw_rect(s,r.x-1,r.y-1,r.w+2,r.h+2,0xffffff);
        draw_rect(s,r.x-2,r.y-2,r.w+4,r.h+4,u->colors.accent);
    }
    if (!view.drag) capture_bar(u);
}

static void history_draw(glyph_ui_t *u)
{
    int rows = min(6,max(1,(u->height-218)/54));
    int width = min(u->width-28,620), height = rows*54+176;
    glyph_rect_t r = {(u->width-width)/2,(u->height-height)/2,width,height};
    glyph_colors_t p = u->colors;
    draw_blend_rect(u->surface,0,0,u->surface->w,u->surface->h,0x06091b,104);
    panel(u,r);
    r = glyph_inset(r,16);
    glyph_rect_t head = glyph_cut_top(&r,30,10);
    glyph_ui_button(u,CANCEL,glyph_cut_right(&head,32,12),GLYPH_SUBTLE,0,"",15,GLYPH_CLOSE);
    glyph_ui_heading(u,glyph_cut_left(&head,145,0),21,GLYPH_LEFT,"Clipboard",p.ink);
    glyph_ui_text(u,head,15,GLYPH_RIGHT,view.message ? view.message : "Ctrl P  Pin    ·    Enter  Copy    ·    Esc  Close",
                  view.message ? p.error : p.muted);
    u->focus = SEARCH;
    glyph_ui_field(u,SEARCH,glyph_cut_top(&r,40,12),0,view.query,"Search this session",GLYPH_SEARCH);
    glyph_rect_t actions = glyph_cut_bottom(&r,36,10);
    if (view.selected < view.first) view.first = view.selected;
    if (view.selected >= view.first+rows) view.first = view.selected-rows+1;
    if (!view.count) glyph_ui_text(u,r,17,GLYPH_CENTER,
        *view.query ? "No matching items" : "Copy text or a file to see it here.",p.muted);
    for (int i = view.first; i < view.count && i-view.first < rows; ++i) {
        snippet_t *s = &clips[view.match[i]];
        glyph_rect_t b = glyph_cut_top(&r,50,4);
        int highlight = view.selected==i;
        glyph_widget_state_t state = glyph_ui_add(u,ROW+i,b,0);
        glyph_ui_box(u,b,10,highlight ? p.tint : state == GLYPH_WS_NORMAL ? p.raised : p.recessed);
        if (highlight) glyph_ui_outline(u,b,10,1,p.accent);
        b = glyph_inset4(b,0,12,0,12);
        glyph_rect_t label = glyph_cut_left(&b,52,12);
        if (s->w) {
            glyph_rect_t frame = glyph_pixels(u,(glyph_rect_t){label.x+(label.w-s->w)/2,
                            label.y+(label.h-s->h)/2,s->w,s->h});
            draw_blit_scaled(u->surface,frame.x,frame.y,frame.w,frame.h,s->thumb,s->w,s->h);
        } else glyph_ui_text(u,label,15,GLYPH_CENTER,kind(s),p.accent);
        if (s->pinned) glyph_ui_heading(u,glyph_cut_right(&b,57,6),15,GLYPH_RIGHT,"Pinned",p.accent);
        char text[sizeof(s->clip.data)];
        strcpy(text,s->clip.data);
        for (char *p = text; *p; ++p) if ((unsigned char)*p < 32) *p = ' ';
        glyph_ui_text(u,b,16,GLYPH_LEFT,text,p.ink);
    }
    snippet_t *sel = view.count ? &clips[view.match[view.selected]] : NULL;
    int pin = sel && sel->pinned;
    int avail = sel ? 0 : GLYPH_DISABLED;
    glyph_ui_button(u,PIN,glyph_grid_cell(actions,5,1,6,0,0),GLYPH_TINTED,
                    avail,pin ? "Unpin" : "Pin",15,GLYPH_NONE);
    glyph_ui_button(u,FORGET,glyph_grid_cell(actions,5,1,6,1,0),GLYPH_NEUTRAL,
                    pin ? GLYPH_DISABLED : avail,"Remove",15,GLYPH_NONE);
    glyph_ui_button(u,CLEAR,glyph_grid_cell(actions,5,1,6,2,0),GLYPH_SUBTLE,
                    nclips ? 0 : GLYPH_DISABLED,"Clear unpinned",15,GLYPH_NONE);
    glyph_ui_button(u,SHOW,glyph_grid_cell(actions,5,1,6,3,0),GLYPH_NEUTRAL,
                    sel && sel->clip.kind ? 0 : GLYPH_DISABLED,"Show in Files",15,GLYPH_NONE);
    glyph_ui_button(u,USE,glyph_grid_cell(actions,5,1,6,4,0),GLYPH_PRIMARY,
                    avail,"Copy",15,GLYPH_NONE);
}

void studio_draw(compositor_t *c)
{
    if (!view.mode) return;
    if (view.still.buf && (c->back.w != view.still.w || c->back.h != view.still.h)) {
        dismiss(c);
        return;
    }
    glyph_ui_begin(&view.ui,&c->back,comp_ui_width(c));
    if (view.mode == HISTORY) history_draw(&view.ui);
    else capture_draw(c,&view.ui);
}
