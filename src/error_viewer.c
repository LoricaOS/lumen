/* Built-in desktop failure log. Vigil appends managed-service failures to
 * /run/vigil-errors.log; Lumen also reports failures from its own launch path. */
#include "error_viewer.h"

#include <fcntl.h>
#include <font.h>
#include <glyph.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ERROR_LOG_PATH "/run/vigil-errors.log"
#define ERROR_LOG_MAX  4096
enum { VIEW_W = 620, VIEW_H = 320 };

static char s_log[ERROR_LOG_MAX];
static size_t s_log_len;
static size_t s_file_seen;
static glyph_window_t *s_window;
static compositor_t *s_comp;
static time_t s_last_poll;

static void
viewer_close(glyph_window_t *win)
{
    s_window = NULL;
    comp_remove_window(s_comp, win);
}

static void
viewer_key(glyph_window_t *win, char key)
{
    if (key == 27) viewer_close(win);
    else if (key == 12 && s_comp->launches.count) { /* Ctrl+L */
        glyph_failures_clear(&s_comp->launches);
        if (!s_log_len) viewer_close(win);
        else glyph_window_mark_all_dirty(win);
    }
}

static void
viewer_render(glyph_window_t *win)
{
    surface_t *s = &win->surface;
    int width = win->client_w;
    int x = GLYPH_BORDER_WIDTH + 20*width/VIEW_W;
    int y = GLYPH_BORDER_WIDTH + GLYPH_TITLEBAR_HEIGHT + 18*width/VIEW_W;
    int bottom = y + win->client_h - 24*width/VIEW_W;
    int font = 13*width/VIEW_W;

    draw_fill_rect(s, GLYPH_BORDER_WIDTH,
                   GLYPH_BORDER_WIDTH + GLYPH_TITLEBAR_HEIGHT,
                   win->client_w, win->client_h, glyph_glass(THEME_SURFACE, GLYPH_GLASS_BODY));
    if (g_font_ui) {
        font_draw_text(s, g_font_ui, 17*width/VIEW_W, x, y,
                       "A desktop component failed", THEME_WARN);
        font_draw_text(s, g_font_ui, font, x, y + 26*width/VIEW_W,
                       s_comp->launches.count ? "Esc dismisses · Ctrl+L clears this desktop's app failures" :
                       "Esc dismisses · Service history stays with Vigil", glyph_glass_muted());
    }
    y += 62*width/VIEW_W;

    /* Read app history from the parent ledger, never from service text.
     * Dismissal retains the snapshot; clearing it leaves Vigil untouched. */
    int line_h = 18*width/VIEW_W;
    if (line_h <= 0 || y >= bottom) return;
    int max_lines = (bottom - y) / line_h;
    int available = s_log_len ? max_lines / 2 : max_lines;
    int count = (int)s_comp->launches.count;
    for (int i = count > available ? count - available : 0; i < count; ++i) {
        const glyph_failure_t *f = &s_comp->launches.failures[i];
        char line[112];
        snprintf(line,sizeof(line),"App · %s: %s %d",f->app,f->reason,f->number);
        if (!strcmp(f->app,"gui-installer") && strcmp(f->reason,"start"))
            strcpy(line,!strcmp(f->reason,"exit") && f->number == 1 ?
                   "Setup: Check the live admin password and reopen Setup to try again." :
                   "Setup: Installer stopped unexpectedly. Check the disk before booting it.");
        if (g_font_mono) font_draw_text(s,g_font_mono,font,x,y,line,THEME_TEXT);
        else draw_text_t(s,x,y,line,THEME_TEXT);
        y += line_h;
    }
    max_lines = (bottom - y) / line_h;
    const char *lines[16];
    int nlines = 0;
    const char *p = s_log;
    while (*p) {
        if (nlines == (int)(sizeof(lines) / sizeof(lines[0]))) {
            memmove(lines, lines + 1, sizeof(lines) - sizeof(lines[0]));
            nlines--;
        }
        lines[nlines++] = p;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    int first = nlines > max_lines ? nlines - max_lines : 0;
    for (int i = first; i < nlines; i++) {
        char line[96];
        size_t len = strcspn(lines[i], "\n");
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, lines[i], len);
        line[len] = '\0';
        if (g_font_mono)
            font_draw_text(s, g_font_mono, font, x, y, line, THEME_TEXT);
        else
            draw_text_t(s, x, y, line, THEME_TEXT);
        y += line_h;
    }
}

static void
show_viewer(compositor_t *comp)
{
    if (!s_window) {
        int width = VIEW_W, height = VIEW_H;
        comp_adapt_size(comp,&width,&height);
        s_window = glyph_window_create("Error Viewer", width, height);
        if (!s_window) return;
        s_window->on_render = viewer_render;
        s_window->on_close = viewer_close;
        s_window->on_key = viewer_key;
        s_window->glass_pixels = 1;
        comp_place_window(comp, s_window, 0);
        s_comp = comp;
        if (!comp_add_window(comp, s_window)) {
            glyph_window_destroy(s_window);
            s_window = NULL;
            return;
        }
        comp_play_sound("error");
    } else {
        comp_activate_window(comp, s_window->gid);
    }
    glyph_window_mark_all_dirty(s_window);
    comp->full_redraw = 1;
}

void
error_viewer_report(compositor_t *comp, const char *component, const char *detail)
{
    char line[256];
    int n = snprintf(line, sizeof(line), "%s: %s\n",
                     component ? component : "desktop",
                     detail ? detail : "unknown failure");
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    if (len >= ERROR_LOG_MAX) return;
    if (s_log_len + len >= ERROR_LOG_MAX) {
        size_t drop = s_log_len + len - ERROR_LOG_MAX + 1;
        memmove(s_log, s_log + drop, s_log_len - drop);
        s_log_len -= drop;
    }
    memcpy(s_log + s_log_len, line, len);
    s_log_len += len;
    s_log[s_log_len] = '\0';
    dprintf(2, "[LUMEN-ERROR] %s", line);
    show_viewer(comp);
}

void
error_viewer_app(compositor_t *comp, const glyph_failure_t *failure)
{
    if (failure) show_viewer(comp);
}

void
error_viewer_poll(compositor_t *comp)
{
    time_t now = time(NULL);
    if (now == s_last_poll) return;
    s_last_poll = now;

    int fd = open(ERROR_LOG_PATH, O_RDONLY);
    if (fd < 0) return;
    char buf[ERROR_LOG_MAX];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    size_t total = (size_t)n;
    if (total < s_file_seen) s_file_seen = 0;
    if (total == s_file_seen) return;
    buf[total] = '\0';
    error_viewer_report(comp, "Vigil", buf + s_file_seen);
    s_file_seen = total;
}
