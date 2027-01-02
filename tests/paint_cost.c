/* Same host driver for Lumen 1.3.1, Afterglow and current source. Measure
 * the work between a client's present and a RAM-backed display, not event
 * delivery, application layout, or the physical video bus. No OS devices. */
#include "compositor.h"
#include "lumen_server.h"
#include <font.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef SNAPSHOT
#include "client_damage.h"
#endif
#ifndef LEGACY
#include "switcher.h"
#include "studio.h"
#include <icons.h>
#include <material.h>
/* The RAM benchmark has no Studio or volume overlays. Fail if a case
 * unexpectedly tries to render or interact with one. */
int studio_active(void) { return 0; }
void studio_draw(compositor_t *c) { (void)c; abort(); }
void studio_mouse(compositor_t *c, int p, int s, int m)
{ (void)c; (void)p; (void)s; (void)m; abort(); }
void comp_levels_draw(compositor_t *c) { (void)c; abort(); }
int switcher_active(void) { return 0; }
void comp_invoke(compositor_t *c, const char *id) { (void)c; (void)id; }
void switcher_cancel_quit(compositor_t *c) { (void)c; }
void switcher_draw(compositor_t *c) { (void)c; }
void switcher_open(compositor_t *c) { (void)c; abort(); }
void switcher_mouse(compositor_t *c, int p, int s, int m)
{ (void)c; (void)p; (void)s; (void)m; abort(); }
int lumen_window_dirty_document(glyph_window_t *w) { (void)w; return 0; }
/* Use the normal generic title icon; no host access to guest artwork. */
const char *glyph_window_icon_id(const char *title) { (void)title; return NULL; }
void glyph_icon_draw(surface_t *s,const char *id,const char *name,int x,int y,int size)
{ (void)s; (void)id; (void)name; (void)x; (void)y; (void)size; abort(); }
#endif
int screenshot_active(void) { return 0; }
void screenshot_draw_overlay(compositor_t *c) { (void)c; }
void lumen_proxy_notify_focus(glyph_window_t *w,int active) { (void)w; (void)active; }
void lumen_proxy_request_resize(glyph_window_t *w,int width,int height)
{ (void)w; (void)width; (void)height; abort(); }
void lumen_proxy_send_drag_leave(glyph_window_t *w) { (void)w; abort(); }
void lumen_proxy_send_drag_over(glyph_window_t *w,int x,int y,uint8_t op)
{ (void)w; (void)x; (void)y; (void)op; abort(); }
void lumen_proxy_send_drop(glyph_window_t *w,int x,int y,uint8_t op,const char *p)
{ (void)w; (void)x; (void)y; (void)op; (void)p; abort(); }

enum { WIDTH = 1280, HEIGHT = 800, N = 100 };
static compositor_t scene;
static uint32_t fb[WIDTH*HEIGHT], back[WIDTH*HEIGHT], desktop[WIDTH*HEIGHT];
static uint32_t app[640*460];

#ifndef SNAPSHOT
/* The 1.3.1 and Afterglow proxy_on_render callback is a full client copy. */
static void receive(glyph_window_t *w)
{
    int ox = GLYPH_BORDER_WIDTH, oy = ox+GLYPH_TITLEBAR_HEIGHT;
    const uint32_t *shared = w->priv;
    for (int i=0; i<w->client_h; ++i)
        memcpy(w->surface.buf+(oy+i)*w->surface.pitch+ox, shared+i*w->client_w, w->client_w*4);
}
#endif

static void submit(glyph_window_t *w)
{
    memcpy(w->priv,app,w->client_w*w->client_h*4);
#ifdef SNAPSHOT
#ifdef LUMEN_DAMAGE_BANDS
    glyph_rect_t r = comp_snapshot(&scene,w,w->priv);
#else
    glyph_rect_t r = client_snapshot(w,w->priv);
#endif
    assert(!glyph_rect_empty(r));
    glyph_window_mark_dirty_rect(w,r);
#else
    glyph_window_mark_all_dirty(w);
#endif
}

static glyph_window_t *open_window(const char *title,int width,int height,int x,int y)
{
    glyph_window_t *w = glyph_window_create(title,width,height);
    assert(w);
    w->x = x; w->y = y;
    w->priv = malloc(width*height*4);
    assert(w->priv);
#ifndef SNAPSHOT
    w->on_render = receive;
#endif
#ifndef LEGACY
    w->glass_pixels = 1;
#endif
    for (int i=0; i<height; ++i) {
        uint32_t color = 0x172437;
        if (i < 68 || i >= height-36) {
#ifdef LEGACY
            color = C_TERM_BG;
#else
            color = glyph_glass(color,GLYPH_GLASS_BODY);
#endif
        }
        for (int j=0; j<width; ++j) app[i*width+j] = color;
    }
    submit(w);
    comp_add_window(&scene,w);
    assert(comp_composite(&scene));
    return w;
}

static double us(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return now.tv_sec*1e6 + now.tv_nsec/1000.;
}

enum work { TYPE, DENSE, DRAG, STACK, REBUILD };
static void batch(glyph_window_t *w, enum work work)
{
    int x = w->x, y = w->y, width = w->client_w;
    const char *names[] = {"text-and-footer","dense","drag","overlap","rebuild-stack"};
    if (work == DRAG) {
        scene.cursor_x = x+224;
        scene.cursor_y = y+14;
        comp_handle_mouse(&scene,1,0,0,0);
        comp_composite(&scene);
    }
    double total = 0;
    for (int i=0; i<N+10; ++i) {
        uint32_t ink = (i&1) ? 0xd5f2ff : 0x537e96;
        /* Generate the application change outside the timer. */
        if (work == DENSE) {
            for (int j=0; j<width*w->client_h; ++j) app[j] = ink;
        } else if (work == TYPE || work == STACK) {
            for (int j=0; j<16; ++j)
                for (int k=0; k<10; ++k)
                    app[(100+j)*width+48+k] = ink;
            app[(w->client_h-19)*width+width-70] = ink;
        }
        double start = us();
        if (work == DRAG) comp_handle_mouse(&scene,1,i&1 ? -16 : 16,0,0);
        else if (work == REBUILD) scene.full_redraw = 1;
        else submit(w);
        int painted = comp_composite(&scene);
        double elapsed = us()-start;
        assert(painted);
        if (i>=10) total += elapsed;
        if (work == TYPE || work == DENSE || work == STACK) {
            int index = (w->y+GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH+100)*WIDTH+
                        w->x+GLYPH_BORDER_WIDTH+48;
            assert(fb[index]==ink);
        }
    }
    if (work == DRAG) {
        assert(scene.dragging && w->x==x && w->y==y);
        comp_handle_mouse(&scene,0,0,0,0);
        comp_composite(&scene);
    }
    printf("%s %.3f us/frame\n",names[work],total/N);
}

int main(int argc, char **argv)
{
    assert(argc==2);
    g_font_ui = font_load(argv[1]);
    assert(g_font_ui);
    glyph_theme_set_light(0);
    glyph_theme_set_animations(0);
    glyph_theme_set_wallpaper(0);
    comp_init(&scene,fb,back,WIDTH,HEIGHT,WIDTH);
    for (unsigned i=0; i<WIDTH*HEIGHT; ++i) desktop[i] = (i*1039u)&0xffffff;
    scene.wallpaper = (wallpaper_t){desktop,WIDTH,HEIGHT};
    glyph_window_t *editor = open_window("Text Editor",640,460,319,123);
    batch(editor,TYPE);
    batch(editor,DRAG);
    batch(editor,DENSE);
    glyph_window_t *top = open_window("Calculator",400,400,400,90);
    batch(top,STACK);
    batch(top,REBUILD);
    free(top->priv);
    comp_remove_window(&scene,top);
    free(editor->priv);
    comp_remove_window(&scene,editor);
}
