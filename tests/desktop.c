/* Headless desktop regression tests. Real Glyph rasterizer, no OS devices. */
#include "about.h"
#include "error_viewer.h"
#include "lumen_server.h"
#include "switcher.h"
#include "studio.h"
#include <apps.h>
#include <assert.h>
#include <font.h>
#include <icons.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { W = 801, H = 600, PITCH = W + 7 };
static uint32_t fb[H * PITCH], back[H * PITCH], expected[H * PITCH];
static compositor_t c;
static int req_w, req_h, requests, launches, close_requests;
static glyph_window_t *modified;
static uint32_t fill;
uint64_t test_scene_time_ms;

/* Observe the asynchronous resize request, then let the test decide when
 * the client's new buffer arrives. */
void lumen_proxy_request_resize(glyph_window_t *w, int width, int height)
{
    assert(w->resizable);
    requests++;
    req_w = width;
    req_h = height;
}
void lumen_proxy_notify_focus(glyph_window_t *w, int active)
{
    assert(w->focused_window == active);
    assert(!active || (w->visible && w->presented));
}
void lumen_proxy_send_drag_over(glyph_window_t *w, int x, int y, uint8_t op)
{ (void)w; (void)x; (void)y; (void)op; }
void lumen_proxy_send_drag_leave(glyph_window_t *w) { (void)w; }
void lumen_proxy_send_drop(glyph_window_t *w, int x, int y, uint8_t op, const char *path)
{ (void)w; (void)x; (void)y; (void)op; (void)path; }
static lumen_set_menu_t test_menu;
static uint32_t invoked;
static int invocations;
const lumen_set_menu_t *lumen_focused_menu(compositor_t *comp)
{
    return comp->focused && test_menu.col_count ? &test_menu : NULL;
}
int lumen_run_command(compositor_t *comp, uint32_t command)
{
    assert(comp == &c && comp->focused);
    invoked = command;
    invocations++;
    return 1;
}
int studio_active(void) { return 0; }
void studio_draw(compositor_t *comp) { (void)comp; }
void studio_mouse(compositor_t *comp, int pressed, int scroll, int moved)
{ (void)comp; (void)pressed; (void)scroll; (void)moved; }

static int error_sounds;
void comp_play_sound(const char *event)
{
    assert(!strcmp(event,"error"));
    ++error_sounds;
}
int lumen_window_dirty_document(glyph_window_t *win) { return win == modified; }
static void review_close(glyph_window_t *win)
{
    assert(win == modified);
    close_requests++;
}
const char *glyph_window_icon_id(const char *title) { (void)title; return NULL; }
int glyph_apps_scan(glyph_app_t *apps, int max)
{
    assert(max >= 2);
    apps[0] = (glyph_app_t){ .id = "filemanager", .name = "Files" };
    apps[1] = (glyph_app_t){ .id = "terminal", .name = "Terminal" };
    return 2;
}
int glyph_apps_find(const char *id, glyph_app_t *app)
{
    glyph_app_t apps[2];
    int count=glyph_apps_scan(apps,2);
    for (int i=0; i<count; ++i)
        if (!strcmp(id,apps[i].id)) { *app=apps[i]; return 1; }
    return 0;
}
void glyph_icon_draw(surface_t *s, const char *id, const char *label, int x, int y, int size)
{ (void)s; (void)id; (void)label; (void)x; (void)y; (void)size; }
void comp_invoke(compositor_t *comp, const char *name)
{
    assert(comp == &c && !strcmp(name, "filemanager"));
    launches++;
}

static void fill_window(glyph_window_t *w)
{
    draw_fill_rect(&w->surface, 0, 0, w->surf_w, w->surf_h, fill);
}

static glyph_window_t *window(const char *name, int x, int y)
{
    glyph_window_t *w = glyph_window_create(name, 240, 160);
    assert(w);
    w->x = x;
    w->y = y;
    w->on_render = fill_window;
    assert(comp_add_window(&c, w));
    return w;
}

static void move_to(int x, int y, int buttons)
{
    comp_handle_mouse(&c, buttons, x - c.cursor_x, y - c.cursor_y, 0);
}

static void compare_full(int line)
{
    memcpy(expected, fb, sizeof(fb));
    c.full_redraw = 1;
    assert(comp_composite(&c));
    if (memcmp(expected,fb,sizeof(fb))) {
        int i = 0;
        while (expected[i] == fb[i]) ++i;
        fprintf(stderr,"desktop.c:%d: (%d,%d) partial %08x != full %08x\n",
                line,i%PITCH,i/PITCH,expected[i],fb[i]);
        abort();
    }
    assert(!comp_composite(&c));
    for (int y = 0; y < H; ++y)
        for (int x = W; x < PITCH; ++x)
            assert(fb[y * PITCH + x] == 0xcccccccc);
}
#define check_scene() do { assert(comp_composite(&c)); compare_full(__LINE__); } while (0)

static void test_initial_placement(void)
{
    const unsigned left = LUMEN_WIN_FLAG_PREFER_LEFT, right = LUMEN_WIN_FLAG_PREFER_RIGHT;
    compositor_t display = {0};
    display.fb.w = 1280;
    display.fb.h = 800;
    display.split[0] = 1; /* A two-thirds snap does not affect floating windows. */
    glyph_window_t *a = glyph_window_create("Source",604,580);
    glyph_window_t *b = glyph_window_create("Preview",560,376);
    assert(a && b);
    int prior = requests;
    assert(!comp_place_window(&display,a,0) && a->x == 337 && a->y == 63);
    glyph_window_t existing = {.visible=1,.x=a->x,.y=a->y};
    display.windows[0] = &existing;
    display.nwindows = 1;
    /* Ordinary titlebar cascade wraps vertically with just 58px free. */
    assert(!comp_place_window(&display,a,left | right) && a->x == 369 && a->y == 36);
    assert(!comp_place_window(&display,a,0) && a->x == 369 && a->y == 36);
    assert(comp_place_window(&display,a,left | LUMEN_WIN_FLAG_RESIZABLE));
    assert(comp_place_window(&display,b,right | LUMEN_WIN_FLAG_ADAPTIVE));
    assert(a->x == 17 && a->y == 63 && b->x == 679 && b->y == 165);
    assert(a->x + a->surf_w < b->x && !a->restore_cw && !b->restore_cw);
    assert(existing.x == 337 && existing.y == 63 && display.split[0] == 1 && requests == prior);
    glyph_window_destroy(a);
    glyph_window_destroy(b);

    glyph_window_t wide = {.surf_w=642,.surf_h=492};
    assert(comp_place_window(&display,&wide,left) && wide.x == 8);
    assert(comp_place_window(&display,&wide,right) && wide.x == 630);
    display.fb.w = 801;
    wide.surf_w = 401;
    assert(comp_place_window(&display,&wide,right) && wide.x == 400);
    wide.surf_w = 800;
    assert(comp_place_window(&display,&wide,left) && wide.x == 0);
    assert(comp_place_window(&display,&wide,right) && wide.x == 1);
}

static void test_adaptive(void)
{
    compositor_t display = {0};
    /* Real client sizes, including the compact and fractional-height fits.
     * No bitmap scaling and no rounding past the bottom of the work area. */
    const struct { int w,h, calc_w,calc_h, setup_w,setup_h, settings_w,settings_h; } modes[] = {
        { 800, 600, 400,438, 760,436, 798,438},
        {1280, 800, 400,540, 760,436, 864,600},
        {1600, 900, 500,675, 950,545,1062,738},
        {1920,1080, 600,810,1140,654,1296,900},
        {1920,1200, 700,945,1330,763,1494,1038},
        {2560,1440, 800,1080,1520,872,1728,1200},
        {3200,1800,1000,1350,1900,1090,2160,1500},
        {3840,2160,1200,1620,2280,1308,2592,1800}
    };
    for (size_t i = 0; i < sizeof(modes)/sizeof(modes[0]); ++i) {
        display.fb.w = modes[i].w;
        display.fb.h = modes[i].h;
        int sizes[][4] = {
            {400,540,modes[i].calc_w,modes[i].calc_h},
            {760,436,modes[i].setup_w,modes[i].setup_h},
            {864,600,modes[i].settings_w,modes[i].settings_h}
        };
        for (int j = 0; j < 3; ++j) {
            int w = sizes[j][0], h = sizes[j][1];
            comp_adapt_size(&display, &w, &h);
            assert(w == sizes[j][2] && h == sizes[j][3]);
            assert(w + 2 * GLYPH_BORDER_WIDTH <= display.fb.w);
            assert(h + GLYPH_TITLEBAR_HEIGHT + 2 * GLYPH_BORDER_WIDTH <=
                   comp_snap_rect(&display, SNAP_TOP).h);
        }
        assert(comp_ui_width(&display) >= 800);
    }
    glyph_window_t win = {.visible = 1};
    display.windows[0] = &win;
    display.nwindows = 1;
    glyph_theme_set_animations(1);
    comp_start_open_anim(&win);
    assert(win.anim);
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&display) && !win.anim);
    comp_start_open_anim(&win);
    assert(!win.anim);
}

static void test_greeter_handoff(void)
{
    /* The greeter shades the edges, leaving the sun untouched. Turning
     * off animation mid-frame must restore the exact unshaded desktop. */
    memcpy(expected,fb,sizeof(fb));
    glyph_theme_set_animations(1);
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC,&ts));
    c.from_greeter = 1;
    c.dawn_started = ts.tv_sec*1000ULL + ts.tv_nsec/1000000;
    assert(comp_has_anim(&c) && comp_composite(&c));
    assert(fb[W/2] != expected[W/2]);
    assert(fb[H/2*PITCH+W/2] == expected[H/2*PITCH+W/2]);
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c) && !c.dawn_started);
    assert(comp_composite(&c) && !memcmp(expected,fb,sizeof(fb)));
    c.from_greeter = 0;
}

static void test_screenshot_preview(void)
{
    memcpy(expected,fb,sizeof(fb));
    for (int animate = 0; animate <= 1; ++animate) {
        glyph_theme_set_animations(animate);
        comp_start_screenshot(&c);
        assert(comp_has_anim(&c) == animate);
        assert(!c.full_redraw && c.repaint == animate && comp_composite(&c));
        assert(fb[0] != expected[0] || !animate);
        c.shot_started -= 101; /* slow frame must skip straight past the flash */
        assert(!comp_has_anim(&c) && !c.shot_flash);
        assert(comp_composite(&c) == animate && fb[0] == expected[0]);
        assert(c.last_thumb.w && fb[14*PITCH+W-22] == 0x00ffffff);
        for (int y = 0; y < H; ++y)
            assert(!memcmp(back+y*PITCH,expected+y*PITCH,W*sizeof(*back)));
        /* No frames on idle polls, and an unrelated repaint keeps the preview. */
        for (int i = 0; i < 120; ++i)
            assert(!comp_has_anim(&c) && !comp_composite(&c));
        assert(c.shot_thumb.buf);
        c.full_redraw = 1;
        assert(comp_composite(&c) && fb[14*PITCH+W-22] == 0x00ffffff);
        c.shot_started -= 1900;
        assert(!comp_has_anim(&c) && !c.shot_thumb.buf);
        assert(!c.ndirty && !c.full_redraw && !c.repaint && comp_composite(&c));
        assert(!memcmp(fb,expected,sizeof(fb)) && !comp_composite(&c));
    }
    glyph_theme_set_animations(0);
}

static void test_paint(void)
{
    glyph_window_t *a = window("A", -34, 150);
    glyph_window_t *b = window("B", 180, 205);
    glyph_window_t *d = window("D", 408, 324);
    fill = C_SHADOW;
    check_scene();
    assert(b->blur_cache_valid && d->blur_cache_valid);
    fill = 0x3566f1;
    glyph_window_mark_all_dirty(a);
    check_scene();  /* changed underlay propagates from A through B to D */
    glyph_theme_set_night_light(1);
    c.full_redraw = 1;
    check_scene();
    glyph_window_mark_all_dirty(b);
    check_scene();
    glyph_theme_set_night_light(0);
    c.disable_software_blur = 1;
    c.full_redraw = 1;
    check_scene();
    c.disable_software_blur = 0;
    comp_remove_window(&c, d);
    comp_remove_window(&c, b);
    comp_remove_window(&c, a);
    check_scene();
}

static void test_materials(void)
{
    int x = 123, y = 104;
    int title = (y + 12) * PITCH + x + 120;
    int body = (y + 80) * PITCH + x + 120;
    for (int light = 0; light <= 1; ++light) {
        glyph_theme_set_light(light);
        c.full_redraw = 1;
        glyph_window_t *under = window("Paper",x-10,y-40);
        fill = 0xffffff;
        check_scene();
        under->on_render = NULL; /* focus changes must not replace the white fill */
        glyph_window_t *top = window("Glass",x,y);
        top->glass_pixels = 1;
        fill = glyph_glass(0, GLYPH_GLASS_BODY);
        check_scene();
        /* White below an untinted layer contributes t*255/256. */
        assert(fb[body] == (light ? 50u : 57u) * 0x10101u);
        /* Gallery previews resolve glass against the supplied neutral
         * fill, not the white window below. Skip chrome and honor pitch. */
        uint32_t tile[12] = {0};
        surface_t preview = {tile, 3, 3, 4};
        comp_draw_preview(&preview, top, (glyph_rect_t){1,0,2,3}, 0x808080);
        for (int i = 0; i < 12; ++i) {
            uint32_t expected = i%4 == 1 || i%4 == 2 ? (light ? 25u : 29u)*0x10101u : 0;
            assert(tile[i] == expected);
        }
        uint32_t bright_title = fb[title];
        assert(top->blur_cache_valid && top->blur_cache_h == top->surf_h);
        assert(under->blur_cache_h < under->surf_h); /* legacy title only */

        /* Cache reuse: a content change and an overview repaint should
         * not replace a single backdrop sample. Restore via lower damage. */
        int sample = 80 * top->blur_cache_w + 120;
        top->blur_cache[sample] = 0x123456;
        glyph_window_mark_all_dirty(top);
        assert(comp_composite(&c) && top->blur_cache[sample] == 0x123456);
        switcher_open(&c);
        assert(comp_composite(&c) && top->blur_cache[sample] == 0x123456);
        switcher_key(&c,27);
        under->on_render = fill_window;
        fill = 0;
        glyph_window_mark_all_dirty(under);
        check_scene();
        assert(!fb[body] && fb[title] != bright_title);

        /* Legacy keys are ordinary media pixels inside a glass window. */
        uint32_t *px = top->surface.buf + sample;
        px[0] = C_SHADOW;
        px[1] = C_TERM_BG;
        px[2] = C_PANEL_CLEAR;
        px[3] = 0xffbadcab;
        px[4] = 0x80ffffff;
        top->admin = 1;
        fill = 0xffffff;
        glyph_window_mark_all_dirty(under);
        check_scene();
        assert(fb[title] == 0xb0202a);
        assert(fb[body] == C_SHADOW && fb[body+1] == C_TERM_BG);
        assert(fb[body+2] == C_PANEL_CLEAR && fb[body+3] == 0xbadcab);
        assert(fb[body+4] == 0xffffff); /* malformed contribution saturates */

        /* A new key must grow a legacy title strip into a complete cache.
         * High bytes in an unflagged body are padding, not transmission. */
        top->glass_pixels = 0;
        top->admin = 0;
        assert(glyph_window_resize(top,240,160));
        fill = 0x80123456;
        check_scene();
        assert(fb[body] == 0x123456 && top->blur_cache_h < top->surf_h);
        fill = C_SHADOW;
        glyph_window_mark_all_dirty(top);
        check_scene();
        assert(top->blur_cache_h == top->surf_h && fb[body] != C_SHADOW);
        comp_remove_window(&c,top);
        comp_remove_window(&c,under);
        check_scene();
    }
    glyph_theme_set_light(0);
    c.full_redraw = 1;
}

static void update(glyph_window_t *w, glyph_rect_t r, uint32_t p)
{
    draw_fill_rect(&w->surface,r.x,r.y,r.w,r.h,p);
    glyph_window_mark_dirty_rect(w,r);
}

static int renders;
static void paint_dirty(glyph_window_t *w)
{
    glyph_rect_t r = w->dirty_rect;
    draw_fill_rect(&w->surface,r.x,r.y,r.w,r.h,fill);
    ++renders;
}

static void receive_key(glyph_window_t *w, char key) { (void)w; (void)key; }

static void test_content_damage(void)
{
    glyph_window_t *a = window("Editor",-19,84);
    a->on_render = NULL;
    a->glass_pixels = a->resizable = 1;
    update(a,a->dirty_rect,glyph_glass(THEME_SURFACE,GLYPH_GLASS_BODY));
    check_scene();

    /* Both high-byte conventions, overbright channels and unaligned
     * starts/tails. Check against the formula, not just the full painter. */
    glyph_rect_t strip = {31,62,129,2};
    for (int n = 0; n < 258; ++n)
        a->surface.buf[(strip.y+n/129)*a->surface.pitch+strip.x+n%129] =
            ((uint32_t)n<<24) | 0x13f980;
    glyph_window_mark_dirty_rect(a,strip);
    int outside = (a->y+strip.y)*PITCH + a->x+strip.x-1;
    uint32_t saved = fb[outside];
    fb[outside] = 0xdeadbeef; /* a one-pixel over-present is observable */
    assert(comp_composite(&c) && fb[outside] == 0xdeadbeef);
    fb[outside] = saved;
    for (int n = 0; n < 256; ++n) {
        int x = a->x+strip.x+n%129, y = a->y+strip.y+n/129;
        uint32_t bg = a->blur_cache[(y-a->blur_cache_y)*a->blur_cache_w+x-a->blur_cache_x];
        uint32_t col = 0;
        for (int shift = 0; shift < 24; shift += 8) {
            unsigned v = (0x13f980 >> shift & 255) + ((bg >> shift & 255)*(n == 255 ? 0 : n)/256);
            col |= (v > 255 ? 255 : v) << shift;
        }
        assert(fb[y*PITCH+x] == col);
    }
    update(a,(glyph_rect_t){0,50,22,2},0xff55eecc);
    check_scene();
    update(a,(glyph_rect_t){a->surf_w-10,a->surf_h-9,7,6},0x234567);
    check_scene(); /* partial grip lines and the antialiased corner */
    move_to(a->x+a->surf_w-5,a->y+a->surf_h-5,0);
    check_scene();
    move_to(a->x+a->surf_w-15,a->y+15,0);
    check_scene();
    move_to(600,400,0);
    check_scene();
    assert(comp_arrange_key(&c,'g') && comp_composite(&c));
    update(a,(glyph_rect_t){20,72,156,39},0x677889);
    check_scene(); /* live typing behind the framebuffer-only guide */
    assert(comp_frame_key(&c,27));
    check_scene();

    glyph_window_t *b = window("Opaque",51,125);
    b->on_render = NULL;
    update(b,b->dirty_rect,0x234567);
    check_scene();
    assert(b->blur_cache_h < b->surf_h);
    a->on_render = paint_dirty;
    fill = 0x345678;
    renders = 0;
    glyph_rect_t caret = {154,124,9,17};
    glyph_window_mark_dirty_rect(a,caret);
    assert(!comp_composite(&c)); /* occluded, but not lost on reveal */
    assert(!a->has_dirty && renders == 1);
    a->on_render = NULL;
    comp_minimize_window(&c,b);
    check_scene();
    assert(fb[(a->y+caret.y)*PITCH+a->x+caret.x] == fill);
    comp_activate_window(&c,b->gid);
    check_scene();
    update(b,(glyph_rect_t){73,101,3,2},C_SHADOW);
    check_scene(); /* first legacy key expands a title-only pane */
    assert(b->blur_cache_h == b->surf_h);

    c.disable_software_blur = 1;
    c.full_redraw = 1;
    check_scene();
    update(a,caret,0xff44ee99);
    check_scene(); /* an unblurred legacy key still samples the lower layer */
    c.disable_software_blur = 0;
    c.full_redraw = 1;
    b->glass_pixels = 1;
    uint32_t glass = glyph_glass(0x432121,GLYPH_GLASS_BODY);
    update(b,(glyph_rect_t){0,0,b->surf_w,b->surf_h},glass);
    glyph_window_t *d = window("Third",103,133);
    d->on_render = NULL;
    d->glass_pixels = 1;
    update(d,d->dirty_rect,glass);
    check_scene();
    /* Exercise propagated blur halos, clamping, multiple dirty layers
     * and consecutive repairs without refreshing either cache in between. */
    for (int i = 0; i < 18; ++i) {
        update(a,(glyph_rect_t){65+9*i,40+8*i,13,7},i & 1 ? 0xffeedd : 0x80234567);
        if (i%3 == 0) update(b,(glyph_rect_t){64,51,3,5},0x708090+i);
        if (i%3 == 2) check_scene();
        else assert(comp_composite(&c));
    }
    glyph_theme_set_night_light(1);
    c.full_redraw = 1;
    check_scene();
    update(a,caret,0xff40ee00);
    check_scene();
    glyph_theme_set_night_light(0);
    c.full_redraw = 1;
    check_scene();
    move_to(d->x+61,d->y+14,1);
    move_to(d->x+78,d->y+19,1);
    assert(c.dragging);
    check_scene();
    move_to(c.cursor_x+10,c.cursor_y+9,1);
    check_scene();
    move_to(c.cursor_x,c.cursor_y,0);
    assert(!c.dragging);
    check_scene(); /* restore full glass after motion over two layers */
    comp_remove_window(&c,d);
    comp_remove_window(&c,b);
    check_scene();

    /* A foreground popup may cover a pane but cannot change its backdrop. */
    uint32_t sample = a->blur_cache[1000];
    a->blur_cache[1000] = 0x112233;
    b = window("Run",34,117);
    assert(comp_composite(&c) && a->blur_cache[1000] == 0x112233);
    comp_remove_window(&c,b);
    assert(comp_composite(&c) && a->blur_cache[1000] == 0x112233);
    a->blur_cache[1000] = sample;
    comp_remove_window(&c,a);
    check_scene();

    /* The server can coalesce a keystroke and a distant footer update
     * into one large rect. Unchanged rows must not reach the device. */
    a = window("Editor",51,80);
    assert(glyph_window_resize(a,640,420));
    a->on_render = NULL;
    a->glass_pixels = 1;
    update(a,a->dirty_rect,glass);
    check_scene();
    int gap = (a->y+172)*PITCH + a->x+119;
    saved = fb[gap];
    fb[gap] = 0xdeadbeef;
    update(a,(glyph_rect_t){20,53,12,20},0x112233);
    update(a,(glyph_rect_t){470,380,75,18},0x778899);
    assert(comp_composite(&c) && fb[gap] == 0xdeadbeef);
    fb[gap] = saved;
    glyph_window_mark_dirty_rect(a,(glyph_rect_t){20,53,525,345});
    check_scene();
    comp_remove_window(&c,a);
    check_scene();
}

/* Compare the framed-client shortcut with a fresh scene. Neither
 * rereading the shared buffer nor painting the gap is allowed. */
static void test_snapshot_bands(void)
{
    enum { CW = 401, CH = 313 };
    uint32_t *shared = calloc(CW*CH,sizeof(*shared));
    glyph_window_t *w = window("Editor",42,65);
    assert(shared && glyph_window_resize(w,CW,CH));
    w->on_render = NULL;
    w->glass_pixels = 1;
    glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
    assert(!c.band_gid);
    check_scene();

    int gap = (w->y+151)*PITCH+w->x+101;
    uint32_t saved = fb[gap];
    uint32_t clean = back[gap];
    fb[gap] = 0xdeadbeef;
    back[gap] = 0x1122aabb;
    shared[20*CW+21] = 0x234567;
    shared[182*CW+191] = 0xabcdef;
    glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
    assert(c.band_gid == w->gid && c.bands[0].w == 1 && c.bands[1].w == 1);
    shared[20*CW+21] = 0x111111;
    assert(comp_composite(&c) && !c.band_gid && fb[gap] == 0xdeadbeef);
    assert(back[gap] == 0x1122aabb);
    back[gap] = clean;
    fb[gap] = saved;
    assert(fb[(w->y+GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH+20)*PITCH+
              w->x+GLYPH_BORDER_WIDTH+21] == 0x234567);
    compare_full(__LINE__);

    /* Another update before painting fills the gap without expanding
     * the overall bounds. It must invalidate the two-band hint. */
    shared[182*CW+191] = 0x224466;
    glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
    assert(c.band_gid == w->gid);
    shared[100*CW+101] = 0x112233;
    glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
    assert(!c.band_gid);
    check_scene();

    /* Count untouched rows strictly between two changed scanlines. */
    for (int rows = 63; rows <= 64; ++rows) {
        shared[20*CW+21] ^= 0x121212;
        shared[(21+rows)*CW+191] ^= 0x454545;
        glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
        assert(c.band_gid == (rows == 64 ? w->gid : 0));
        check_scene();
    }

    glyph_window_t *overlay = window("Glass",55,82);
    overlay->on_render = NULL;
    overlay->glass_pixels = 1;
    update(overlay,overlay->dirty_rect,glyph_glass(THEME_SURFACE,GLYPH_GLASS_BODY));
    check_scene();
    shared[20*CW+21] ^= 0x00ffff;
    shared[170*CW+191] ^= 0x00ffff;
    glyph_window_mark_dirty_rect(w,comp_snapshot(&c,w,shared));
    assert(c.band_gid == w->gid);
    check_scene();
    comp_remove_window(&c,overlay);
    comp_remove_window(&c,w);
    free(shared);
    check_scene();
}

static void test_chromeless_damage(void)
{
    glyph_window_t *w = window("Quick Terminal",22,45);
    w->chromeless = w->glass_pixels = 1;
    w->on_render = NULL;
    w->tag = 5;
    w->on_key = receive_key;
    update(w,w->dirty_rect,glyph_glass(0x123456,GLYPH_GLASS_BODY));
    check_scene();
    w->on_render = paint_dirty;
    fill = C_PANEL_CLEAR; /* keyboard surfaces have no panel holes */
    renders = 0;
    glyph_window_mark_dirty_rect(w,(glyph_rect_t){0,70,w->surf_w,18});
    check_scene();
    assert(renders == 1 && fb[(w->y+73)*PITCH+w->x+21] == C_PANEL_CLEAR);
    fill = 0x60e08020;
    glyph_window_mark_dirty_rect(w,(glyph_rect_t){0,w->surf_h-5,w->surf_w,5});
    check_scene();
    w->tag = -1;
    comp_remove_window(&c,w);
    check_scene();

    w = window("Panel",55,46);
    assert(glyph_window_resize(w,582,181)); /* more than one scratch strip */
    w->chromeless = w->glass_pixels = 1;
    w->blit_src = w->surface.buf;
    update(w,w->dirty_rect,C_PANEL_CLEAR);
    check_scene();
    glyph_rect_t popup = {4,5,126,147};
    update(w,popup,glyph_glass(THEME_SURFACE,GLYPH_GLASS_TITLE));
    int untouched = (w->y+32)*PITCH+w->x+161;
    uint32_t old = fb[untouched];
    fb[untouched] = 0xdeadbeef;
    glyph_window_mark_all_dirty(w);
    assert(comp_composite(&c) && fb[untouched] == 0xdeadbeef);
    fb[untouched] = old;
    glyph_window_mark_all_dirty(w);
    check_scene();
    update(w,popup,C_PANEL_CLEAR);
    glyph_window_mark_all_dirty(w);
    check_scene();
    comp_remove_window(&c,w);
    check_scene();
}

static void test_stack(void)
{
    glyph_window_t *a = window("First", 30, 90);
    glyph_window_t *panel = glyph_window_create("", 180, 20);
    panel->chromeless = panel->always_on_top = 1;
    panel->glass_pixels = 1;
    panel->x = 325;
    panel->y = 30;
    panel->blit_src = panel->surface.buf;
    panel->blit_src[7 * panel->surf_w + 10] = C_PANEL_CLEAR;
    assert(comp_add_window(&c, panel));
    assert(c.focused == a && !panel->focused_window);
    check_scene();
    assert(fb[37 * PITCH + 335] == fb[37 * PITCH + 310]);
    assert(!comp_window_at(&c,335,37));
    assert(comp_window_at(&c,336,37) == panel);
    panel->y = BAR_MARGIN_TOP;
    assert(!comp_dismiss_panel(&c,panel));
    assert(comp_dismiss_panel(&c,NULL) && c.focused == a);
    glyph_window_t *setup=glyph_window_create("Setup",W,H);
    assert(setup);
    setup->x=setup->y=0;
    setup->surf_w=W;
    setup->surf_h=H;
    setup->chromeless=setup->always_on_top=1;
    setup->on_key=receive_key;
    assert(comp_add_window(&c,setup) && c.focused==setup);
    assert(!comp_dismiss_panel(&c,NULL));
    comp_remove_window(&c,setup);
    assert(comp_dismiss_panel(&c,NULL) && c.focused==a);
    glyph_window_t *b = window("Second", 70, 120);
    assert(c.focused == b && !a->focused_window && b->focused_window);
    assert(c.windows[c.nwindows - 1] == panel);
    comp_minimize_window(&c, b);
    assert(c.focused == a && !b->visible);
    switcher_open(&c);
    switcher_key(&c, 'S');
    switcher_key(&c, 'e');
    switcher_key(&c, '\r');
    assert(c.focused == b && !b->minimized);
    comp_remove_window(&c, b);
    assert(c.focused == a);
    switcher_open(&c);
    comp_remove_window(&c, a);
    switcher_refresh(&c);
    /* A single z matches the Time Zone settings shortcut. */
    switcher_key(&c, 'z');
    switcher_key(&c, 'z');
    switcher_key(&c, '\r');
    assert(switcher_active() && !launches);
    switcher_key(&c, 127);
    switcher_key(&c, 127);
    switcher_key(&c, 'm');
    switcher_key(&c, 'a');
    switcher_key(&c, '\r');
    assert(!switcher_active() && launches == 1 && !c.focused);
    comp_remove_window(&c, panel);
}

static void test_quit_confirmation(void)
{
    glyph_window_t *a = window("Same", 0, 0);
    glyph_window_t *b = window("Same", 70, 120);
    quit_watch_t pending = {.attempt=17,.pid=22,.gid=b->gid,.sent_ms=800,
                            .offered=1,.app="editor"};
    switcher_confirm(&c,APP_FORCE_QUIT);
    assert(!switcher_active());
    c.quit = pending;
    switcher_confirm(&c,APP_FORCE_QUIT);
    check_scene();
    switcher_key(&c,'\r');
    assert(!c.confirmed && !c.quit.attempt && !switcher_active());
    c.quit = pending;
    switcher_confirm(&c,APP_FORCE_QUIT);
    switcher_key(&c,'\t');
    switcher_key(&c,27);
    assert(!c.confirmed && !c.quit.attempt && !switcher_active());
    c.quit = pending;
    switcher_confirm(&c,APP_FORCE_QUIT);
    switcher_key(&c,'\t');
    switcher_key(&c,'\r');
    assert(c.confirmed == APP_FORCE_QUIT && c.quit.attempt == 17);
    comp_minimize_window(&c,b);
    assert(c.focused == a && !c.confirmed && !c.quit.attempt);
    comp_activate_window(&c,b->gid);
    c.quit = pending;
    switcher_confirm(&c,APP_FORCE_QUIT);
    comp_remove_window(&c,b);
    assert(c.focused == a && !c.quit.attempt && !switcher_active());
    comp_remove_window(&c,a);
}

static void test_animation_damage(void)
{
    /* A deferred CREATE is invisible. Once revealed, paint the animation
     * without a forced screen redraw and restore the lift on its last frame. */
    check_scene();
    glyph_window_t *w = glyph_window_create("Deferred", 230, 120);
    assert(w);
    w->x = 55;
    w->y = 108;
    w->presented = 0;
    w->on_render = fill_window;
    assert(comp_add_window(&c, w));
    assert(!comp_composite(&c));
    w->presented = 1;
    glyph_theme_set_animations(1);
    comp_start_open_anim(w);
    assert(comp_has_anim(&c) && comp_composite(&c));
    assert(w->blur_cache && w->blur_cache_valid && w->blur_cache_y == w->y);
    uint32_t *cache = w->blur_cache;
    assert(!w->has_dirty && comp_composite(&c) && w->blur_cache == cache);
    cache[0] = 0x123456; /* unused outside the rounded corner */
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c));
    assert(comp_composite(&c) && w->blur_cache[0] == 0x123456);
    compare_full(__LINE__);
    comp_remove_window(&c, w);
}

static void test_motion_damage(void)
{
    glyph_window_t *under = window("Editor",60,72);
    assert(glyph_window_resize(under,650,420));
    under->glass_pixels = 1;
    fill = glyph_glass(0x234567,GLYPH_GLASS_BODY);
    glyph_window_t *top = window("Run",270,238);
    check_scene();
    glyph_theme_set_animations(1);
    comp_minimize_window(&c,top);
    assert(comp_has_anim(&c));
    check_scene(); /* focus also changed on this first frame */
    int outside = (under->y+64)*PITCH+under->x+40;
    uint32_t saved = fb[outside];
    fb[outside] = 0xdeadbeef;
    c.motion.started -= 65;
    assert(comp_has_anim(&c) && comp_composite(&c));
    assert(c.motion.image.buf && c.motion.frame.w > c.motion.to.w &&
           c.motion.frame.w < c.motion.from.w);
    assert(fb[outside] == 0xdeadbeef); /* never present the untouched underlay */
    fb[outside] = saved;
    compare_full(__LINE__);
    /* A client can repaint before the next animation tick. Its new frame
     * must stay behind the moving snapshot even without comp_has_anim(). */
    fill = 0x324658;
    glyph_window_mark_all_dirty(under);
    check_scene();
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c));
    check_scene();
    comp_remove_window(&c,top);
    glyph_theme_set_animations(1);
    comp_start_screenshot(&c);
    assert(comp_has_anim(&c) && comp_composite(&c));
    /* The same early wake must not punch a hole through the flash. */
    fill = 0x485668;
    glyph_window_mark_all_dirty(under);
    check_scene();
    c.shot_started -= 2100;
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c));
    comp_remove_window(&c,under);
    check_scene();
}

static void test_window_motion(void)
{
    glyph_window_t *w = window("Motion",170,116);
    w->resizable = 1;
    fill = 0x31ab74;
    check_scene();
    glyph_theme_set_animations(1);
    comp_minimize_window(&c,w);
    assert(!w->visible && !c.focused && !comp_window_at(&c,220,190));
    assert(c.motion.image.buf && c.motion.kind == MOTION_MINIMIZE);
    c.motion.started -= 80;
    assert(comp_has_anim(&c) && comp_composite(&c));
    glyph_rect_t r = c.motion.frame;
    assert(r.y > w->y && r.w < w->surf_w && r.w > c.motion.to.w);
    c.motion.started -= 1000;
    assert(!comp_has_anim(&c) && !c.motion.image.buf);
    check_scene();

    comp_activate_window(&c,w->gid);
    assert(w->visible && c.focused == w && c.motion.kind == MOTION_RESTORE);
    c.motion.started -= 60;
    assert(comp_has_anim(&c) && comp_composite(&c));
    assert(c.motion.frame.w > c.motion.from.w && c.motion.frame.w < w->surf_w);
    move_to(220,190,1);
    assert(!c.motion.image.buf);
    move_to(220,190,0);
    check_scene();

    for (int i = 0; i < 2; ++i) {
        comp_toggle_maximize(&c,w);
        assert(c.motion.image.buf && c.motion.kind == MOTION_RESIZE);
        assert(glyph_window_resize(w,req_w,req_h));
        c.motion.started -= 65;
        assert(comp_has_anim(&c) && comp_composite(&c));
        assert(c.motion.frame.w > 242 && c.motion.frame.w < W);
        c.motion.started -= 1000;
        assert(!comp_has_anim(&c));
        check_scene();
    }
    comp_remove_window(&c,w);
    assert(!c.nwindows && !c.focused && c.motion.kind == MOTION_CLOSE);
    c.motion.started -= 50;
    assert(comp_has_anim(&c) && comp_composite(&c));
    assert(c.motion.alpha > 0 && c.motion.alpha < 256);
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c) && !c.motion.image.buf);
    check_scene();
    w = window("Reduced",170,116);
    comp_minimize_window(&c,w);
    comp_activate_window(&c,w->gid);
    comp_remove_window(&c,w);
    assert(!comp_has_anim(&c) && !c.motion.image.buf);
    check_scene();
}

static void test_snap(void)
{
    glyph_window_t *w = window("Files", 200, 125);
    int right = w->x + w->surf_w;
    assert(comp_control_at(w, right - 45, 140) == CONTROL_MINIMIZE);
    w->resizable = 1;
    assert(comp_control_at(w, right - 45, 140) == CONTROL_MAXIMIZE);
    assert(comp_control_at(w, right - 15, 140) == CONTROL_CLOSE);
    check_scene();
    move_to(240, 140, 1);
    move_to(241, 141, 1);
    assert(!c.dragging);
    move_to(W - 1, 205, 1);
    assert(c.snap == SNAP_RIGHT && !req_w);
    check_scene();
    move_to(W - 1, 205, 0);
    assert(c.snap == SNAP_NONE && w->x == W / 2);
    assert(req_w + 2 * GLYPH_BORDER_WIDTH == W - W / 2);
    assert(glyph_window_resize(w, req_w, req_h));
    assert(w->y + w->surf_h == H - WORK_BOTTOM_RESERVE);
    comp_toggle_maximize(&c, w);
    assert(w->maximized && glyph_window_resize(w, req_w, req_h));
    assert(w->surf_w == W);
    comp_toggle_maximize(&c, w);
    assert(!w->maximized && req_w == 240 && req_h == 160);
    assert(w->x == 200 && w->y == 125);
    assert(glyph_window_resize(w, req_w, req_h));
    comp_remove_window(&c, w);
}

static void test_cursors(void)
{
    glyph_window_t *w = window("Terminal",200,125);
    move_to(200,205,0);
    assert(comp_cursor_shape(&c) != GLYPH_CURSOR_EW); /* fixed size */
    w->resizable = 1;
    move_to(250,205,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_TEXT);
    move_to(250,140,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_ARROW);
    move_to(440,127,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_HAND); /* close beats resize */
    move_to(250,126,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_NS);
    move_to(201,315,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_NESW);
    move_to(201,126,1);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_NWSE);
    int before = requests;
    move_to(171,106,1);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_NWSE && requests == before);
    assert(c.preview.x == 170 && c.preview.y == 105);
    assert(c.preview.w == 272 && c.preview.h == 212);
    move_to(171,106,0);
    assert(requests == before+1 && req_w == 270 && req_h == 180);
    assert(glyph_window_resize(w,req_w,req_h));
    move_to(440,175,1);
    move_to(465,190,1);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_EW);
    move_to(465,190,0);
    assert(req_w == 295 && req_h == 180); /* perpendicular movement ignored */
    assert(glyph_window_resize(w,req_w,req_h));
    w->maximized = 1;
    assert(comp_cursor_shape(&c) != GLYPH_CURSOR_EW);
    comp_remove_window(&c,w);
    move_to(50,50,1);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_SELECT);
    move_to(50,50,0);
    assert(comp_cursor_shape(&c) == GLYPH_CURSOR_ARROW);
    check_scene();
}

static void test_arrangement(void)
{
    glyph_window_t *a = window("Files",30,60);
    glyph_window_t *b = window("Files",120,100);
    assert(!comp_arrange_key(&c,'1')); /* fixed-size client */
    b->resizable = 1;
    assert(comp_arrange_key(&c,'1') && b->x == 0);
    assert(glyph_window_resize(b,req_w,req_h));
    assert(comp_arrange_key(&c,'2') && b->x == W/2);
    assert(glyph_window_resize(b,req_w,req_h));
    assert(comp_arrange_key(&c,'0') && b->x == 120 && b->y == 100);
    assert(req_w == 240 && req_h == 160 && !b->restore_cw);
    assert(glyph_window_resize(b,req_w,req_h));
    check_scene();

    req_w = req_h = 0;
    move_to(b->x+b->surf_w-6,b->y+b->surf_h-6,1);
    assert(c.resizing && !comp_arrange_key(&c,'m'));
    move_to(661,460,1);
    assert(!req_w && !req_h);
    check_scene();
    move_to(661,460,0);
    assert(!c.resizing && !c.drag_win && req_w == 545 && req_h == 334);
    assert(glyph_window_resize(b,req_w,req_h));
    check_scene();
    int close = b->x+b->surf_w-16;
    move_to(close,b->y+15,1);
    assert(c.nwindows == 2 && c.pressed == CONTROL_CLOSE);
    move_to(close-60,b->y+15,0);
    assert(!c.drag_win && !c.pressed && c.nwindows == 2 && !b->minimized);
    check_scene();

    /* Alt+Tab previews never steal focus until release. A stale release
     * cannot select a result in a different view, even after cancellation. */
    switcher_cycle(&c,1);
    assert(switcher_active() && c.focused == b);
    switcher_key(&c,'z');
    switcher_mouse(&c,0,1,1);
    check_scene();
    switcher_cycle(&c,0);
    assert(!switcher_active() && c.focused == a);
    switcher_cycle(&c,-1);
    switcher_cycle(&c,0);
    assert(!switcher_active() && c.focused == b);
    switcher_cycle(&c,1);
    switcher_cycle(&c,1);
    switcher_cycle(&c,0);
    assert(!switcher_active() && c.focused == b);
    switcher_cycle(&c,1);
    switcher_key(&c,27);
    switcher_open(&c);
    switcher_cycle(&c,0);
    assert(switcher_active() && c.focused == b);
    switcher_key(&c,27);
    switcher_confirm(&c,SESSION_POWER_OFF);
    switcher_cycle(&c,1);
    switcher_cycle(&c,0);
    assert(switcher_active() && !c.confirmed);
    switcher_key(&c,27);
    assert(!switcher_active() && c.focused == b);

    /* Two identically titled windows have distinct previews and ids. */
    switcher_windows(&c);
    check_scene();
    assert(!comp_arrange_key(&c,'1') && c.focused == b);
    /* Releasing over a different card must not accept either one. */
    move_to(W/4, H/2, 1);
    move_to(3*W/4, H/2, 1);
    move_to(3*W/4, H/2, 0);
    assert(switcher_active() && c.focused == b);
    switcher_key(&c,'\r');
    assert(!switcher_active() && c.focused == a);
    assert(comp_arrange_key(&c,'m') && c.focused == b && a->minimized);
    switcher_open(&c);
    switcher_key(&c,23);
    switcher_key(&c,0xf3);
    check_scene();
    switcher_key(&c,'\r');
    assert(c.focused == a && !a->minimized);
    switcher_cycle(&c,1);
    comp_remove_window(&c,b);
    switcher_refresh(&c);
    assert(!switcher_active() && c.focused == a);
    switcher_cycle(&c,0);
    switcher_windows(&c);
    switcher_key(&c,'z');
    switcher_key(&c,'\r');
    assert(switcher_active() && c.focused == a);
    switcher_key(&c,27);
    close = a->x+a->surf_w-16;
    int y = a->y+15;
    move_to(close,y,1);
    move_to(close,y,0);
    assert(!c.nwindows && !c.drag_win && !c.focused);
    check_scene();
}

static void test_keyboard_frame(void)
{
    glyph_window_t *w = window("Document",120,100);
    modified = w;
    w->on_close = review_close;
    assert(glyph_window_resize(w,480,340));
    int original = requests;
    assert(!comp_arrange_key(&c,'r')); /* fixed clients can still move */
    assert(!comp_arrange_key(&c,'\t')); /* PS/2 Ctrl+Alt+I belongs to main */
    assert(!comp_frame_key(&c,0xf1));
    glyph_theme_set_night_light(1);
    c.full_redraw = 1; /* display transform changed, as in main's theme tick */
    check_scene();
    memcpy(expected,fb,sizeof(fb));
    assert(comp_arrange_key(&c,'g') && c.frame == FRAME_MOVE);
    assert(comp_frame_key(&c,'\t') && c.frame == FRAME_MOVE);
    assert(comp_composite(&c) && memcmp(fb,expected,sizeof(fb)));
    assert(!comp_composite(&c) && !comp_has_anim(&c));
    uint32_t *cache = w->blur_cache;
    assert(cache && w->blur_cache_valid);
    assert(comp_frame_key(&c,0xf3) && c.preview.x == 136);
    assert(comp_frame_key(&c,' ') && comp_frame_key(&c,0xf1) && c.preview.y == 99);
    assert(w->x == 120 && w->y == 100 && requests == original);
    assert(!c.ndirty && !c.repaint && !c.full_redraw);
    assert(comp_composite(&c) && cache == w->blur_cache && w->blur_cache_valid);
    assert(comp_frame_key(&c,27) && !c.frame && comp_composite(&c));
    assert(!memcmp(fb,expected,sizeof(fb)) && !comp_composite(&c));
    glyph_theme_set_night_light(0);
    c.full_redraw = 1;
    check_scene();

    assert(comp_arrange_key(&c,'g'));
    for (int i = 0; i < 50; ++i) {
        comp_frame_key(&c,0xf3);
        comp_frame_key(&c,0xf2);
    }
    assert(c.preview.x == W-w->surf_w && c.preview.y == H-WORK_BOTTOM_RESERVE-w->surf_h);
    check_scene();
    assert(comp_frame_key(&c,'\r') && !c.frame && requests == original);
    assert(w->x == W-w->surf_w && w->y == H-WORK_BOTTOM_RESERVE-w->surf_h);
    check_scene();
    assert(comp_arrange_key(&c,'0') && w->x == (W-w->surf_w)/2);
    w->resizable = 1;
    assert(comp_arrange_key(&c,'r'));
    for (int i = 0; i < 50; ++i) {
        comp_frame_key(&c,0xf4);
        comp_frame_key(&c,0xf1);
    }
    assert(c.preview.w == 400 && c.preview.h == 332);
    assert(comp_frame_key(&c,'\t') && c.frame == FRAME_MOVE);
    int x = w->x, y = w->y;
    comp_frame_key(&c,0xf4);
    assert(w->x == x && w->y == y && w->client_w == 480 && requests == original);
    check_scene();
    assert(comp_frame_key(&c,'\n') && requests == original+1);
    assert(req_w == 398 && req_h == 300 && w->x == x-16 && w->y == y);
    assert(glyph_window_resize(w,req_w,req_h));
    check_scene();

    assert(comp_arrange_key(&c,'3') && glyph_window_resize(w,req_w,req_h));
    assert(comp_arrange_key(&c,'g') && c.preview.w == 400 && c.preview.x == x-16);
    comp_frame_key(&c,0xf3);
    comp_frame_key(&c,27);
    assert(w->maximized && w->restore_cw == 398 && requests == original+2);
    assert(comp_arrange_key(&c,'g'));
    comp_frame_key(&c,0xf3);
    comp_frame_key(&c,'\r');
    assert(!w->maximized && !w->restore_cw && w->x == x && requests == original+3);
    assert(req_w == 398 && req_h == 300 && glyph_window_resize(w,req_w,req_h));
    check_scene();

    /* Delayed ACK: the first request has not changed the surface yet,
     * but moving the tile still supersedes it with the saved size. */
    assert(comp_arrange_key(&c,'1') && req_h == 438);
    assert(comp_arrange_key(&c,'g') && comp_frame_key(&c,'\r'));
    assert(requests == original+5 && req_w == 398 && req_h == 300);
    assert(!w->restore_cw && w->x == x && w->y == y);

    /* No click-through to Close; no pending geometry across focus loss,
     * confirmation, overview, or disconnection. */
    assert(comp_arrange_key(&c,'r'));
    move_to(w->x+w->surf_w-16,w->y+15,1);
    move_to(c.cursor_x,c.cursor_y,0);
    assert(!c.frame && c.focused == w && !c.drag_win);
    assert(comp_arrange_key(&c,'g'));
    switcher_open(&c);
    assert(!c.frame && !comp_arrange_key(&c,'g'));
    switcher_key(&c,27);
    assert(comp_arrange_key(&c,'g'));
    switcher_confirm(&c,SESSION_SIGN_OUT);
    assert(!c.frame && switcher_active());
    switcher_key(&c,27);
    assert(comp_arrange_key(&c,'g'));
    glyph_window_t *other = window("Other",40,80);
    assert(!c.frame && !comp_frame_key(&c,'\r'));
    assert(comp_arrange_key(&c,'g'));
    comp_remove_window(&c,other);
    assert(!c.frame && c.focused == w);
    assert(!close_requests && w->on_close == review_close && lumen_window_dirty_document(w));
    move_to(w->x+w->surf_w-16,w->y+15,1);
    move_to(c.cursor_x,c.cursor_y,0);
    assert(close_requests == 1 && c.focused == w && lumen_window_dirty_document(w));
    modified = NULL;
    comp_remove_window(&c,w);
    check_scene();

    /* A fixed legacy dialog may be taller than the work area. Either
     * edge can be exposed, with Alt+0 recovering the title and controls. */
    w = window("Legacy",0,TOPBAR_HEIGHT);
    assert(glyph_window_resize(w,900,540));
    assert(comp_arrange_key(&c,'g'));
    for (int i = 0; i < 12; ++i) {
        comp_frame_key(&c,0xf4);
        comp_frame_key(&c,0xf1);
    }
    check_scene();
    assert(comp_frame_key(&c,'\r'));
    assert(w->x+w->surf_w == W && w->y+w->surf_h == H-WORK_BOTTOM_RESERVE);
    check_scene();
    assert(comp_arrange_key(&c,'0') && w->y == TOPBAR_HEIGHT);
    check_scene();
    comp_remove_window(&c,w);
    check_scene();
}

static void test_command_palette(void)
{
    glyph_window_t *a = window("Example",10,70);
    switcher_commands(&c);
    assert(!switcher_active());
    test_menu = (lumen_set_menu_t){.window_id=1,.col_count=2,.cols={
        {.title="File",.item_count=3,.items={{"Save",1},{"",0},{"Close",2}}},
        {.title="Extras",.item_count=2,.items={{"Sort",3},{"Duplicate",LUMEN_CTRL_SHIFT('K')}}}
    }};
    switcher_commands(&c);
    check_scene();
    switcher_key(&c,'S');
    switcher_key(&c,'o');
    switcher_key(&c,'z');
    switcher_key(&c,'\r');
    assert(switcher_active() && !invocations);
    switcher_key(&c,127);
    switcher_key(&c,'\r');
    assert(!switcher_active() && invocations == 1 && invoked == 3);
    switcher_commands(&c);
    switcher_key(&c,'x'); /* column name only */
    switcher_key(&c,'\t');
    switcher_refresh(&c);
    switcher_key(&c,'\r');
    assert(invocations == 2 && invoked == LUMEN_CTRL_SHIFT('K'));
    switcher_commands(&c);
    switcher_key(&c,0xf2);
    switcher_key(&c,'\r');
    assert(invocations == 3 && invoked == 2); /* skip the separator */

    switcher_commands(&c);
    test_menu.cols[0].items[0].command++;
    switcher_refresh(&c);
    assert(!switcher_active() && invocations == 3);
    switcher_commands(&c);
    glyph_window_t *b = window("Example",20,90);
    assert(c.focused == b);
    switcher_key(&c,'\r'); /* identical app-local ID, different global window */
    assert(!switcher_active() && invocations == 3);
    switcher_commands(&c);
    comp_remove_window(&c,b);
    switcher_refresh(&c);
    assert(!switcher_active() && invocations == 3 && c.focused == a);

    test_menu = (lumen_set_menu_t){.window_id=1,.col_count=1,.cols={
        {.title="Go",.item_count=3,.items={{"Back",41},{"Toggle",42},{"Go to Folder",43}}}
    }};
    switcher_commands(&c);
    switcher_key(&c,'g');
    switcher_key(&c,'o');
    switcher_key(&c,'\r');
    assert(invocations == 4 && invoked == 43);
    /* App search can scope a query to the published menu. It must not
     * send commands to a different window, or reuse a stale menu. */
    switcher_open(&c);
    switcher_key(&c,'>');
    switcher_key(&c,'g');
    switcher_key(&c,'o');
    check_scene();
    switcher_key(&c,'\r');
    assert(!switcher_active() && invocations == 5 && invoked == 43);
    switcher_open(&c);
    switcher_key(&c,'g');
    switcher_key(&c,'o');
    check_scene();
    move_to(W/2+90,80,1);
    move_to(W/2+90,80,0);
    check_scene();
    switcher_key(&c,'\r');
    assert(!switcher_active() && invocations == 6 && invoked == 43);
    switcher_open(&c);
    switcher_key(&c,'>');
    switcher_key(&c,8); /* empty scope goes back to ordinary search */
    switcher_key(&c,'>');
    switcher_key(&c,'b');
    switcher_key(&c,'\r');
    assert(!switcher_active() && invocations == 7 && invoked == 41);
    switcher_open(&c);
    switcher_key(&c,'>');
    switcher_key(&c,27);
    assert(!switcher_active() && c.focused == a && invocations == 7);
    switcher_open(&c);
    switcher_key(&c,'>');
    test_menu.cols[0].items[0].command++;
    switcher_key(&c,'\r');
    assert(!switcher_active() && invocations == 7);
    switcher_open(&c);
    switcher_key(&c,'>');
    b = window("New target",20,90);
    switcher_key(&c,'\r');
    assert(!switcher_active() && c.focused == b && invocations == 7);
    comp_remove_window(&c,b);
    test_menu.col_count = LUMEN_MENU_MAX_COLS;
    for (int i = 0; i < test_menu.col_count; ++i) {
        lumen_menu_col_t *col = &test_menu.cols[i];
        col->item_count = LUMEN_MENU_MAX_ITEMS;
        for (int j = 0; j < col->item_count; ++j)
            col->items[j] = (lumen_menu_item_t){"Action",i*100+j};
    }
    switcher_commands(&c);
    switcher_key(&c,SWITCHER_END);
    check_scene();
    switcher_key(&c,'\r');
    assert(invocations == 8 && invoked == 511);
    test_menu = (lumen_set_menu_t){0};
    comp_remove_window(&c,a);
    check_scene();
}

static void test_show_desktop(void)
{
    glyph_window_t *a = window("One",0,90);
    glyph_window_t *b = window("Two",270,90);
    glyph_window_t *d = window("Three",540,90);
    comp_minimize_window(&c,b);
    c.selecting = 1;
    assert(!comp_arrange_key(&c,'d') && c.focused == d);
    c.selecting = 0;
    assert(comp_arrange_key(&c,'d') && !c.focused && c.ndesktop == 2);
    assert(!a->visible && !b->visible && !d->visible);
    check_scene();
    assert(comp_arrange_key(&c,'d') && !c.ndesktop && c.focused == d);
    assert(a->visible && !b->visible && b->minimized && d->visible);
    check_scene();

    /* Restore one through the dock, then minimize it manually. Only
     * the other window still belongs to the desktop toggle. */
    assert(comp_arrange_key(&c,'d'));
    comp_activate_window(&c,d->gid);
    comp_minimize_window(&c,d);
    assert(!c.focused && c.ndesktop == 1);
    assert(comp_arrange_key(&c,'d') && c.focused == a);
    assert(b->minimized && d->minimized);
    assert(comp_arrange_key(&c,'d'));
    comp_remove_window(&c,a);
    assert(!c.ndesktop);
    comp_activate_window(&c,b->gid);
    assert(comp_arrange_key(&c,'d') && !c.focused);
    a = window("New",0,90);
    assert(comp_arrange_key(&c,'d') && c.focused == a);
    assert(a->visible && b->visible && d->minimized);

    b->chromeless = 1;
    b->tag = 4; /* visible dropdown behind a focused document */
    glyph_theme_set_animations(1);
    comp_activate_window(&c,d->gid);
    assert(c.motion.image.buf);
    assert(comp_arrange_key(&c,'d') && !c.motion.image.buf);
    assert(!c.focused && !b->visible && c.ndesktop == 3);
    assert(comp_arrange_key(&c,'d') && c.focused == d && b->visible);
    assert(comp_arrange_key(&c,'d'));
    comp_toggle_dropdown(&c,b);
    assert(b->visible && !b->minimized && c.ndesktop == 2);
    comp_toggle_dropdown(&c,b);
    assert(comp_arrange_key(&c,'d') && !b->visible && c.focused == d);
    b->tag = -1;
    b->chromeless = 0;
    glyph_theme_set_animations(0);
    comp_remove_window(&c,a);
    comp_remove_window(&c,b);
    comp_remove_window(&c,d);
    check_scene();
}

static void test_desks(void)
{
    glyph_window_t *a = window("Draft",16,80);
    glyph_window_t *b = window("Notes",300,80);
    assert(!c.desk && !strcmp(c.desk_names[0],"Desk 1"));
    assert(!comp_set_desk_name(&c,1,"  ") && !comp_set_desk_name(&c,1,"bad\n"));
    assert(!comp_switch_desk(&c,-1) && !comp_move_to_desk(&c,a,DESK_COUNT));
    check_scene();
    assert(comp_arrange_key(&c,'j') && c.frame == FRAME_DESKS);
    check_scene();
    comp_frame_key(&c,0xf3);
    comp_frame_key(&c,'r');
    for (const char *p = "Studio"; *p; ++p) comp_frame_key(&c,*p);
    check_scene();
    comp_frame_key(&c,'\r');
    assert(c.frame == FRAME_DESKS && !strcmp(c.desk_names[1],"Studio"));
    comp_frame_key(&c,'m');
    assert(!c.frame && c.focused == a && comp_window_desk(&c,b) == 1);
    assert(!b->visible && !b->minimized && !comp_window_at(&c,340,130));
    check_scene();

    switcher_open(&c);
    for (const char *p="Notes"; *p; ++p) switcher_key(&c,*p);
    switcher_key(&c,'\r');
    assert(c.desk==1 && c.focused==b);
    assert(comp_switch_desk(&c,0) && c.focused==a);
    check_scene();

    /* Show Desktop is independent on every desk, including for Alt+Tab. */
    assert(comp_arrange_key(&c,'d') && a->minimized && !c.focused);
    assert(comp_arrange_key(&c,'j'));
    comp_frame_key(&c,'2');
    comp_frame_key(&c,'\n');
    assert(c.desk == 1 && c.focused == b && !a->visible);
    switcher_cycle(&c,1);
    switcher_cycle(&c,0);
    assert(c.desk == 1 && c.focused == b);
    assert(comp_arrange_key(&c,'d') && b->minimized && c.ndesktop == 2);
    assert(comp_arrange_key(&c,'d') && !b->minimized && a->minimized && c.ndesktop == 1);
    check_scene();

    glyph_rect_t first = comp_desk_card(&c,0);
    assert(comp_arrange_key(&c,'j'));
    move_to(first.x+20,first.y+20,1);
    move_to(first.x+first.w+25,first.y+20,0);
    assert(c.frame == FRAME_DESKS && c.desk == 1);
    move_to(first.x+20,first.y+20,1);
    move_to(first.x+20,first.y+20,0);
    assert(!c.frame && !c.desk && !c.focused && a->minimized);
    assert(comp_arrange_key(&c,'d') && c.focused == a && !c.ndesktop);
    check_scene();

    /* Review a background document and cut the slide short. Turning off
     * motion must leave exactly the normal scene, even on a padded FB. */
    glyph_theme_set_animations(1);
    comp_activate_window(&c,b->gid);
    assert(c.desk == 1 && c.focused == b && !a->visible && b->visible);
    assert(c.desk_ease && comp_composite(&c));
    c.desk_started -= 60;
    assert(comp_has_anim(&c) && c.desk_ease < 256 && comp_composite(&c));
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c) && !c.desk_ease);
    check_scene();
    comp_remove_window(&c,a);
    comp_remove_window(&c,b);
    assert(comp_switch_desk(&c,0) && !c.desk_ease && !c.nwindows);
    check_scene();
}

static void test_quarters(void)
{
    glyph_window_t *a = window("Partner",74,100);
    glyph_window_t *b = window("Document",300,110);
    a->resizable = b->resizable = 1;
    int height = H-WORK_BOTTOM_RESERVE-TOPBAR_HEIGHT;
    for (int i = 0; i < 4; ++i) {
        assert(comp_arrange_key(&c,'4'+i));
        assert(glyph_window_resize(b,req_w,req_h));
        assert(b->x == (i%2)* (W/2));
        assert(b->x+b->surf_w == (i%2 ? W : W/2));
        assert(b->y == TOPBAR_HEIGHT+(i/2)*(height/2));
        assert(b->surf_h == height/2);
        check_scene();
    }
    int before = requests;
    assert(comp_tile_partner(&c,b) == a && comp_arrange_key(&c,'h'));
    assert(requests == before+1 && glyph_window_resize(a,req_w,req_h));
    assert(a->x == 0 && a->surf_w == b->x && a->y == b->y);
    assert(!comp_tile_partner(&c,b) && c.focused == b);
    assert(comp_arrange_key(&c,'8') && requests == before+3 && b->x == W/3);
    assert(comp_arrange_key(&c,'8') && requests == before+3);
    assert(comp_arrange_key(&c,'9') && comp_arrange_key(&c,'9') && b->x == W-W/3);
    assert(comp_move_to_desk(&c,a,1) && req_w+2 == W/2 && !a->visible);
    assert(comp_arrange_key(&c,'8') && b->x == W/2);
    assert(comp_arrange_key(&c,'0') && b->x == 300 && b->y == 110);
    assert(req_w == 240 && req_h == 160 && glyph_window_resize(b,req_w,req_h));
    comp_restore_frame(&c,b,(glyph_rect_t){-100,900,550,400});
    assert(b->x == 0 && b->y == H-WORK_BOTTOM_RESERVE-400);
    assert(req_w == 548 && req_h == 368 && glyph_window_resize(b,req_w,req_h));
    move_to(80,b->y+14,1);
    move_to(W-1,H-1,1);
    assert(c.snap == SNAP_SE);
    check_scene();
    move_to(W-1,H-1,0);
    assert(b->x == W/2 && b->y == TOPBAR_HEIGHT+height/2 && !c.drag_win);
    comp_remove_window(&c,b);
    comp_remove_window(&c,a);
    check_scene();
}

static void test_navigation(void)
{
    glyph_window_t *a = window("Same",0,90);
    glyph_window_t *b = window("Same",270,90);
    glyph_window_t *d = window("Same",540,90);
    assert(comp_arrange_key(&c,'n') && c.focused == a);
    assert(comp_arrange_key(&c,'n') && c.focused == b);
    assert(comp_arrange_key(&c,'n') && c.focused == d);
    assert(comp_arrange_key(&c,'p') && c.focused == b);
    comp_minimize_window(&c,b);
    assert(c.focused == d);
    assert(comp_arrange_key(&c,'p') && c.focused == a && b->minimized);
    switcher_windows(&c);
    switcher_key(&c,SWITCHER_HOME);
    switcher_key(&c,'\r');
    assert(c.focused == a);
    switcher_windows(&c);
    switcher_key(&c,SWITCHER_END);
    switcher_key(&c,'\r');
    assert(c.focused == b && !b->minimized);
    b->tag = 4;
    b->chromeless = 1; /* Quick Terminal retains Alt sequences and arrows */
    assert(!comp_arrange_key(&c,'n') && !comp_arrange_key(&c,'p'));
    assert(!comp_arrange_key(&c,'d') && !c.ndesktop);
    assert(!comp_arrange_key(&c,'g') && !comp_arrange_key(&c,'r'));
    assert(!comp_frame_key(&c,0xf2) && c.focused == b);
    b->tag = -1;
    b->chromeless = 0;
    check_scene();
    glyph_theme_set_animations(1);
    assert(comp_arrange_key(&c,'n') && c.focused == d && !c.full_redraw);
    assert(comp_has_anim(&c) && comp_composite(&c) && c.focus_glow);
    assert(c.last_badge.h == 3 && !c.ndirty && !c.repaint);
    c.focus_started -= 1000;
    assert(!comp_has_anim(&c) && !c.focus_glow);
    check_scene(); /* only a title strip was restored */
    assert(comp_arrange_key(&c,'p') && c.focused == b && c.focus_glow);
    glyph_theme_set_animations(0);
    assert(!comp_has_anim(&c) && !c.focus_glow);
    check_scene();
    assert(comp_arrange_key(&c,'n') && c.focused == d && !comp_has_anim(&c));
    comp_remove_window(&c,b);
    comp_remove_window(&c,d);
    comp_remove_window(&c,a);
    check_scene();
}

static void test_scaled_ui(const char *font)
{
    /* Exercise real pixel hit testing on a fractional and a high-DPI
     * surface. Not a benchmark: use the same font as the guest. */
    g_font_ui = font_load(font);
    assert(g_font_ui);
    const int modes[][3] = {{1600,900,5},{1920,1080,6},{3840,2160,12}};
    for (size_t i = 0; i < sizeof(modes)/sizeof(modes[0]); ++i) {
        int width = modes[i][0], height = modes[i][1], scale = modes[i][2];
        uint32_t *pixels = calloc(2*width*height,sizeof(*pixels));
        assert(pixels);
        comp_init(&c,pixels,pixels+width*height,width,height,width);
        c.disable_software_blur = 1;
        about_show(&c,1);
        glyph_window_t *w = c.focused;
        assert(w && w->client_w == 456*scale/4 && w->client_h == 424*scale/4);
        assert(comp_composite(&c) && !comp_composite(&c));
        assert(comp_arrange_key(&c,'g') && comp_frame_key(&c,0xf3));
        assert(c.preview.x == w->x + 4*scale && comp_composite(&c));
        assert(c.last_badge.x >= 0 && c.last_badge.x+c.last_badge.w <= width);
        assert(comp_frame_key(&c,27) && comp_composite(&c));
        int x = w->x + w->surf_w/2;
        int y = w->y + GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH + 240*scale/4;
        move_to(x,y,1); /* System information */
        move_to(x,y,0);
        assert(c.focused == w && comp_composite(&c));
        w->on_key(w,'\r'); /* Back to Welcome */
        assert(c.focused == w);
        w->on_key(w,' '); /* Find apps and windows */
        assert(!c.focused && switcher_active() && comp_composite(&c));
        x = width/2 + 210*scale/4;
        y = 120*scale/4;
        move_to(x,y,1); /* Windows button */
        move_to(x,y,0);
        switcher_key(&c,'\r');
        assert(switcher_active() && comp_composite(&c)); /* empty gallery */
        switcher_key(&c,27);
        switcher_confirm(&c,SESSION_SIGN_OUT);
        assert(comp_composite(&c));
        x = width/2 - 95*scale/4;
        y = height/2 + 67*scale/4;
        move_to(x,y,1);
        move_to(x,y,0);
        assert(!switcher_active() && !c.confirmed);
        free(pixels);
    }
}

static double milliseconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

/* Start at the retained surface, after any client/server transfer. Time
 * the damage notification, production painter and XRGB presentation. An
 * occluded update can legitimately have no present, so count updates. */
enum { BENCH_N = 100 };

static void bench_updates(const char *name, glyph_window_t *w, glyph_rect_t change, int whole)
{
    double start = milliseconds();
    int frames = 0;
    for (int i = 0; i < BENCH_N; ++i) {
        draw_fill_rect(&w->surface,change.x,change.y,change.w,change.h,
                       i & 1 ? 0xf7edff : glyph_glass(0x345067,GLYPH_GLASS_BODY));
        if (whole) glyph_window_mark_all_dirty(w);
        else glyph_window_mark_dirty_rect(w,change);
        frames += comp_composite(&c);
        assert(!w->has_dirty);
    }
    printf("%s: %.6f ms/update (%d presents)\n",name,(milliseconds()-start)/BENCH_N,frames);
}

static void benchmark(void)
{
    enum { WIDTH = 1280, HEIGHT = 800, N = BENCH_N };
    uint32_t *pixels = calloc(2 * WIDTH * HEIGHT, sizeof(*pixels));
    assert(pixels);
    comp_init(&c, pixels, pixels+WIDTH*HEIGHT, WIDTH, HEIGHT, WIDTH);
    glyph_window_t *w = glyph_window_create("Files", 640, 480);
    assert(w);
    w->x = 310;
    w->y = 115;
    w->frosted = 0;
    w->on_render = fill_window;
    fill = 0x345067;
    assert(comp_add_window(&c,w));
    comp_composite(&c);
    int frames = 0;
    for (int i = 0; i < 100000; ++i) frames += comp_composite(&c);
    assert(!frames);
    printf("idle: %d paints in 100000 calls\n",frames);
    for (int pass = 0; pass < 3; ++pass) {
        glyph_theme_set_animations(1);
        double start = milliseconds();
        frames = 0;
        for (int i = 0; i < N; ++i) {
            comp_start_open_anim(w);
            w->anim_t0_ms -= (i%9)*16;
            c.full_redraw = 1;
            frames += comp_composite(&c);
        }
        assert(frames == N);
        printf("opening: %.3f ms/frame  ", (milliseconds()-start)/frames);
        glyph_theme_set_animations(0);
        assert(!comp_has_anim(&c));
        move_to(w->x+120, w->y+14, 0);
        move_to(w->x+120, w->y+14, 1);
        start = milliseconds();
        frames = 0;
        for (int i = 0; i < N; ++i) {
            move_to(410+2*i, 130+i/2, 1);
            frames += comp_composite(&c);
        }
        assert(c.dragging && frames == N);
        printf("drag: %.3f ms/frame\n", (milliseconds()-start)/frames);
        move_to(608,179,0);
        comp_composite(&c);
    }
    comp_remove_window(&c,w);

    for (int pass = 0; pass < 3; ++pass) {
        glyph_window_t *a = glyph_window_create("Editor",640,480);
        glyph_window_t *b = glyph_window_create("Files",640,480);
        assert(a && b);
        a->x = 150;
        a->y = 92;
        b->x = 340;
        b->y = 132;
        a->glass_pixels = 1;
        b->frosted = 0;
        draw_fill_rect(&a->surface,0,0,a->surf_w,a->surf_h,glyph_glass(0x345067,GLYPH_GLASS_BODY));
        draw_fill_rect(&b->surface,0,0,b->surf_w,b->surf_h,0x234567);
        assert(comp_add_window(&c,a) && comp_composite(&c));
        glyph_rect_t caret = {360,224,12,20};
        bench_updates("typing",a,caret,0);
        bench_updates("whole notification",a,caret,1);
        double start = milliseconds();
        for (int i = 0; i < N; ++i) {
            glyph_rect_t text = {20,53,12,20}, footer = {470,380,75,18};
            draw_fill_rect(&a->surface,text.x,text.y,text.w,text.h,i & 1 ? 0xeeddcc : 0x345067);
            draw_fill_rect(&a->surface,footer.x,footer.y,footer.w,footer.h,i & 1 ? 0x112233 : 0x887766);
            glyph_window_mark_dirty_rect(a,text);
            glyph_window_mark_dirty_rect(a,footer);
            assert(comp_composite(&c));
        }
        printf("text+footer: %.6f ms/update\n",(milliseconds()-start)/N);
        assert(comp_add_window(&c,b) && comp_composite(&c));
        bench_updates("covered",a,caret,0);
        b->frosted = b->glass_pixels = 1;
        draw_fill_rect(&b->surface,0,0,b->surf_w,b->surf_h,glyph_glass(0x234567,GLYPH_GLASS_BODY));
        c.full_redraw = 1;
        assert(comp_composite(&c));
        bench_updates("under glass",a,caret,0);
        start = milliseconds();
        for (int i = 0; i < N; ++i) {
            comp_raise_window(&c,i & 1 ? b : a);
            assert(comp_composite(&c));
        }
        printf("stacking: %.6f ms/update\n",(milliseconds()-start)/N);
        /* Animate the foreground over a larger, unchanged glass pane.
         * Sample the same ten positions in each simulated transition. */
        glyph_theme_set_animations(1);
        comp_minimize_window(&c,b);
        assert(comp_composite(&c));
        start = milliseconds();
        for (int i = 0; i < N; ++i) {
            c.motion.started = (uint64_t)milliseconds() - (i%10)*16;
            assert(comp_has_anim(&c) && comp_composite(&c));
        }
        printf("minimize over glass: %.6f ms/frame\n",(milliseconds()-start)/N);
        glyph_theme_set_animations(0);
        assert(!comp_has_anim(&c));
        comp_activate_window(&c,b->gid);
        assert(comp_composite(&c));
        /* A full-width shell panel with a dropdown over the document.
         * Unused margins are holes; the wire notification covers it all. */
        glyph_window_t *panel = glyph_window_create("",WIDTH-22,148);
        assert(panel);
        panel->x = BAR_MARGIN_SIDE;
        panel->y = BAR_MARGIN_TOP;
        panel->chromeless = panel->always_on_top = panel->glass_pixels = 1;
        panel->blit_src = panel->surface.buf;
        draw_fill_rect(&panel->surface,0,0,panel->surf_w,panel->surf_h,C_PANEL_CLEAR);
        uint32_t bar = glyph_glass(THEME_SURFACE,GLYPH_GLASS_TITLE);
        draw_fill_rect(&panel->surface,0,0,panel->surf_w,BAR_H,bar);
        draw_fill_rect(&panel->surface,180,BAR_H,240,panel->surf_h-BAR_H,bar);
        assert(comp_add_window(&c,panel) && comp_composite(&c));
        bench_updates("panel",panel,(glyph_rect_t){202,112,186,26},1);
        comp_remove_window(&c,panel);

        glyph_window_t *quick = glyph_window_create("",998,328);
        assert(quick);
        quick->x = 140;
        quick->y = 42;
        quick->chromeless = quick->glass_pixels = 1;
        quick->on_key = receive_key;
        quick->tag = 5;
        draw_fill_rect(&quick->surface,0,0,quick->surf_w,quick->surf_h,
                       glyph_glass(THEME_SURFACE,GLYPH_GLASS_BODY));
        assert(comp_add_window(&c,quick) && comp_composite(&c));
        bench_updates("terminal row",quick,(glyph_rect_t){0,265,quick->surf_w,20},0);
        quick->tag = -1;
        comp_remove_window(&c,quick);
        assert(comp_composite(&c));

        start = milliseconds();
        for (int i = 0; i < N; ++i) {
            glyph_window_t *run = glyph_window_create("Run",384,144);
            assert(run);
            run->x = 440;
            run->y = 260;
            run->glass_pixels = 1;
            draw_fill_rect(&run->surface,0,0,run->surf_w,run->surf_h,bar);
            assert(comp_add_window(&c,run) && comp_composite(&c));
            comp_remove_window(&c,run);
            assert(comp_composite(&c));
        }
        printf("popup open+close: %.6f ms/pair\n",(milliseconds()-start)/N);
        comp_remove_window(&c,b);
        comp_remove_window(&c,a);
    }
    free(pixels);
}

static void test_launch_history(void)
{
    glyph_launch_t *child = glyph_launch_begin(&c.launches,"editor","/apps/editor/editor");
    assert(child);
    uint64_t attempt = child->attempt;
    glyph_launch_started(&c.launches,attempt,23,0);
    error_viewer_app(&c,glyph_launch_waited(&c.launches,attempt,23,0));
    assert(!c.nwindows && !c.launches.count && !error_sounds);
    for (int i = 1; i <= 2; ++i) {
        child = glyph_launch_begin(&c.launches,"editor","/apps/editor/editor");
        assert(child);
        attempt = child->attempt;
        glyph_launch_started(&c.launches,attempt,23,0);
        error_viewer_app(&c,glyph_launch_waited(&c.launches,attempt,23,7<<8));
        error_viewer_app(&c,glyph_launch_waited(&c.launches,attempt,23,7<<8));
        assert(c.nwindows == 1 && c.launches.count == (unsigned)i && error_sounds == i);
        check_scene();
        c.focused->on_key(c.focused,27);
        assert(!c.nwindows && c.launches.count == (unsigned)i);
    }
    error_viewer_report(&c,"Vigil","fixture: service failed");
    c.focused->on_key(c.focused,12);
    assert(c.nwindows == 1 && !c.launches.count);
    check_scene();
    c.focused->on_key(c.focused,27);
    assert(!c.nwindows);

    unsigned last = c.next_gid;
    c.next_gid = UINT32_MAX;
    glyph_window_t *overflow = glyph_window_create("Full",200,100);
    assert(overflow && !comp_add_window(&c,overflow) && !c.nwindows);
    glyph_window_destroy(overflow);
    c.next_gid = last;
}

static void test_desktop_pins(void)
{
    char home[]="/tmp/lumen-pins.XXXXXX", path[128];
    char *saved = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    assert(mkdtemp(home) && !setenv("HOME",home,1));
    switcher_open(&c);
    switcher_key(&c,'f');
    switcher_key(&c,16);
    assert(c.npins==1 && !strcmp(c.pins[0].id,"filemanager"));
    switcher_key(&c,27);
    free(c.pins[0].image.buf);
    c.npins=0;
    comp_load_pins(&c);
    assert(c.npins==1 && !strcmp(c.pins[0].id,"filemanager"));
    check_scene();
    move_to(70,80,0);
    assert(comp_cursor_shape(&c)==GLYPH_CURSOR_HAND);
    move_to(70,80,1);
    move_to(400,240,0);
    assert(!launches && !c.selecting);
    move_to(70,80,1);
    move_to(70,80,0);
    assert(launches==1);
    launches=0;
    unsetenv("HOME");
    assert(!comp_toggle_pin(&c,"filemanager") && c.npins==1);
    setenv("HOME",home,1);
    assert(comp_toggle_pin(&c,"filemanager") && !c.npins);
    comp_load_pins(&c);
    assert(!c.npins);
    check_scene();
    snprintf(path,sizeof(path),"%s/.config/aegis/desktop-pins",home);
    assert(!unlink(path));
    snprintf(path,sizeof(path),"%s/.config/aegis",home);
    assert(!rmdir(path));
    snprintf(path,sizeof(path),"%s/.config",home);
    assert(!rmdir(path) && !rmdir(home));
    if (saved) { setenv("HOME",saved,1); free(saved); } else unsetenv("HOME");
}

int main(int argc, char **argv)
{
    glyph_theme_set_animations(0);
    glyph_theme_set_pointer_speed(100);
#ifdef LUMEN_DISPLAY_TEST
    extern void test_display(void);
    test_display();
#endif
    memset(fb, 0xcc, sizeof(fb));
    comp_init(&c, fb, back, W, H, PITCH);
    /* A one-row source tests edge clamping on both sides of the crop. */
    c.wallpaper = (wallpaper_t){ calloc(3, sizeof(uint32_t)), 3, 1 };
    c.wallpaper.pixels[1] = 0x55aacc;
    comp_fit_wallpaper(&c);
    assert(c.wallpaper.w == W && c.wallpaper.h == H);
    assert(c.wallpaper.pixels[H / 2 * W + W / 2] == 0x55aacc);
    check_scene();
    test_desktop_pins();
    test_greeter_handoff();
    test_screenshot_preview();
    free(c.wallpaper.pixels);
    c.wallpaper = (wallpaper_t){0};
    c.full_redraw = 1; /* adding a window no longer invalidates unrelated paper */
    check_scene();
    test_initial_placement();
    test_adaptive();
    test_paint();
    test_materials();
    test_content_damage();
    test_snapshot_bands();
    test_chromeless_damage();
    test_stack();
    test_quit_confirmation();
    /* These tests already set the animation age explicitly. Freeze the
     * clock across each full/partial comparison so a slow rasterizer
     * cannot move us to a different frame. Benchmarks use real time. */
    test_scene_time_ms = 10000;
    test_animation_damage();
    test_snap();
    test_window_motion();
    test_motion_damage();
    test_scene_time_ms = 0;
    test_arrangement();
    test_cursors();
    test_keyboard_frame();
    test_command_palette();
    test_show_desktop();
    test_desks();
    test_quarters();
    test_navigation();
    about_show(&c, 1);
    about_show(&c, 0);
    assert(c.nwindows == 1);
    c.focused->on_key(c.focused, 27);
    assert(!c.nwindows && !c.focused);
    test_launch_history();
    int prior_errors=error_sounds;
    extern void test_work(compositor_t *,glyph_window_t *);
    glyph_window_t *project=window("Project",24,90);
    test_work(&c,project);
    comp_remove_window(&c,project);
    check_scene();
    assert(error_sounds==prior_errors+2); /* missing pane folders and failed project save */
    for (enum session_action action = SESSION_SIGN_OUT; action <= SESSION_POWER_OFF; ++action) {
        switcher_confirm(&c,action);
        assert(switcher_active());
        check_scene();
        switcher_key(&c,'\r'); /* default to Cancel */
        assert(!c.confirmed && !switcher_active());
        switcher_confirm(&c,action);
        switcher_key(&c,'\t');
        switcher_key(&c,27);
        assert(!c.confirmed && !switcher_active());
        switcher_confirm(&c,action);
        switcher_key(&c,0xf3);
        switcher_confirm(&c,SESSION_SIGN_OUT); /* don't swap a pending action */
        switcher_key(&c,'\r');
        assert(c.confirmed == action && !switcher_active());
        switcher_confirm(&c,action);
        assert(!switcher_active());
        c.confirmed = SESSION_NONE;
    }
    int bench = argc == 2 && argv[1][0];
    test_scaled_ui(bench ? argv[1] : "assets/LoricaSans-Regular.ttf");
    puts("desktop: PASS");
    if (bench) benchmark();
}
