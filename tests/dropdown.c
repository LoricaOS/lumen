/* Keep the real dropdown and glass renderer. No child shell or PTY here. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#define glyph_pty_open_and_spawn fake_pty
#include "../src/terminal.c"
#undef glyph_pty_open_and_spawn

int fake_pty(const char **why, int *pid)
{
    (void)why; (void)pid;
    return open("/dev/null", O_RDWR);
}

static int scale;
int comp_scale_quarters(int width, int height)
{
    (void)width; (void)height;
    return scale;
}

static void check(glyph_window_t *w, const char *text, int local)
{
    surface_t *s = &w->surface;
    size_t bytes = (size_t)s->pitch*s->h*sizeof(*s->buf);
    uint32_t *pixels = malloc(bytes);
    assert(pixels);
    memcpy(pixels, s->buf, bytes);
    if (*text) terminal_write(w, text, (int)strlen(text));
    glyph_rect_t dirty;
    assert(glyph_window_get_dirty_rect(w, &dirty));
    assert(dirty.x == 0 && dirty.w == s->w && dirty.h > 0);
    assert((dirty.h < s->h) == local);
    /* A small damage notification must avoid drawing the header too. */
    if (local) s->buf[0] ^= 0xff;
    w->on_render(w);
    if (local) {
        assert(s->buf[0] == (pixels[0] ^ 0xff));
        s->buf[0] = pixels[0];
        assert(dirty.y > 0 && dirty.y + dirty.h <= s->h);
        for (int y = 0; y < s->h; ++y)
            if (y < dirty.y || y >= dirty.y+dirty.h)
                assert(!memcmp(s->buf+y*s->pitch, pixels+y*s->pitch,
                               s->w*sizeof(*pixels)));
    }
    memcpy(pixels, s->buf, bytes);
    memset(s->buf, 0, bytes);
    glyph_window_mark_all_dirty(w);
    w->on_render(w);
    assert(!memcmp(pixels, s->buf, bytes));
    w->has_dirty = 0;
    free(pixels);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    g_font_ui = font_load(argv[1]);
    g_font_mono = font_load(argv[2]);
    assert(g_font_ui && g_font_mono);
    for (scale = 4; scale <= 8; ++scale) {
        glyph_window_t *w = terminal_create_dropdown(320*scale, 200*scale, NULL);
        assert(w);
        glyph_term_t *term = w->priv;
        assert(term && term->master_fd >= 0);
        /* The two copies must describe the same cursor phase even when
         * a slow host crosses a half-second boundary between renders. */
        glyph_theme_set_term_blink(0);
        glyph_term_set_cursor_blink(term,0);
        glyph_window_mark_all_dirty(w);
        check(w,"first",0);
        check(w," line",1);
        assert(term->cursor_painted && !glyph_term_cursor_changed(term));
        /* No idle dirt while hidden. On reveal the cursor is the only
         * damage, without requesting another animation frame. */
        term->cursor_visible = 0;
        assert(glyph_term_cursor_changed(term));
        assert(!terminal_scroll_tick(w) && !w->has_dirty);
        w->visible = 1;
        assert(!terminal_scroll_tick(w) && w->has_dirty);
        check(w,"",1);
        assert(!term->cursor_painted && !glyph_term_cursor_changed(term));
        assert(!terminal_scroll_tick(w) && !w->has_dirty);
        check(w,".",1);
        term->cursor_visible = 1;
        assert(!terminal_scroll_tick(w) && w->has_dirty);
        check(w,"",1);
        glyph_theme_set_term_cursor(GLYPH_TERM_CURSOR_BEAM);
        assert(!terminal_scroll_tick(w) && w->has_dirty);
        assert(term->cursor_style == GLYPH_TERM_CURSOR_BEAM);
        check(w,"",1);
        glyph_theme_set_term_cursor(GLYPH_TERM_CURSOR_BLOCK);
        assert(!terminal_scroll_tick(w) && w->has_dirty);
        check(w,"!",1);
        check(w,"\r\nsecond",0);
        check(w," row",1);
        for (int i = 0; i < term->rows+3; ++i)
            terminal_write(w,"\r\nBuild",7);
        check(w," ready",0);
        assert(term->history > 0);
        check(w,"!",1);
        check(w,"\033]777;admin;1\007",0);
        assert(w->admin);
        check(w,"\rOk",1);
        check(w,"\033]777;admin;0\007",0);
        assert(!w->admin);
        /* Coalesce input below a selection and while reviewing history. */
        glyph_term_mouse_down(term,term->pad_x,term->pad_y);
        glyph_term_mouse_move(term,term->pad_x+3*term->cell_w,term->pad_y);
        glyph_term_mouse_up(term,term->pad_x+3*term->cell_w,term->pad_y);
        assert(terminal_has_selection(w));
        check(w,"..",0);
        terminal_clear_selection(w);
        check(w,".",0);
        assert(glyph_term_scroll(term,1));
        check(w,"!",0);
        close(term->master_fd);
        glyph_term_destroy(term);
        glyph_window_destroy(w);
    }
    puts("Quick Terminal: PASS (glass, grid edges, history, selection, header, five scales)");
    return 0;
}
