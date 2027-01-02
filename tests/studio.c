/* Standalone host test, linked with actual scene snapshot and preview code.
 * From lumen, with g=../glyph/lib/glyph; use -Wl,-dead_strip on macOS.
 * cc -O1 -g -ffunction-sections -fdata-sections -Wl,--gc-sections \
 *    -Isrc -I"$g" -I"$g/../citadel" tests/studio.c src/scene.c \
 *    "$g"/{controls,draw,font,layout,theme,window,image_load,glyph_cursor}.c \
 *    -lm -o "$TMPDIR/studio" && "$TMPDIR/studio" assets/LoricaSans-Regular.ttf
 */
#include "../src/screenshot.c"
#include <assert.h>
#include <image_load.h>
#include <font.h>

enum { W = 1280, H = 800, PITCH = 1287 };
static uint32_t back[H * PITCH];
static compositor_t comp;
static int saves, reveals, sounds;
static char saved[256];

int switcher_active(void) { return 0; }
int comp_ui_width(compositor_t *c) { return c->back.w; }
void comp_play_sound(const char *s) { assert(!strcmp(s,"screenshot")); ++sounds; }
void error_viewer_report(compositor_t *c, const char *name, const char *why)
{ (void)c; (void)name; (void)why; assert(0); }
void studio_saved(compositor_t *c, const char *path)
{
    assert(!studio_active() && c->shot_thumb.buf && !access(path,R_OK));
    strcpy(saved,path);
    ++saves;
}
void studio_reveal(compositor_t *c, const char *path)
{
    assert(c == &comp && !strcmp(path,saved));
    ++reveals;
}

static void key(unsigned char k)
{
    studio_key(&comp,k);
    if (studio_active()) studio_draw(&comp);
}

static void pointer(int x, int y, int held)
{
    int press = held && !comp.prev_buttons;
    comp.prev_buttons = held;
    comp.cursor_x = x; comp.cursor_y = y;
    studio_mouse(&comp,press,0,1);
    if (studio_active()) studio_draw(&comp);
}

static void click(int id)
{
    for (int i = 0; i < view.ui.count; ++i) {
        if (view.ui.order[i].id != id) continue;
        glyph_rect_t r = view.ui.order[i].pixels;
        pointer(r.x+r.w/2,r.y+r.h/2,1);
        pointer(r.x+r.w/2,r.y+r.h/2,0);
        return;
    }
    assert(0);
}

static uint32_t pixel(int x, int y)
{
    return ((x&255)<<16)|((y&255)<<8)|((x+y)&255);
}

static void start(int width, int height)
{
    comp.back = (surface_t){back,width,height,PITCH};
    comp.fb = comp.back;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            back[y*PITCH+x] = pixel(x,y);
    comp.shown_cursor = glyph_cursor_bounds(GLYPH_CURSOR_ARROW,90,80);
    comp.shown_image = glyph_cursor_image(GLYPH_CURSOR_ARROW);
    comp.shot_flash = 0;
    screenshot_take(&comp);
    assert(studio_active());
    studio_draw(&comp);
}

static void check_layout(void)
{
    assert(view.panel.x >= 0 && view.panel.x+view.panel.w <= comp.back.w);
    assert(view.panel.y >= 0 && view.panel.y+view.panel.h <= comp.back.h);
    for (int i = 0; i < view.ui.count; ++i) {
        glyph_rect_t r = view.ui.order[i].pixels;
        assert(inside(view.panel,r.x,r.y));
        assert(inside(view.panel,r.x+r.w-1,r.y+r.h-1));
        assert(glyph_ui_hit(&view.ui,r.x+r.w/2,r.y+r.h/2) == view.ui.order[i].id);
    }
}

static void check_capture(void)
{
    glyph_pixbuf_t image;
    start(W,H);
    check_layout();
    key('\t'); check_layout(); key('\t');
    click(REGION);
    pointer(209,133,1); pointer(64,55,1); pointer(64,55,0);
    assert(view.crop.w == 146 && view.crop.h == 79);
    key('m');
    pointer(67,60,1); pointer(79,73,0);
    pointer(100,95,1); pointer(120,104,0);
    key('u'); key('p');
    click(COPY);
    assert(saves == 1 && sounds == 1 && !reveals && nclips == 1);
    assert(comp.clipboard.kind == LUMEN_CLIP_FILE && !strcmp(comp.clipboard.data,saved));
    assert(!glyph_pixbuf_load_file(saved,&image) && image.w == 146 && image.h == 79);
    assert(image.px[0] == pixel(64,55) && image.px[146*79-1] == pixel(209,133));
    assert(image.px[10*146+7] != pixel(71,65));       /* retained highlight */
    assert(image.px[44*146+42] == pixel(106,99));      /* undone highlight */
    assert(image.px[28*146+28] != pixel(92,83));       /* captured pointer */
    assert(comp.shot_thumb.w == 146 && comp.shot_thumb.h == 79);
    assert(!memcmp(comp.shot_thumb.buf,image.px,146*79*4));
    glyph_pixbuf_free(&image);
    char first[256]; strcpy(first,saved);
    start(800,400);
    check_layout();
    click(POINTER); click(POINTER); key('\r');
    assert(saves == 2 && !strcmp(first,comp.clipboard.data) && strcmp(first,saved));
    assert(!glyph_pixbuf_load_file(saved,&image) && image.w == 800 && image.h == 400);
    /* No picker, previous thumbnail, cursor or padding pixels. */
    for (int y = 0; y < 400; ++y)
        for (int x = 0; x < 800; ++x)
            assert(image.px[y*800+x] == pixel(x,y));
    glyph_pixbuf_free(&image);
    char second[256]; strcpy(second,saved);
    start(640,480); check_layout();
    key('w'); assert(view.mode == FULL && view.message);
    uint32_t src[100*64];
    for (int i = 0; i < 100*64; ++i) src[i] = 0x224488;
    glyph_window_t win = {.visible=1,.presented=1,.x=70,.y=88,.surf_w=100,.surf_h=64,
                          .surface={src,100,64,100}};
    comp.windows[0] = &win; comp.nwindows = 1;
    click(WINDOW);
    comp.windows[0] = NULL; comp.nwindows = 0;
    memset(src,0,sizeof(src));
    key('o');
    assert(reveals == 1 && saves == 3 && sounds == 3);
    assert(!glyph_pixbuf_load_file(saved,&image) && image.w == 100 && image.h == 64);
    for (int i = 0; i < 100*64; ++i) assert(image.px[i] == 0x224488);
    glyph_pixbuf_free(&image);
    assert(!unlink(first) && !unlink(second) && !unlink(saved));
    start(640,480);
    unsetenv("HOME");
    key('c');
    assert(saves == 3 && sounds == 3 && studio_active() && view.message);
    key(27);
    assert(!studio_active());
}

static void check_clips(void)
{
    assert(nclips == 3 && clips[0].w && clips[0].h && !strcmp(kind(&clips[0]),"Image"));
    studio_reset(&comp);
    comp.clipboard = (lumen_clip_t){.kind=LUMEN_CLIP_TEXT,.data="Amber Sea"};
    studio_clip(&comp); studio_clip(&comp);
    assert(nclips == 1);
    studio_history(&comp); studio_draw(&comp); check_layout();
    key(16); key(27);
    for (int i = 0; i < 50; ++i) {
        snprintf(comp.clipboard.data,sizeof(comp.clipboard.data),"test %d",i);
        studio_clip(&comp);
    }
    assert(nclips == MAX_CLIPS);
    studio_history(&comp);
    key('s'); key('E'); key('a');
    assert(view.count == 1 && clips[view.match[0]].pinned);
    key(4); assert(view.count == 1);
    key('\r');
    assert(!strcmp(comp.clipboard.data,"Amber Sea"));
    comp.clipboard = (lumen_clip_t){.kind=LUMEN_CLIP_CUT,.data="/temporary.png"};
    studio_clip(&comp);
    studio_history(&comp);
    key('i'); key('m');
    assert(view.count == 1);
    click(USE);
    assert(comp.clipboard.kind == LUMEN_CLIP_FILE && !strcmp(comp.clipboard.data,"/temporary.png"));
    studio_history(&comp);
    key('q'); assert(!view.count); key(21);
    key(0xf1); assert(view.selected == view.count-1 && view.first > 0);
    click(CLEAR); assert(nclips == 1 && clips[0].pinned);
    click(PIN); click(FORGET);
    assert(nclips == 0);
    studio_reset(&comp);
    assert(!view.mode && !comp.clipboard.data[0] && !comp.shot_thumb.buf);
}

int main(int argc, char **argv)
{
    char home[] = "/tmp/lumen-studio-XXXXXX";
    if (argc > 1) { g_font_ui = font_load(argv[1]); assert(g_font_ui); }
    assert(mkdtemp(home) && !chdir(home));
    for (int light = 0; light < 2; ++light) {
        glyph_theme_set_light(light);
        saves = sounds = reveals = 0;
        assert(!setenv("HOME",home,1));
        check_capture();
        check_clips();
    }
    assert(!rmdir("Pictures/screenshots") && !rmdir("Pictures"));
    assert(!chdir("/") && !rmdir(home));
    puts("studio: PASS (native PNG, region, isolated window, annotation, pointer, history and pins)");
}
