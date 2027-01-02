/* One painter for full frames, damage, opening windows and interactive drags.
 * Only opted-in clients encode backdrop coverage. Back and fb are XRGB. */
#include "compositor.h"
#include "client_damage.h"
#include "lumen_server.h"
#include "switcher.h"
#include "studio.h"
#include <controls.h>
#include <font.h>
#include <icons.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

enum { SHADOW = 24, OFFSET = 6, OPEN_MS = 145, FOCUS_MS = 180, LIFT = 9, BUTTON = 30 };
static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }

static glyph_rect_t intersect(glyph_rect_t a, glyph_rect_t b)
{
    int x = max(a.x,b.x), y = max(a.y,b.y);
    return (glyph_rect_t){x,y,min(a.x+a.w,b.x+b.w)-x,min(a.y+a.h,b.y+b.h)-y};
}

static glyph_rect_t screen(compositor_t *c)
{
    return (glyph_rect_t){0,0,c->back.w,c->back.h};
}

static void add_dirty(compositor_t *c, glyph_rect_t r, int from);

/* Weight of b is in [0,256]. */
static inline uint32_t mix(uint32_t a, uint32_t b, unsigned t)
{
    unsigned u = 256 - t;
    uint32_t rb = (a & 0xff00ff) * u + (b & 0xff00ff) * t;
    uint32_t g = (a & 0xff00) * u + (b & 0xff00) * t;
    return ((rb >> 8) & 0xff00ff) | ((g >> 8) & 0xff00);
}

#ifdef __SSE2__
/* Four XRGB pixels. (a<<8) + (b-a)*t fits an unsigned word, even
 * when the intermediate difference wraps. Match mix's truncation. */
static inline __m128i mix4(__m128i a, __m128i b, int weight)
{
    __m128i zero = _mm_setzero_si128(), t = _mm_set1_epi16(weight);
    __m128i lo = _mm_unpacklo_epi8(a,zero), hi = _mm_unpackhi_epi8(a,zero);
    __m128i dl = _mm_sub_epi16(_mm_unpacklo_epi8(b,zero),lo);
    __m128i dh = _mm_sub_epi16(_mm_unpackhi_epi8(b,zero),hi);
    lo = _mm_add_epi16(_mm_slli_epi16(lo,8),_mm_mullo_epi16(dl,t));
    hi = _mm_add_epi16(_mm_slli_epi16(hi,8),_mm_mullo_epi16(dh,t));
    return _mm_and_si128(_mm_packus_epi16(_mm_srli_epi16(lo,8),_mm_srli_epi16(hi,8)),
                         _mm_set1_epi32(0xffffff));
}
#endif

/* Scale to cover, cropping the excess equally on opposite sides. Resample
 * once at login, not on every mouse movement. Pixel centres are 16.16. */
void comp_fit_wallpaper(compositor_t *c)
{
    wallpaper_t *p = &c->wallpaper;
    int w = c->back.w, h = c->back.h, sw = p->w, sh = p->h;
    if (!p->pixels || (w == sw && h == sh)) return;
    uint32_t *fit = malloc((size_t)w * h * sizeof(*fit));
    if (!fit) {
        free(p->pixels);
        *p = (wallpaper_t){0}; /* fall back to the theme gradient */
        return;
    }
    surface_t target = { fit, w, h, w };
    draw_cover(&target, p->pixels, sw, sh);
    free(p->pixels);
    *p = (wallpaper_t){ fit, w, h };
}

static void background(compositor_t *c, glyph_rect_t r)
{
    surface_t *s = &c->back;
    int preset = glyph_theme_wallpaper();
    int picture = c->wallpaper.pixels && glyph_theme_wallpaper_path(preset,glyph_theme_light());
    uint32_t top, bottom;
    glyph_theme_gradient(preset,glyph_theme_light(),&top,&bottom);
    for (int y = r.y; y < r.y + r.h; ++y) {
        uint32_t *row = s->buf + y * s->pitch + r.x;
        if (picture) {
            memcpy(row, c->wallpaper.pixels + y * s->w + r.x, r.w * sizeof(*row));
        } else {
            uint32_t col = mix(top, bottom, y * 256 / max(1, s->h - 1));
            for (int x = 0; x < r.w; ++x) row[x] = col;
        }
    }
    for (int i=0; i<c->npins; ++i) {
        const desktop_pin_t *p = &c->pins[i];
        int left = max(r.x,p->x), right = min(r.x+r.w,p->x+p->image.w);
        if (left>=right) continue;
        for (int y=max(r.y,p->y); y<min(r.y+r.h,p->y+p->image.h); ++y) {
            const uint32_t *row = p->image.buf + (y-p->y)*p->image.pitch;
            for (int x=left; x<right; ++x)
                if (row[x-p->x]!=C_PANEL_CLEAR) s->buf[y*s->pitch+x]=row[x-p->x];
        }
    }
}

static unsigned long long now_ms(void)
{
#ifdef LUMEN_DISPLAY_TEST
    extern uint64_t test_scene_time_ms;
    if (test_scene_time_ms) return test_scene_time_ms;
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000;
}

void comp_start_open_anim(glyph_window_t *w)
{
    if (!w || w->chromeless || !glyph_theme_animations()) return;
    w->anim = 1;
    w->anim_t0_ms = now_ms();
}

/* Remaining weight, with zero velocity at both ends. Use real time so
 * slow frames skip ahead instead of extending a transition indefinitely. */
static int remaining(uint64_t elapsed, int duration)
{
    if (elapsed >= (unsigned)duration) return 0;
    int t = 256 - (int)elapsed * 256 / duration;
    return (t*t*(768-2*t) + 32768) >> 16;
}

static void damage_motion(compositor_t *c)
{
    window_motion_t *m = &c->motion;
    glyph_rect_t r = m->frame;
    add_dirty(c,(glyph_rect_t){r.x-SHADOW,r.y-SHADOW,r.w+2*SHADOW,
                               r.h+2*SHADOW+OFFSET},m->slot);
}

void comp_finish_motion(compositor_t *c)
{
    window_motion_t *m = &c->motion;
    if (!m->image.buf) return;
    damage_motion(c);
    if (m->kind == MOTION_RESIZE || m->kind == MOTION_RESTORE)
        for (int i = 0; i < c->nwindows; ++i)
            if (c->windows[i]->gid == m->gid) comp_damage_window(c,c->windows[i]);
    free(m->image.buf);
    *m = (window_motion_t){0};
}

static int between(int from, int to, int left)
{
    return (from*left + to*(256-left) + 128) >> 8;
}

static int step_motion(compositor_t *c, uint64_t now)
{
    window_motion_t *m = &c->motion;
    if (!m->image.buf) return 0;
    int duration = m->kind == MOTION_CLOSE ? 105 : m->kind == MOTION_RESIZE ? 145 : 165;
    int left = remaining(now-m->started,duration);
    if (!left || !glyph_theme_animations() || c->frame || c->drag_win || switcher_active() ||
        (m->kind != MOTION_CLOSE && (m->slot >= c->nwindows ||
         c->windows[m->slot]->gid != m->gid))) {
        comp_finish_motion(c);
        return 0;
    }
    damage_motion(c);
    glyph_rect_t a = m->from, b = m->to;
    m->frame = (glyph_rect_t){between(a.x,b.x,left),between(a.y,b.y,left),
                              between(a.w,b.w,left),between(a.h,b.h,left)};
    m->alpha = m->kind == MOTION_RESIZE ? 256 : m->kind == MOTION_RESTORE ?
               min(256,(256-left)*2) : m->kind == MOTION_MINIMIZE ? min(256,left*2) : left;
    damage_motion(c);
    return 1;
}

void comp_start_focus_anim(compositor_t *c)
{
    if (!glyph_theme_animations() || !c->focused || c->focused->anim) return;
    c->focus_started = now_ms();
    c->focus_glow = 256;
    c->preview_dirty = 1;
}

enum { SHOT_WIDTH = 260, FLASH_MS = 100, PREVIEW_MS = 2000 };

void comp_start_screenshot(compositor_t *c)
{
    comp_show_screenshot(c,NULL);
}

/* The studio supplies its unobscured output, including marks and crop.
 * NULL keeps the display-capture path for other callers. */
void comp_show_screenshot(compositor_t *c, const surface_t *shot)
{
    int sw = shot ? shot->w : c->fb.w, sh = shot ? shot->h : c->fb.h;
    int w = min(SHOT_WIDTH,sw), h = max(1,w*sh/sw);
    int limit = max(1,min(200,c->fb.h-40));
    if (h > limit) { h = limit; w = max(1,h*sw/sh); }
    free(c->shot_thumb.buf);
    uint32_t *pixels = malloc((size_t)w*h*sizeof(*pixels));
    c->shot_thumb = (surface_t){.buf=pixels,.w=w,.h=h,.pitch=w};
    if (pixels)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int sx = x*sw/w, sy = y*sh/h;
                pixels[y*w+x] = shot ? shot->buf[sy*shot->pitch+sx] : comp_display_pixel(c,sx,sy);
            }
    c->shot_started = now_ms();
    if (c->shot_flash) c->repaint = 1;
    c->shot_flash = glyph_theme_animations() ? 230 : 0;
    c->preview_dirty = 1;
}

int comp_has_anim(compositor_t *c)
{
    unsigned long long now = now_ms();
    int active = step_motion(c,now);
    if (c->desk_ease) {
        c->desk_ease = glyph_theme_animations() && !c->drag_win && !c->frame &&
                       !switcher_active() && !studio_active() ?
                       remaining(now-c->desk_started,180) : 0;
        /* Moving glass samples its final geometry. Refresh the actual
         * backdrop once on arrival, not at each intermediate position. */
        if (c->desk_ease) c->repaint = active = 1;
        else c->full_redraw = 1;
    }
    uint64_t age = now-c->shot_started;
    if (c->shot_flash) {
        c->shot_flash = glyph_theme_animations() && age < FLASH_MS ?
                        230*(FLASH_MS-(int)age)/FLASH_MS : 0;
        c->repaint = 1; /* also erase the last flash without invalidating glass */
        active |= c->shot_flash != 0;
    }
    if (c->shot_thumb.buf && age >= PREVIEW_MS) {
        free(c->shot_thumb.buf);
        c->shot_thumb = (surface_t){0};
        c->preview_dirty = 1;
    }
    if (c->dawn_started) {
        c->full_redraw = 1; /* also replace the very last tinted frame */
        unsigned duration = c->from_greeter ? GLYPH_HANDOFF_MS : GLYPH_DAWN_MS;
        if (!glyph_theme_animations() || now-c->dawn_started >= duration)
            c->dawn_started = 0;
        else active = 1;
    }
    if (c->focus_glow) {
        int show = glyph_theme_animations() && c->focused && !c->drag_win &&
                   !c->frame && !switcher_active();
        c->focus_glow = show ? remaining(now-c->focus_started,FOCUS_MS) : 0;
        c->preview_dirty = 1;
        active |= c->focus_glow != 0;
    }
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (!w->anim) continue;
        if (!glyph_theme_animations() || now - w->anim_t0_ms >= OPEN_MS ||
            !w->visible || c->drag_win == w || c->content_drag_win == w) {
            w->anim = 0;
            /* The final frame is new to windows above it, but we sampled
             * our own backdrop at this resting position from the start. */
            glyph_window_mark_all_dirty(w);
            add_dirty(c,comp_window_bounds(w),i+1);
        } else
            active = 1;
    }
    return active;
}

/* Layout and input use the same right-aligned controls. Fixed-size windows
 * have no maximize target, and narrow windows always keep close first. */
static int controls(glyph_window_t *w, enum control out[3])
{
    int n = 0;
    if (w->closeable) out[n++] = CONTROL_CLOSE;
    if (w->resizable) out[n++] = CONTROL_MAXIMIZE;
    out[n++] = CONTROL_MINIMIZE;
    return min(n, w->surf_w / BUTTON);
}

enum control comp_control_at(glyph_window_t *w, int mx, int my)
{
    if (!w || w->chromeless || my < w->y || my >= w->y + GLYPH_TITLEBAR_HEIGHT)
        return CONTROL_NONE;
    enum control items[3];
    int right = w->x + w->surf_w - 1 - mx;
    if (right < 0 || right / BUTTON >= controls(w, items)) return CONTROL_NONE;
    return items[right / BUTTON];
}

static void paint_title(glyph_window_t *w, enum control hover, enum control down, int scale)
{
    surface_t *s = &w->surface;
    int h = GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH;
    glyph_ui_t ui = {0};
    glyph_ui_begin(&ui,s,s->w);
    uint32_t bg = w->focused_window ? ui.colors.raised : ui.colors.canvas;
    uint32_t fg = w->focused_window ? ui.colors.ink : glyph_glass_muted();
    uint32_t divider = ui.colors.line;
    if (w->admin) { bg = 0xb0202a; fg = 0xffffff; }
    else if (w->frosted) {
        bg = glyph_glass(bg, GLYPH_GLASS_TITLE);
        divider = glyph_glass(divider, GLYPH_GLASS_TITLE);
    }
    draw_fill_rect(s, 0, 0, s->w, h, bg);
    if (!w->admin)
        draw_blend_rect(s,0,1,s->w,1,0xffffff,w->focused_window ? 28 : 12);
    draw_fill_rect(s, 0, h - 1, s->w, 1, divider);
    enum control items[3];
    int n = controls(w, items);
    int left = 11, right = s->w - n * BUTTON - 8;
    if (right - left >= 54) {
        const char *id = glyph_window_icon_id(w->title);
        if (id) glyph_icon_draw(s,id,w->title,left,5,20);
        else glyph_ui_symbol(&ui,(glyph_rect_t){left,5,20,20},GLYPH_WINDOW,fg);
        left += 27;
    }
    if (lumen_window_dirty_document(w) && right-left > 36) {
        draw_circle_filled(s,left+3,15,3,w->admin ? fg : ui.colors.accent);
        left += 13;
    }
    /* The wire format fixes the title inset at 30 px. Grow the ink
     * within it rather than shifting the client's input coordinates. */
    int text = min(22,17 + scale-4);
    int arm = min(6,4 + (scale-4)/2);
    glyph_ui_heading(&ui,(glyph_rect_t){left,0,right-left,h-1},text,GLYPH_LEFT,w->title,fg);
    for (int i = 0; i < n; ++i) {
        int x = s->w - i * BUTTON - BUTTON / 2 - 2, y = h / 2;
        uint32_t color = fg;
        if (hover == items[i] && (!down || down == hover)) {
            int close = items[i] == CONTROL_CLOSE;
            uint32_t fill = close ? (down ? 0xad223a : 0xd03647) :
                mix(ui.colors.raised,ui.colors.accent,down ? 103 : 65);
            draw_rounded_rect(s, x - 12, y - 11, 25, 23, 8, fill);
            color = close ? 0xffffff : ui.colors.ink;
        } else if (w->focused_window && !w->admin) {
            draw_blend_rounded_rect(s,x-11,y-10,23,21,8,fg,glyph_theme_light() ? 12 : 15);
        }
        switch (items[i]) {
        case CONTROL_CLOSE:
            for (int i = 0; i <= (arm > 4); ++i) {
                draw_line(s, x-arm+i, y-arm, x+arm+i, y+arm, color);
                draw_line(s, x-arm+i, y+arm, x+arm+i, y-arm, color);
            }
            break;
        case CONTROL_MAXIMIZE:
            if (w->maximized) {
                draw_rect(s, x - 2, y - 5, 8, 8, color);
                draw_fill_rect(s, x - 4, y - 3, 8, 8, bg);
                draw_rect(s, x - 4, y - 3, 8, 8, color);
            } else {
                draw_rect(s,x-arm,y-arm,2*arm+1,2*arm+1,color);
                if (arm > 4) draw_rect(s,x-arm+1,y-arm+1,2*arm-1,2*arm-1,color);
            }
            break;
        case CONTROL_MINIMIZE: draw_fill_rect(s,x-arm,y+2,2*arm+1,arm > 4 ? 2 : 1,color); break;
        default: break;
        }
    }
}

/* The straight parts of the penumbra have one weight per span. Only
 * corners need ceil(sqrt(dx²+dy²)); all window sizes share this table. */
static void shadow(surface_t *s, glyph_rect_t r, int radius, int strength, glyph_rect_t area)
{
    if (area.x >= r.x && area.x+area.w <= r.x+r.w &&
        area.y >= r.y+radius && area.y+area.h <= r.y+r.h-radius) return;
    enum { SIDE = SHADOW + R_LG + 1 };
    static unsigned char distance[SIDE][SIDE];
    if (!distance[0][1]) {
        for (int y = 0; y < SIDE; ++y)
            for (int x = 0, d = y; x < SIDE; ++x) {
                while (d*d < x*x+y*y) ++d;
                distance[y][x] = d;
            }
    }
    int x0 = max(area.x,r.x-SHADOW), x1 = min(area.x+area.w,r.x+r.w+SHADOW);
    int y0 = max(area.y,r.y-SHADOW+OFFSET), y1 = min(area.y+area.h,r.y+r.h+SHADOW+OFFSET);
    int spread = SHADOW + radius;
    int shade[SIDE];
    for (int d = 0; d < spread; ++d) {
        int q = min(SHADOW,spread-d);
        shade[d] = strength*q*q/(SHADOW*SHADOW);
    }
    for (int y = y0; y < y1; ++y) {
        int py = y - r.y - OFFSET;
        int dy = max(0, max(radius - py, py - r.h + radius + 1));
        if (dy >= spread) continue;
        uint32_t *row = s->buf + y * s->pitch;
        int covered = y >= r.y+radius && y < r.y+r.h-radius;
        int inset = covered ? 0 : radius;
        int left = min(x1,r.x+inset), right = max(x0,r.x+r.w-inset);
        for (int x = x0; x < left; ++x) {
            int d = distance[dy][r.x+radius-x];
            if (d < spread) row[x] = mix(row[x],0x040717,shade[d]);
        }
        for (int x = right; x < x1; ++x) {
            int d = distance[dy][x-r.x-r.w+radius+1];
            if (d < spread) row[x] = mix(row[x],0x040717,shade[d]);
        }
        if (covered) continue;
        int x = max(x0,left), end = min(x1,right);
#ifdef __SSE2__
        for (; x+4 <= end; x += 4) {
            __m128i p = _mm_loadu_si128((const __m128i *)(row+x));
            _mm_storeu_si128((__m128i *)(row+x),mix4(p,_mm_set1_epi32(0x040717),shade[dy]));
        }
#endif
        for (; x < end; ++x) row[x] = mix(row[x],0x040717,shade[dy]);
    }
}

/* Cache only the blur. The title, rail and client may have different
 * tints over the same backdrop. Capture before drawing our own shadow. */
static int glass(compositor_t *c, glyph_window_t *w, glyph_rect_t clip,
                 const uint32_t *src, uint32_t key)
{
    if (g_glyph_theme.glass == GLYPH_SOLID) {
        free(w->blur_cache);
        w->blur_cache = NULL;
        w->blur_cache_valid = 0;
        return 0;
    }
    if (!w->frosted || c->disable_software_blur || c->dragging) return 0;
    if (!w->glass_pixels && (!w->blur_cache || w->blur_cache_h < clip.h)) {
        /* A legacy opaque client still gets a glass title bar. Include
         * the blur halo but don't allocate a whole pane just for that strip.
         * An unchanged valid strip already proves there was no body key. */
        int strip = GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH + GLASS_RADIUS;
        int known = w->blur_cache_valid && !w->has_dirty && w->blur_cache_h == strip &&
                    w->blur_cache_w == clip.w && w->blur_cache_x == clip.x && w->blur_cache_y == clip.y;
        size_t count = known ? 0 : (size_t)w->surf_w*w->surf_h, i = 0;
        while (i < count && src[i] != key) ++i;
        if (i == count) {
            if (w->chromeless || w->admin) return 0;
            clip.h = min(clip.h,strip);
        }
    }
    if (w->blur_cache_w != clip.w || w->blur_cache_h != clip.h) {
        free(w->blur_cache);
        w->blur_cache = NULL;
        w->blur_cache_valid = 0;
    }
    if (!w->blur_cache) {
        w->blur_cache = malloc((size_t)clip.w * clip.h * sizeof(uint32_t));
        if (!w->blur_cache) return 0;
    }
    if (w->blur_cache_valid && w->blur_cache_x == clip.x && w->blur_cache_y == clip.y)
        return 1;
    w->blur_cache_valid = 0;
    surface_t pane = { .buf = w->blur_cache, .w = clip.w, .h = clip.h, .pitch = clip.w };
    for (int y = 0; y < clip.h; ++y)
        memcpy(pane.buf + y * clip.w, c->back.buf + (clip.y + y) * c->back.pitch + clip.x,
               clip.w * sizeof(uint32_t));
    if (!draw_box_blur(&pane, 0, 0, clip.w, clip.h, GLASS_RADIUS)) return 0;
    w->blur_cache_x = clip.x; w->blur_cache_y = clip.y;
    w->blur_cache_w = clip.w; w->blur_cache_h = clip.h;
    w->blur_cache_valid = 1;
    return 1;
}

/* Clamp each channel independently even for untrusted, non-premultiplied
 * pixels. Never copy the material byte into the framebuffer. */
static uint32_t resolve_material(uint32_t layer, uint32_t behind, unsigned t)
{
    unsigned r = (layer >> 16 & 255) + (((behind >> 16 & 255) * t) >> 8);
    unsigned g = (layer >> 8 & 255) + (((behind >> 8 & 255) * t) >> 8);
    unsigned b = (layer & 255) + (((behind & 255) * t) >> 8);
    return (min(255,r) << 16) | (min(255,g) << 8) | min(255,b);
}

#ifdef __SSE2__
static inline __m128i material4(__m128i p, __m128i behind)
{
    /* Split R/B and G into 16-bit products. 0xff means opaque media;
     * saturating byte addition also handles malformed contributions. */
    __m128i t = _mm_srli_epi32(p,24);
    t = _mm_andnot_si128(_mm_cmpeq_epi32(t,_mm_set1_epi32(255)),t);
    t = _mm_or_si128(t,_mm_slli_epi32(t,16));
    __m128i rb = _mm_mullo_epi16(_mm_and_si128(behind,_mm_set1_epi32(0xff00ff)),t);
    __m128i g = _mm_mullo_epi16(_mm_srli_epi16(behind,8),t);
    __m128i light = _mm_or_si128(_mm_srli_epi16(rb,8),_mm_and_si128(g,_mm_set1_epi32(0xff00)));
    return _mm_and_si128(_mm_adds_epu8(p,light),_mm_set1_epi32(0xffffff));
}
#endif

/* Resolve glass against paper, not the previous window's backdrop. Sample
 * four quadrants per output pixel so fine text survives the reduction.
 * Cost depends on preview area, not the size of the original windows. */
static uint32_t preview_pixel(glyph_window_t *w, uint32_t p, uint32_t backdrop)
{
    if (w->glass_pixels) return resolve_material(p,backdrop,glyph_transmission(p));
    if (w->frosted && p == (w->priv ? C_TERM_BG : C_SHADOW)) return backdrop;
    return p & 0xffffff;
}

void comp_draw_preview(surface_t *dst, glyph_window_t *w, glyph_rect_t r, uint32_t backdrop)
{
    if (r.w <= 0 || r.h <= 0 || r.x < 0 || r.y < 0 ||
        r.x+r.w > dst->w || r.y+r.h > dst->h) return;
    int stride = w->surface.pitch;
    const uint32_t *src = w->surface.buf + GLYPH_BORDER_WIDTH +
                          (GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH)*stride;
    for (int j = 0; j < r.h; ++j) {
        const uint32_t *a = src + ((4*j+1)*w->client_h/(4*r.h))*stride;
        const uint32_t *b = src + ((4*j+3)*w->client_h/(4*r.h))*stride;
        uint32_t *out = dst->buf + (r.y+j)*dst->pitch + r.x;
        for (int i = 0; i < r.w; ++i) {
            int x0 = (4*i+1)*w->client_w/(4*r.w);
            int x1 = (4*i+3)*w->client_w/(4*r.w);
            uint32_t top = mix(preview_pixel(w,a[x0],backdrop),preview_pixel(w,a[x1],backdrop),128);
            uint32_t bot = mix(preview_pixel(w,b[x0],backdrop),preview_pixel(w,b[x1],backdrop),128);
            out[i] = mix(top,bot,128);
        }
    }
}

/* The rectangular interior has no rounded coverage or frame. Keep XRGB
 * masking, panel holes, legacy keys and saturation identical at the edges. */
static void interior(uint32_t *dst, const uint32_t *row, const uint32_t *blur,
                     int count, int material, int frosted, uint32_t key,
                     uint32_t tint, int alpha, int holes)
{
    int i = 0;
#ifdef __SSE2__
    for (; i+4 <= count; i += 4) {
        __m128i p = _mm_loadu_si128((const __m128i *)(row+i));
        __m128i clear = _mm_cmpeq_epi32(p,_mm_set1_epi32(C_PANEL_CLEAR));
        if (holes && _mm_movemask_epi8(clear) == 0xffff) continue;
        __m128i col = _mm_and_si128(p,_mm_set1_epi32(0xffffff));
        if (material) {
            __m128i behind = blur ? _mm_loadu_si128((const __m128i *)(blur+i)) : _mm_set1_epi32(tint);
            col = material4(p,behind);
        } else if (frosted) {
            __m128i mask = _mm_cmpeq_epi32(p,_mm_set1_epi32(key));
            if (_mm_movemask_epi8(mask)) {
                __m128i glass = _mm_set1_epi32(tint);
                if (g_glyph_theme.glass != GLYPH_SOLID) {
                    const uint32_t *behind = blur ? blur : dst;
                    glass = mix4(_mm_loadu_si128((const __m128i *)(behind+i)),glass,196);
                }
                col = _mm_or_si128(_mm_and_si128(mask,glass),_mm_andnot_si128(mask,col));
            }
        }
        if (alpha != 256 || holes) {
            __m128i old = _mm_loadu_si128((const __m128i *)(dst+i));
            if (alpha != 256) col = mix4(old,col,alpha);
            if (holes) col = _mm_or_si128(_mm_and_si128(clear,old),_mm_andnot_si128(clear,col));
        }
        _mm_storeu_si128((__m128i *)(dst+i),col);
    }
#endif
    for (; i < count; ++i) {
        uint32_t p = row[i], col = p & 0xffffff;
        if (holes && p == C_PANEL_CLEAR) continue;
        if (material) {
            unsigned t = glyph_transmission(p);
            if (t) col = resolve_material(p,blur ? blur[i] : tint,t);
        } else if (frosted && p == key) {
            col = g_glyph_theme.glass == GLYPH_SOLID ? tint :
                  mix(blur ? blur[i] : dst[i], tint, 196);
        }
        dst[i] = alpha == 256 ? col : mix(dst[i],col,alpha);
    }
}

/* Freeze only the client and its frame. Reading the desktop would capture
 * overlapping windows, menus and the cursor. Resolve materials just once. */
surface_t comp_snapshot_window(compositor_t *c, const glyph_window_t *w)
{
    glyph_rect_t box = {w->x,w->y,w->surf_w,w->surf_h};
    if (w->chromeless || !w->surface.buf || w->blit_src || glyph_rect_empty(box))
        return (surface_t){0};
    uint32_t *pixels = malloc((size_t)box.w*box.h*sizeof(*pixels));
    if (!pixels) return (surface_t){0};
    uint32_t tint = glyph_theme_light() ? THEME_SURFACE : C_TERM_BG;
    int cached = w->blur_cache_valid && w->blur_cache_x == box.x && w->blur_cache_y == box.y &&
                 w->blur_cache_w == box.w && !c->disable_software_blur && g_glyph_theme.glass != GLYPH_SOLID;
    for (int y = 0; y < box.h; ++y) {
        uint32_t *dst = pixels+y*box.w;
        const uint32_t *blur = cached && y < w->blur_cache_h ? w->blur_cache+y*box.w : NULL;
        int material = w->glass_pixels || y < GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH;
        if (!material && w->frosted && !blur)
            for (int x = 0; x < box.w; ++x) dst[x] = tint;
        interior(dst,w->surface.buf+y*w->surface.pitch,blur,box.w,material,w->frosted,
                 w->priv ? C_TERM_BG : C_SHADOW,tint,256,0);
    }
    return (surface_t){pixels,box.w,box.h,box.w};
}

void comp_start_motion(compositor_t *c, glyph_window_t *w, enum motion_kind kind, glyph_rect_t target)
{
    comp_finish_motion(c);
    if (!glyph_theme_animations() || !w->visible || !w->presented || w->chromeless ||
        !w->surface.buf || w->blit_src) return;
    int slot = 0;
    while (slot < c->nwindows && c->windows[slot] != w) ++slot;
    if (slot == c->nwindows) return;
    glyph_rect_t box = {w->x,w->y,w->surf_w,w->surf_h};
    if (kind == MOTION_CLOSE) {
        int x = box.w/35, y = box.h/35;
        target = (glyph_rect_t){box.x+x,box.y+y+LIFT,box.w-2*x,box.h-2*y};
    } else if (kind == MOTION_MINIMIZE || kind == MOTION_RESTORE) {
        int width = max(1,box.w/5), height = max(1,box.h/5);
        target = (glyph_rect_t){(c->back.w-width)/2,
                                c->back.h-WORK_BOTTOM_RESERVE/2-height/2,width,height};
    }
    if (glyph_rect_empty(box) || glyph_rect_empty(target)) return;
    surface_t image = comp_snapshot_window(c,w);
    if (!image.buf) return;
    w->anim = 0;
    int restore = kind == MOTION_RESTORE;
    c->motion = (window_motion_t){
        .image = image, .kind = kind, .gid = w->gid, .slot = slot,
        .started = now_ms(), .from = restore ? target : box, .to = restore ? box : target,
        .frame = restore ? target : box, .alpha = restore ? 0 : 256
    };
    damage_motion(c);
}

/* Coverage of the outer arc (and its one-pixel inner rim), using squared
 * distance and a one-pixel transition centred on the ideal curve. */
static int coverage(int d2, int radius)
{
    int outer = 2 * radius + 1;
    return min(256, max(0, (outer * outer - d2) * 32 / max(1, radius)));
}

static void paint_motion(compositor_t *c)
{
    window_motion_t *m = &c->motion;
    glyph_rect_t r = m->frame, clip = intersect(r,screen(c));
    if (!m->alpha || glyph_rect_empty(clip)) return;
    int radius = min(R_LG,min(r.w,r.h)/2);
    shadow(&c->back,r,radius,112*m->alpha/256,screen(c));
    int step = (m->image.w << 16)/r.w;
    for (int y = clip.y; y < clip.y+clip.h; ++y) {
        int py = y-r.y, ey = min(py,r.h-1-py);
        const uint32_t *src = m->image.buf + ((2*py+1)*m->image.h/(2*r.h))*m->image.pitch;
        uint32_t *dst = c->back.buf + y*c->back.pitch;
        int sx = (clip.x-r.x)*step + step/2;
        if (ey >= radius && m->alpha == 256) {
            if (r.w == m->image.w)
                memcpy(dst+clip.x,src+(clip.x-r.x),clip.w*sizeof(*src));
            else
                for (int x = clip.x; x < clip.x+clip.w; ++x, sx += step)
                    dst[x] = src[sx>>16];
            continue;
        }
        for (int x = clip.x; x < clip.x+clip.w; ++x, sx += step) {
            int a = m->alpha;
            if (ey < radius) {
                int ex = min(x-r.x,r.x+r.w-1-x);
                if (ex < radius) {
                    int dx = 2*(radius-ex)-1, dy = 2*(radius-ey)-1;
                    a = a*coverage(dx*dx+dy*dy,radius) >> 8;
                }
            }
            uint32_t col = src[sx>>16];
            dst[x] = a == 256 ? col : mix(dst[x],col,a);
        }
    }
}

static void paint_window(compositor_t *c, glyph_window_t *w, enum control hover,
                         glyph_rect_t area, int reuse)
{
    surface_t *back = &c->back;
    glyph_rect_t r = { w->x, w->y, w->surf_w, w->surf_h };
    int radius = min(w->chromeless ? R_MD : R_LG, min(r.w, r.h) / 2);
    if (w->maximized || (r.w == back->w && r.h == back->h)) radius = 0;
    if (!w->chromeless && (!reuse || (area.y < r.y+GLYPH_TITLEBAR_HEIGHT+GLYPH_BORDER_WIDTH &&
                                     area.y+area.h > r.y)))
        paint_title(w,hover,c->drag_win == w ? c->pressed : CONTROL_NONE,
                    comp_scale_quarters(c->fb.w,c->fb.h));
    glyph_rect_t pane = intersect(screen(c),r);
    if (glyph_rect_empty(pane)) return;
    const uint32_t *src = w->blit_src ? w->blit_src : w->surface.buf;
    uint32_t key = (w->chromeless || w->priv) ? C_TERM_BG : C_SHADOW;
    uint32_t tint = glyph_theme_light() ? THEME_SURFACE : C_TERM_BG;
    /* Sample once at the resting position. Moving the sample rectangle
     * would reblur (and potentially reallocate) on every lifted frame. */
    int cached = reuse ? w->blur_cache_valid && w->frosted && !c->disable_software_blur &&
                         g_glyph_theme.glass != GLYPH_SOLID : glass(c,w,pane,src,key);
    int alpha = 256;
    if (c->desk_ease && !w->chromeless) {
        int dx = c->desk_direction * ((28*c->desk_ease+128)/256);
        r.x += dx;
        pane.x += dx;
        alpha -= c->desk_ease*3/4;
    } else if (w->anim) {
        int ease = remaining(now_ms()-w->anim_t0_ms,OPEN_MS);
        int lift = r.y < 0 ? 0 : (LIFT*ease+128)/256;
        r.y += lift;
        pane.y += lift;
        alpha -= ease*3/4; /* never present a wholly blank first frame */
    }
    if (!w->chromeless)
        shadow(back,r,radius,(w->focused_window ? 132 : 70)*alpha/256,area);
    glyph_rect_t clip = intersect(area,pane);
    if (glyph_rect_empty(clip)) return;
    int bx = clip.x-pane.x, by = clip.y-pane.y;
    uint32_t rim = glyph_theme_light() ? 0x758099 : 0xffffff;
    for (int y = 0; y < clip.h; ++y) {
        int py = y + clip.y - r.y;
        int ey = min(py, r.h - 1 - py);
        uint32_t *dst = back->buf + (clip.y + y) * back->pitch + clip.x;
        const uint32_t *row = src + py * w->surface.pitch + clip.x - r.x;
        const uint32_t *blur = cached && by+y < w->blur_cache_h ?
                               w->blur_cache + (by+y) * w->blur_cache_w + bx : NULL;
        int material = w->glass_pixels ||
                       (!w->chromeless && py < GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH);
        int holes = w->chromeless && (!material || !w->on_key);
        int edge = ey < radius ? radius : !w->chromeless;
        int start = max(0, r.x + edge - clip.x);
        int end = min(clip.w, r.x + r.w - edge - clip.x);
        if ((!w->chromeless && !ey) || start >= end) start = -1;
        for (int x = 0; x < clip.w; ++x) {
            if (x == start) {
                interior(dst + x, row + x, blur ? blur + x : NULL, end - x,
                         material, w->frosted, key, tint, alpha, holes);
                x = end - 1;
                continue;
            }
            int px = x + clip.x - r.x;
            int ex = min(px, r.w - 1 - px);
            uint32_t col = row[x];
            if (holes && col == C_PANEL_CLEAR) continue;
            if (material) {
                unsigned t = glyph_transmission(col);
                col = t ? resolve_material(col, blur ? blur[x] : tint, t) : col & 0xffffff;
            } else if (w->frosted && col == key) {
                col = g_glyph_theme.glass == GLYPH_SOLID ? tint :
                      mix(blur ? blur[x] : dst[x], tint, 196);
            } else col &= 0xffffff;
            int a = alpha, border = !ex || !ey;
            if (ex < radius && ey < radius) {
                int dx = 2 * (radius - ex) - 1, dy = 2 * (radius - ey) - 1;
                int d2 = dx * dx + dy * dy;
                a = alpha * coverage(d2, radius) >> 8;
                border = d2 > 4 * (radius - 1) * (radius - 1);
            }
            if (border && !w->chromeless) {
                uint32_t pearl = w->focused_window ? mix(THEME_ACCENT_HOVER,rim,120) : rim;
                col = mix(col,pearl,w->focused_window ? (py < radius ? 158 : 82) : 38);
            }
            dst[x] = a == 256 ? col : mix(dst[x], col, a);
        }
    }
    /* Paint into the current stack layer, not the shared client buffer. */
    if (w->resizable && !w->maximized && !w->anim && !w->chromeless) {
        int hot = comp_grip_at(w,c->cursor_x,c->cursor_y) &&
                  comp_window_at(c,c->cursor_x,c->cursor_y) == w;
        surface_t target = {back->buf + area.y*back->pitch + area.x,area.w,area.h,back->pitch};
        int x = r.x+r.w-5-area.x, y = r.y+r.h-5-area.y;
        for (int i = 4; i <= 10; i += 3)
            draw_line(&target,x-i,y,x,y-i,hot ? THEME_TEXT : THEME_TEXT_FAINT);
    }
}

static void add_dirty(compositor_t *c, glyph_rect_t r, int from)
{
    if (c->full_redraw || glyph_rect_empty(r)) return;
    r = intersect(r,screen(c));
    if (glyph_rect_empty(r)) return;
    c->dirty_from = c->ndirty ? min(c->dirty_from,from) : from;
    /* Motion usually damages two almost identical rectangles. Merge these
     * before collecting the intersecting windows, not after painting. */
    for (int i = 0; i < c->ndirty; ++i) {
        glyph_rect_t a = c->dirty_rects[i];
        if (!glyph_rect_intersects(a, r)) continue;
        glyph_rect_t both = glyph_rect_union(a, r);
        if (both.w * both.h <= a.w * a.h + r.w * r.h) {
            c->dirty_rects[i] = both;
            return;
        }
    }
    if (c->ndirty == MAX_DIRTY_RECTS) c->full_redraw = 1;
    else c->dirty_rects[c->ndirty++] = r;
}

void comp_add_dirty(compositor_t *c, glyph_rect_t r)
{
    add_dirty(c,r,0);
}

glyph_rect_t comp_window_bounds(glyph_window_t *w)
{
    int pad = w->chromeless ? 0 : SHADOW;
    return (glyph_rect_t){ w->x - pad, w->y - pad, w->surf_w + 2 * pad,
                           w->surf_h + 2 * pad + (pad ? OFFSET + LIFT : 0) };
}

/* Moving, restacking or removing this window can expose lower layers
 * but cannot change what was behind those layers. Record before removal
 * or a raise, while the original lower bound is still known. */
void comp_damage_window(compositor_t *c, glyph_window_t *w)
{
    int i = 0;
    while (i < c->nwindows && c->windows[i] != w) ++i;
    add_dirty(c,comp_window_bounds(w),i == c->nwindows ? 0 : i);
}

static int damaged(compositor_t *c, glyph_rect_t r)
{
    for (int i = 0; i < c->ndirty; ++i)
        if (glyph_rect_intersects(c->dirty_rects[i], r)) return 1;
    return 0;
}

/* A new backdrop needs its entire underlay, so a blur cannot sample
 * last frame's foreground. A stable window with a reusable backdrop can
 * instead be clipped to one damage rectangle, even under a moving window.
 * Multiple rectangles may overlap, so keep whole layers for that case. */
enum paint_area { SKIP, WHOLE, CLIPPED };
static void collect_damage(compositor_t *c, enum paint_area paint[MAX_WINDOWS])
{
    int backdrop_changed[MAX_WINDOWS] = {0};
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (!w->visible || !w->presented) continue;
        glyph_rect_t r = {w->x,w->y,w->surf_w,w->surf_h};
        backdrop_changed[i] = c->full_redraw || (i >= c->dirty_from && damaged(c,r));
        for (int j = 0; j < i && !backdrop_changed[i]; ++j) {
            glyph_window_t *v = c->windows[j];
            if (v->visible && v->presented && (v->has_dirty || v->anim || backdrop_changed[j]) &&
                glyph_rect_intersects(comp_window_bounds(v), r)) backdrop_changed[i] = 1;
        }
        if (backdrop_changed[i]) w->blur_cache_valid = 0;
    }
    int added;
    do {
        added = 0;
        for (int i = 0; i < c->nwindows; ++i) {
            glyph_window_t *w = c->windows[i];
            if (paint[i] == WHOLE || !w->visible || !w->presented) continue;
            /* Only the moving snapshot is visible until comp_finish_motion. */
            if (c->motion.image.buf && c->motion.slot == i && c->motion.gid == w->gid) continue;
            glyph_rect_t r = comp_window_bounds(w);
            if (!c->full_redraw && !c->repaint && !w->anim && !w->has_dirty) {
                if (!damaged(c,r)) continue;
                if (c->ndirty == 1 && !c->dragging && !backdrop_changed[i] &&
                    (!w->frosted || w->blur_cache_valid || c->disable_software_blur ||
                     g_glyph_theme.glass == GLYPH_SOLID)) {
                    paint[i] = CLIPPED;
                    continue;
                }
            }
            paint[i] = WHOLE;
            added = 1;
            comp_add_dirty(c, r);
        }
    } while (added);
    /* Overlays are above every window; refreshing them does not change
     * any underlying glass. Expand the paint set, not the invalidation. */
    if (c->full_redraw || c->repaint || (c->ndirty &&
        (switcher_active() || studio_active() || c->level_visible || c->frame == FRAME_DESKS ||
         c->selecting || c->snap != SNAP_NONE || c->dnd_active))) {
        for (int i = 0; i < c->nwindows; ++i)
            paint[i] = c->windows[i]->visible && c->windows[i]->presented ? WHOLE : SKIP;
        c->dirty_rects[0] = (glyph_rect_t){ 0, 0, c->back.w, c->back.h };
        c->ndirty = 1;
    }
}

/* Miniatures use the existing surfaces and their real stacking order.
 * No desktop screenshots, retained client buffers or full-sized copies. */
static int desk_miniature(compositor_t *c, glyph_ui_t *ui, glyph_rect_t area, int desk)
{
    glyph_rect_t p = glyph_pixels(ui,area);
    int sw = c->fb.w, sh = c->fb.h, count = 0;
    uint32_t hi, lo;
    glyph_theme_gradient(glyph_theme_wallpaper(),glyph_theme_light(),&hi,&lo);
    for (int y = 0; y < p.h; ++y) {
        uint32_t *line = c->back.buf + (p.y+y)*c->back.pitch + p.x;
        const uint32_t *photo = c->wallpaper.pixels;
        for (int x = 0; x < p.w; ++x)
            line[x] = photo ? photo[(y*sh/p.h)*sw + x*sw/p.w] :
                              mix(hi,lo,y*256/p.h);
    }
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (w->chromeless || !w->presented || comp_window_desk(c,w) != desk) continue;
        ++count;
        if (w->minimized) continue;
        int x = max(0,w->x), y = max(0,w->y);
        int dx = p.x+x*p.w/sw, dy = p.y+y*p.h/sh;
        int width = p.x+min(sw,w->x+w->surf_w)*p.w/sw-dx;
        int height = p.y+min(sh,w->y+w->surf_h)*p.h/sh-dy;
        if (width < 6 || height < 8) continue;
        int title = min(height-2,max(3,p.h*GLYPH_TITLEBAR_HEIGHT/sh));
        draw_fill_rect(&c->back,dx,dy,width,height,ui->colors.raised);
        comp_draw_preview(&c->back,w,(glyph_rect_t){dx+1,dy+title,width-2,height-title-1},
                          ui->colors.canvas);
        draw_rect(&c->back,dx,dy,width,height,w == c->focused ? ui->colors.accent : ui->colors.line);
    }
    return count;
}

static void draw_desks(compositor_t *c)
{
    glyph_ui_t ui = {0};
    glyph_ui_begin(&ui,&c->back,comp_ui_width(c));
    glyph_colors_t p = ui.colors;
    glyph_rect_t first = comp_desk_card(c,0);
    glyph_rect_t box = {first.x-20,first.y-64,ui.width-2*first.x+40,first.h+128};
    draw_blend_rect(&c->back,0,0,c->fb.w,c->fb.h,0x06091b,105);
    glyph_ui_box(&ui,box,22,p.canvas);
    glyph_ui_outline(&ui,box,22,1,p.line);
    glyph_ui_heading(&ui,(glyph_rect_t){first.x,box.y+10,box.w-40,44},
                     26,GLYPH_LEFT,"Desktops",p.ink);
    for (int i = 0; i < DESK_COUNT; ++i) {
        glyph_rect_t card = comp_desk_card(c,i);
        int selected = i == c->desk_selection;
        glyph_ui_box(&ui,card,14,selected ? p.tint : p.raised);
        glyph_ui_outline(&ui,card,14,selected ? 2 : 1,selected ? p.accent : p.line);
        glyph_rect_t label = {card.x+12,card.y+4,card.w-24,30};
        if (i == c->desk) {
            glyph_ui_symbol(&ui,(glyph_rect_t){label.x+label.w-18,label.y+6,18,18},
                            GLYPH_CHECK,p.accent);
            label.w -= 22;
        }
        glyph_ui_heading(&ui,label,17,GLYPH_LEFT,c->desk_names[i],selected ? p.accent : p.ink);
        int n = desk_miniature(c,&ui,(glyph_rect_t){card.x+12,card.y+36,card.w-24,card.h-70},i);
        label = (glyph_rect_t){card.x+12,card.y+card.h-34,card.w-24,32};
        char detail[48];
        snprintf(detail,sizeof(detail),"%d    ·    %d window%s",i+1,n,n == 1 ? "" : "s");
        glyph_ui_text(&ui,label,14,GLYPH_LEFT,detail,p.muted);
    }
    glyph_rect_t hint = {first.x,first.y+first.h+11,box.w-40,40};
    if (c->desk_renaming) {
        glyph_rect_t field = hint;
        field.w /= 2;
        glyph_ui_box(&ui,field,9,p.recessed);
        glyph_ui_outline(&ui,field,9,1,p.accent);
        char edit[DESK_NAME+2];
        snprintf(edit,sizeof(edit),"%s|",c->desk_edit);
        glyph_ui_text(&ui,(glyph_rect_t){field.x+12,field.y,field.w-24,field.h},
                      17,GLYPH_LEFT,edit,p.ink);
        hint.x += field.w+12;
        hint.w -= field.w+12;
        glyph_ui_text(&ui,hint,15,GLYPH_RIGHT,"Enter   Save name      Esc   Cancel",p.muted);
    } else {
        const char *help = c->focused ?
            "1–4   Select       Enter   Switch       M   Move window       R   Rename       Esc   Close" :
            "1–4   Select       Enter   Switch       R   Rename       Esc   Close";
        glyph_ui_text(&ui,hint,15,GLYPH_CENTER,help,p.muted);
    }
}

static void overlays(compositor_t *c)
{
    surface_t *s = &c->back;
    if (c->snap != SNAP_NONE) {
        glyph_rect_t r = comp_snap_rect(c,c->snap);
        int gap = 5;
        glyph_ui_t ui = {0};
        glyph_ui_begin(&ui,s,comp_ui_width(c));
        draw_blend_rounded_rect(s,r.x+gap,r.y+gap,r.w-2*gap,r.h-2*gap,R_LG,THEME_ACCENT,66);
        draw_rounded_outline(s,r.x+gap,r.y+gap,r.w-2*gap,r.h-2*gap,R_LG,2,ui.colors.accent);
        const char *hint = c->snap == SNAP_LEFT ? "Tile left" :
                           c->snap == SNAP_RIGHT ? "Tile right" :
                           c->snap == SNAP_TOP ? "Maximize" : "Quarter tile";
        int width = glyph_ui_width(&ui,17,hint)+40;
        int x = (r.x+r.w/2)*ui.width/s->w-width/2;
        int y = (r.y+r.h/2)*ui.width/s->w-18;
        glyph_rect_t label = {x,y,width,36};
        glyph_ui_box(&ui,label,18,ui.colors.canvas);
        glyph_ui_outline(&ui,label,18,1,ui.colors.accent);
        glyph_ui_heading(&ui,label,17,GLYPH_CENTER,hint,ui.colors.ink);
        glyph_window_t *other = comp_tile_partner(c,c->drag_win);
        if (other && c->snap != SNAP_TOP) {
            char pair[96];
            snprintf(pair,sizeof(pair),"Alt H    Pair with %s",other->title);
            int span = min(glyph_ui_width(&ui,15,pair)+30,r.w*ui.width/s->w-28);
            glyph_rect_t pill = {x+(width-span)/2,y+42,span,30};
            glyph_ui_box(&ui,pill,15,ui.colors.canvas);
            pill.x += 10;
            pill.w -= 20;
            glyph_ui_text(&ui,pill,15,GLYPH_CENTER,pair,ui.colors.accent);
        }
    }
    if (c->selecting) {
        int x = min(c->sel_x0, c->sel_x1), y = min(c->sel_y0, c->sel_y1);
        int w = abs(c->sel_x1 - c->sel_x0), h = abs(c->sel_y1 - c->sel_y0);
        if (w > 1 && h > 1) {
            draw_blend_rect(s, x, y, w, h, THEME_ACCENT, 45);
            draw_rect(s, x, y, w, h, THEME_ACCENT_HOVER);
        }
    }
    if (c->dnd_active) {
        int width = min(240, glyph_text_width(c->dnd_label) + 24);
        int x = min(c->cursor_x + 14, s->w - width), y = min(c->cursor_y + 14, s->h - 30);
        draw_rounded_rect(s, x, y, width, 30, R_MD, THEME_ACCENT);
        draw_text_ui_elided(s, x + 12, y + 7, width - 24, c->dnd_label, THEME_TEXT_ON_ACCENT);
    }
    if (c->desk_ease) {
        for (int i = 0; i < DESK_COUNT; ++i)
            draw_blend_rounded_rect(s,s->w/2-36+i*18,s->h-WORK_BOTTOM_RESERVE-18,
                                    13,5,2,i == c->desk ? THEME_ACCENT : THEME_TEXT,
                                    min(255,2*c->desk_ease));
    }
    if (c->frame == FRAME_DESKS) draw_desks(c);
    if (switcher_active()) switcher_draw(c);
    if (c->level_visible) comp_levels_draw(c);
    if (c->shot_flash)
        draw_blend_rect(s,0,0,s->w,s->h,0x00ffffff,c->shot_flash);
    if (studio_active()) studio_draw(c);
}

static uint32_t warm_color(uint32_t p)
{
    return (p & 0xff0000) | (((p >> 8 & 255) * 236) & 0xff00) |
           ((p & 255) * 200 >> 8);
}

/* Accumulate actual framebuffer writes, including the individual changed
 * rows of a sparse repair. Keep far-apart regions separate. At the ABI
 * limit, grow the cheapest box instead of dropping the rest of the frame. */
glyph_rect_t comp_fb_damage(compositor_t *c, glyph_rect_t r)
{
    r = intersect(r,screen(c));
    if (glyph_rect_empty(r)) return (glyph_rect_t){0};
    if (c->full_only || (r.w == c->fb.w && r.h == c->fb.h)) {
        c->updates[0] = screen(c);
        c->nupdates = 1;
        return r;
    }
    int best = 0;
    int64_t extra = INT64_MAX;
    for (int i = c->nupdates-1; i >= 0; --i) {
        glyph_rect_t a = c->updates[i], both = glyph_rect_union(a,r);
        int64_t cost = (int64_t)both.w*both.h - (int64_t)a.w*a.h;
        /* Text and curves have ragged edges. For adjacent rows it is
         * cheaper to include up to a page of unchanged pixels than to
         * issue a separate transfer and flush for every few scanlines.
         * Leave distant damage (e.g. a status line) separate. */
        int adjacent = a.y+a.h == r.y || r.y+r.h == a.y;
        int slack = adjacent && a.x < r.x+r.w && r.x < a.x+a.w ? 1024 : 16;
        if (cost <= (int64_t)r.w*r.h + slack) {
            c->updates[i] = both;
            return r;
        }
        if (cost < extra) { best = i; extra = cost; }
    }
    if (c->nupdates < MAX_PRESENT_RECTS) c->updates[c->nupdates++] = r;
    else c->updates[best] = glyph_rect_union(c->updates[best],r);
    return r;
}

static void present(compositor_t *c, glyph_rect_t r)
{
    r = comp_fb_damage(c,r);
    if (glyph_rect_empty(r)) return;
    int warm = glyph_theme_night_light();
    for (int y = r.y; y < r.y + r.h; ++y) {
        uint32_t *dst = c->fb.buf + y * c->fb.pitch + r.x;
        uint32_t *src = c->back.buf + y * c->back.pitch + r.x;
        if (c->dim) {
            /* Dimming is applied to each output region, never accumulated
             * in the scene, thumbnails or captured documents. */
            for (int x=0; x<r.w; ++x)
                dst[x]=mix(warm ? warm_color(src[x]) : src[x],0,c->dim);
        } else if (!warm) {
            memcpy(dst, src, r.w * sizeof(*dst));
        } else {
            for (int x = 0; x < r.w; ++x) dst[x] = warm_color(src[x]);
        }
    }
}

/* A box blur changes only within one radius of a changed source pixel.
 * Rebuild one more radius around that output to give Glyph the original
 * neighbours (and clamp only at the actual pane edge). Never sample a
 * previous frame's foreground. Large changes use the ordinary full pane. */
static glyph_rect_t halo(glyph_rect_t r, glyph_rect_t pane)
{
    return intersect((glyph_rect_t){r.x-GLASS_RADIUS,r.y-GLASS_RADIUS,
                     r.w+2*GLASS_RADIUS,r.h+2*GLASS_RADIUS},pane);
}

/* One fixed 256 KiB work area for either a blur patch or sparse
 * presentation, not a retained image or a per-window allocation. */
static uint32_t scratch[64 * 1024];
enum { PATCH_PIXELS = sizeof(scratch)/sizeof(scratch[0]) };

static int patch_glass(compositor_t *c, glyph_window_t *w, glyph_rect_t out)
{
    glyph_rect_t pane = {w->blur_cache_x,w->blur_cache_y,w->blur_cache_w,w->blur_cache_h};
    glyph_rect_t src = halo(out,pane);
    surface_t s = {scratch,src.w,src.h,src.w};
    for (int y = 0; y < src.h; ++y)
        memcpy(scratch+y*src.w,c->back.buf+(src.y+y)*c->back.pitch+src.x,src.w*sizeof(*scratch));
    if (!draw_box_blur(&s,0,0,s.w,s.h,GLASS_RADIUS)) return 0;
    for (int y = 0; y < out.h; ++y)
        memcpy(w->blur_cache+(out.y-pane.y+y)*pane.w+out.x-pane.x,
               scratch+(out.y-src.y+y)*src.w+out.x-src.x,out.w*sizeof(*scratch));
    return 1;
}

/* Direct panels have no previous client surface to diff. A framed
 * client's bounding box may also include a large unchanged gap, e.g.
 * between text and a status line. Compare against the last clean scene,
 * never against device memory or the presentation-only guide. */
static void present_changes(compositor_t *c, glyph_rect_t r)
{
    for (int y = 0; y < r.h; ++y) {
        const uint32_t *old = scratch+y*r.w;
        const uint32_t *row = c->back.buf + (r.y+y)*c->back.pitch+r.x;
        int left = 0, right = r.w;
#ifdef __SSE2__
        while (left+4 <= right) {
            __m128i a = _mm_loadu_si128((const __m128i *)(row+left));
            __m128i b = _mm_loadu_si128((const __m128i *)(old+left));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(a,b)) != 0xffff) break;
            left += 4;
        }
#endif
        while (left < right && old[left] == row[left]) ++left;
        if (left == right) continue;
        while (old[right-1] == row[right-1]) --right;
        present(c,(glyph_rect_t){r.x+left,r.y+y,right-left,1});
    }
}

/* A valid legacy title strip means the client used no frost key last
 * frame. A newly introduced key needs the regular full-pane capture. */
static int new_key(glyph_window_t *w, glyph_rect_t local)
{
    uint32_t key = w->priv ? C_TERM_BG : C_SHADOW;
    for (int y = local.y; y < local.y+local.h; ++y) {
        const uint32_t *row = w->surface.buf + y*w->surface.pitch;
        for (int x = local.x; x < local.x+local.w; ++x)
            if (row[x] == key) return 1;
    }
    return 0;
}

/* Outside the arcs a cached material completely replaces the pixels
 * below it. Transparent panel holes and uncached legacy keys do not. */
static int covers(compositor_t *c, glyph_window_t *w, glyph_rect_t r)
{
    if (w->chromeless && (!w->glass_pixels || !w->on_key)) return 0;
    if (!w->glass_pixels && w->frosted && g_glyph_theme.glass != GLYPH_SOLID &&
        (c->disable_software_blur || !w->blur_cache_valid)) return 0;
    int dx = min(r.x-w->x,w->x+w->surf_w-r.x-r.w);
    int dy = min(r.y-w->y,w->y+w->surf_h-r.y-r.h);
    return min(dx,dy) >= 0 && max(dx,dy) >= (w->chromeless ? R_MD : R_LG);
}

/* Stable stack only. Walk damage upwards, expanding through glass, then
 * reconstruct just the affected rectangle bottom-up. Keep read-only blur
 * halos out of both the next pane's damage and the framebuffer write.
 * Return -1 before drawing if a full-stack rebuild is required. */
static int repair(compositor_t *c, glyph_window_t *under, const glyph_rect_t *band)
{
    glyph_rect_t patch[MAX_WINDOWS] = {0}, changed = {0}, samples = {0};
    int first_sample = c->nwindows, last_change = -1;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (!w->visible || !w->presented) continue;
        glyph_rect_t box = {w->x,w->y,w->surf_w,w->surf_h};
        glyph_rect_t clip = intersect(box,screen(c));
        if (glyph_rect_empty(clip)) continue;
        glyph_rect_t local = intersect(band && w->has_dirty ? *band : w->dirty_rect,
                                       (glyph_rect_t){0,0,box.w,box.h});
        if (w->frosted && !c->disable_software_blur && g_glyph_theme.glass != GLYPH_SOLID) {
            glyph_rect_t pane = {w->blur_cache_x,w->blur_cache_y,w->blur_cache_w,w->blur_cache_h};
            if (!w->blur_cache_valid || pane.x != clip.x || pane.y != clip.y ||
                pane.w != clip.w || pane.h > clip.h) return -1;
            if (pane.h < clip.h && (w->glass_pixels || w->chromeless ||
                (w->has_dirty && new_key(w,local)))) return -1;
            glyph_rect_t hit = intersect(changed,pane);
            if (!glyph_rect_empty(hit)) {
                patch[i] = halo(hit,pane);
                glyph_rect_t src = halo(patch[i],pane);
                if ((size_t)src.w*src.h > PATCH_PIXELS) return -1;
                samples = glyph_rect_union(samples,src);
                changed = glyph_rect_union(changed,patch[i]);
                first_sample = min(first_sample,i);
            }
        }
        if (!w->has_dirty || glyph_rect_empty(local)) continue;
        local.x += w->x;
        local.y += w->y;
        /* A whole framed window also signals new focus, shadow, or a
         * deferred first presentation. Client-only damage excludes chrome. */
        if (!w->chromeless && local.w == box.w && local.h == box.h)
            local = comp_window_bounds(w);
        changed = glyph_rect_union(changed,intersect(local,screen(c)));
        last_change = i;
    }
    if (glyph_rect_empty(changed)) return 0;
    glyph_rect_t area = glyph_rect_union(samples,changed);
    int first = first_sample-1;
    for (; first >= 0; --first) {
        glyph_window_t *w = c->windows[first];
        if (w->visible && w->presented && covers(c,w,area)) break;
    }
    if (first > last_change) return 0; /* occluded; the client surface is up to date */
    glyph_window_t *source = c->windows[last_change];
    int client = source->dirty_rect.w < source->surf_w || source->dirty_rect.h < source->surf_h;
    int sparse = first_sample == c->nwindows && area.w <= PATCH_PIXELS &&
                 (source->blit_src || (client && (size_t)area.w*area.h > PATCH_PIXELS));
    int rows = sparse ? PATCH_PIXELS/area.w : area.h;
    for (int y = area.y; y < area.y+area.h; y += rows) {
        glyph_rect_t tile = {area.x,y,area.w,min(rows,area.y+area.h-y)};
        if (sparse)
            for (int dy = 0; dy < tile.h; ++dy)
                memcpy(scratch+dy*tile.w,c->back.buf+(y+dy)*c->back.pitch+tile.x,
                       tile.w*sizeof(*scratch));
        if (first < 0) background(c,tile);
        for (int i = max(0,first); i < c->nwindows; ++i) {
            glyph_window_t *w = c->windows[i];
            if (!w->visible || !w->presented || !glyph_rect_intersects(tile,comp_window_bounds(w)))
                continue;
            if (patch[i].w && !patch_glass(c,w,patch[i])) {
                c->full_redraw = 1; /* discard the incomplete repair, including its read halo */
                return -1;
            }
            paint_window(c,w,under == w ? comp_control_at(w,c->cursor_x,c->cursor_y) : CONTROL_NONE,
                         tile,1);
        }
        if (sparse) present_changes(c,tile);
    }
    if (!sparse) present(c,changed);
    return 1;
}

static void guide_edges(compositor_t *c, glyph_rect_t r, int stroke, int restore)
{
    glyph_rect_t edges[] = {
        {r.x,r.y,r.w,stroke}, {r.x,r.y+r.h-stroke,r.w,stroke},
        {r.x,r.y,stroke,r.h}, {r.x+r.w-stroke,r.y,stroke,r.h}
    };
    for (int i = 0; i < 4; ++i) {
        if (restore) present(c,edges[i]);
        else comp_fb_damage(c,edges[i]);
    }
}

/* Like the cursor, the frame guide is a presentation layer. The clean
 * scene is already in back: restore four strips and a badge from there,
 * never invalidate a glass pane or repaint the client for an arrow key. */
static void present_guide(compositor_t *c)
{
    int scale = comp_scale_quarters(c->fb.w,c->fb.h);
    int stroke = 2 + scale/2;
    glyph_rect_t r = c->last_outline;
    if (r.w) {
        guide_edges(c,r,stroke,1);
        c->last_outline = (glyph_rect_t){0};
    }
    if (c->last_badge.w) present(c,c->last_badge);
    c->last_badge = (glyph_rect_t){0};
    c->preview_dirty = 0;
    surface_t *s = &c->fb;
    if (c->frame == FRAME_DESKS) return;
    if (!c->frame && !c->resizing) {
        /* On a keyboard or dock switch, briefly underline the new title.
         * Only this thin strip changes, not the window or its backdrop. */
        glyph_window_t *w = c->focused;
        if (!c->focus_glow || !w || w->surf_w <= 32) return;
        r = (glyph_rect_t){w->x+16,w->y+GLYPH_TITLEBAR_HEIGHT-3,w->surf_w-32,3};
        for (int i = c->nwindows-1; i >= 0 && c->windows[i] != w; --i) {
            glyph_window_t *above = c->windows[i];
            glyph_rect_t box = {above->x,above->y,above->surf_w,above->surf_h};
            if (above->visible && above->presented && glyph_rect_intersects(box,r)) return;
        }
        c->last_badge = comp_fb_damage(c,r);
        uint32_t color = glyph_theme_night_light() ? warm_color(THEME_ACCENT) : THEME_ACCENT;
        draw_blend_rect(s,r.x,r.y,r.w,r.h,color,c->focus_glow*230/256);
        return;
    }
    glyph_ui_t ui = {0};
    glyph_ui_begin(&ui,s,s->w);
    uint32_t ink = ui.colors.ink, bg = ui.colors.canvas, accent = ui.colors.accent;
    if (glyph_theme_night_light()) {
        ink = warm_color(ink);
        bg = warm_color(bg);
        accent = warm_color(accent);
    }
    r = c->last_outline = c->preview;
    guide_edges(c,r,stroke,0);
    for (int i = 0; i < stroke && 2*i < min(r.w,r.h); ++i)
        draw_rect(s,r.x+i,r.y+i,r.w-2*i,r.h-2*i,i == 0 || i == stroke-1 ? bg : accent);

    char title[96], keys[96] = "";
    int cw = r.w-2*GLYPH_BORDER_WIDTH, ch = r.h-2*GLYPH_BORDER_WIDTH-GLYPH_TITLEBAR_HEIGHT;
    int font = 17*scale/4, small = 15*scale/4;
    if (c->frame) {
        int move = c->frame == FRAME_MOVE;
        snprintf(title,sizeof(title),"%s    %d%s%d     ·     Arrows  %d px",
                 move ? "Move" : "Resize",move ? r.x : cw,move ? ", " : " × ",
                 move ? r.y : ch,comp_frame_step(c));
        const char *tab = !c->focused->resizable ? "" : move ? "Tab  Resize     " : "Tab  Move     ";
        snprintf(keys,sizeof(keys),"Space  %s     %sEnter  Apply     Esc  Cancel",
                 c->fine ? "Normal" : "Fine",tab);
    } else snprintf(title,sizeof(title),"%d × %d",cw,ch);
    int width = max(glyph_label_width(title,font),glyph_label_width(keys,small)) + 10*scale;
    width = min(width,s->w);
    int height = (c->frame ? 17 : 9)*scale;
    int x = c->frame ? r.x+(r.w-width)/2 : r.x+r.w-width-18;
    int y = c->frame ? r.y+(r.h-height)/2 : r.y+r.h-height-24;
    glyph_rect_t b = {max(0,min(x,s->w-width)),max(0,min(y,s->h-height)),width,height};
    c->last_badge = comp_fb_damage(c,b);
    glyph_ui_box(&ui,b,4*scale,bg);
    glyph_ui_outline(&ui,b,4*scale,scale/4,accent);
    if (c->frame) {
        glyph_ui_text(&ui,(glyph_rect_t){b.x,b.y+8*scale,b.w,7*scale},small,GLYPH_CENTER,keys,ink);
        b.y += scale;
        b.h = 8*scale;
    }
    glyph_ui_heading(&ui,b,font,GLYPH_CENTER,title,accent);
}

static int repaint_stack(compositor_t *c, glyph_window_t *under)
{
    enum paint_area paint[MAX_WINDOWS] = {0};
    collect_damage(c,paint);
    if (!c->ndirty) return 0;
    for (int i = 0; i < c->ndirty; ++i)
        background(c,c->dirty_rects[i]);
    if (c->dawn_started) {
        unsigned elapsed = now_ms()-c->dawn_started;
        if (c->from_greeter) draw_horizon_shade(&c->back,elapsed);
        else draw_sunrise(&c->back,&c->back,elapsed);
    }
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (c->motion.image.buf && c->motion.slot == i) {
            paint_motion(c);
            if (c->motion.gid == w->gid) continue;
        }
        if (paint[i] == SKIP) continue;
        int clipped = paint[i] == CLIPPED;
        paint_window(c,w,under == w ? comp_control_at(w,c->cursor_x,c->cursor_y) : CONTROL_NONE,
                     clipped ? c->dirty_rects[0] : screen(c),clipped);
    }
    if (c->motion.image.buf && c->motion.slot >= c->nwindows) paint_motion(c);
    overlays(c);
    for (int i = 0; i < c->ndirty; ++i)
        present(c,c->dirty_rects[i]);
    c->ndirty = c->full_redraw = c->repaint = 0;
    return 1;
}

/* Never depend on a borrowed window pointer or keep a hint across two
 * DAMAGE notifications. Competing changes take the usual union path. */
glyph_rect_t comp_snapshot(compositor_t *c, glyph_window_t *w, const uint32_t *shared)
{
    c->band_gid = 0;
    if (w->has_dirty) return client_snapshot(w,shared);
    glyph_rect_t r = snapshot_bands(w,shared,c->bands);
    if (c->bands[0].h) c->band_gid = w->gid;
    return r;
}

static int repair_bands(compositor_t *c, glyph_window_t *under, glyph_window_t *w)
{
    if (!w || !c->band_gid || c->band_gid != w->gid) return repair(c,under,NULL);
    glyph_rect_t whole = w->dirty_rect, both = glyph_rect_union(c->bands[0],c->bands[1]);
    /* Chrome/focus damage since the snapshot expands the union. */
    if (whole.x != both.x || whole.y != both.y || whole.w != both.w || whole.h != both.h)
        return repair(c,under,NULL);
    /* Never change w->dirty_rect: if either band needs a full rebuild,
     * repaint_stack still sees all the damage. */
    int a = repair(c,under,&c->bands[0]);
    if (a < 0) return -1;
    int b = repair(c,under,&c->bands[1]);
    return b < 0 ? -1 : (a || b);
}

int comp_composite(compositor_t *c)
{
    glyph_window_t *single = NULL;
    int dirty = 0, moving = 0;
    for (int i = 0; i < c->nwindows; ++i) {
        glyph_window_t *w = c->windows[i];
        if (!w->visible || !w->presented) continue;
        moving |= w->anim;
        if (!w->has_dirty) continue;
        /* Consume a client update even when covered: later raises and
         * Overview sample this retained surface. The copy may also narrow
         * the dirty rect before we decide what actually needs painting. */
        if (w->on_render && !w->blit_src) w->on_render(w);
        if (glyph_rect_empty(w->dirty_rect)) w->has_dirty = 0;
        if (w->has_dirty) {
            single = dirty ? NULL : w;
            dirty = 1;
        }
    }
    /* A client update between ticks must include the current animation
     * layers. Do not request another paint when the scene is idle. */
    if (dirty || moving || c->ndirty || c->repaint) {
        if (c->dawn_started) c->full_redraw = 1;
        if (c->shot_flash || c->desk_ease) c->repaint = 1;
        if (c->motion.image.buf) damage_motion(c);
    }
    int stable = !moving && !c->ndirty && !c->full_redraw && !c->repaint;
    int painted = 0;
    if (dirty || !stable) {
        glyph_window_t *under = comp_window_at(c,c->cursor_x,c->cursor_y);
        painted = -1;
        if (stable && !c->dragging && !c->selecting && c->snap == SNAP_NONE && !c->dnd_active &&
            !switcher_active() && !studio_active() && !c->level_visible && c->frame != FRAME_DESKS)
            painted = repair_bands(c,under,single);
        if (painted < 0) painted = repaint_stack(c,under);
        for (int i = 0; i < c->nwindows; ++i) {
            glyph_window_t *w = c->windows[i];
            if (!w->visible || !w->presented || !w->has_dirty) continue;
            w->has_dirty = 0;
            w->dirty_rect = (glyph_rect_t){0};
        }
    }
    c->band_gid = 0;
    /* The thumbnail is opaque display content. Keep it out of the clean
     * scene, including glass samples and the sparse client repair path. */
    if (c->last_thumb.w && !c->shot_thumb.buf) {
        present(c,c->last_thumb);
        c->last_thumb = (glyph_rect_t){0};
        painted = 1;
    }
    if (c->preview_dirty || (painted && (c->last_outline.w || c->last_badge.w))) {
        present_guide(c);
        painted = 1;
    }
    if (painted && c->shot_thumb.buf) {
        surface_t *t = &c->shot_thumb;
        int x = c->fb.w-t->w-18, y = 18;
        glyph_rect_t r = {x-4,y-4,t->w+8,t->h+8};
        draw_fill_rect(&c->fb,r.x,r.y,r.w,r.h,0x00101010);
        draw_rect(&c->fb,r.x,r.y,r.w,r.h,0x00ffffff);
        draw_blit(&c->fb,x,y,t->buf,t->w,t->h);
        c->last_thumb = comp_fb_damage(c,r);
    }
    return painted;
}
