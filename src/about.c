/* Welcome and system information share one window, including its dock entry. */
#include "about.h"
#include "switcher.h"
#include <apps.h>
#include <controls.h>
#include <icons.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

enum { WIDTH = 456, HEIGHT = 424, HEADER = 86, ROW = 44, PAD = 22 };
enum { SEARCH, WINDOWS, SETTINGS, INSTALL, DETAILS, TOOLS };
static const struct { const char *label, *icon; } actions[] = {
    [SEARCH]   = { "Find apps and windows", "applications" },
    [WINDOWS]  = { "Switch windows", NULL },
    [SETTINGS] = { "Personalize your desktop", "settings" },
    [INSTALL]  = { "Install LoricaOS", "gui-installer" },
    [TOOLS]    = { "Developer Tools", "developer-tools" },
    [DETAILS]  = { "System information", "LoricaOS" }
};

static struct {
    compositor_t *comp;
    glyph_window_t *window;
    int welcome, live, tools, selected, pressed;
    char version[48], cpu[64], memory[48], display[48];
} panel;

static void system_info(void)
{
    FILE *f = fopen("/etc/lorica-version", "r");
    char ver[24];
    if (f && fgets(ver, sizeof(ver), f)) {
        ver[strcspn(ver, "\r\n")] = 0;
        snprintf(panel.version, sizeof(panel.version), "Version %s", ver);
    } else {
        strcpy(panel.version, "LoricaOS");
    }
    if (f) fclose(f);

    struct utsname u;
    snprintf(panel.cpu, sizeof(panel.cpu), "%.48s", uname(&u) == 0 ? u.machine : "Unknown");
    strcpy(panel.memory, "Unknown");
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        long kb;
        int cpus;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "MemTotal: %ld", &kb) == 1)
                snprintf(panel.memory, sizeof(panel.memory), "%ld MB", kb / 1024);
            if (sscanf(line, "CPUs: %d", &cpus) == 1 && cpus > 0)
                snprintf(panel.cpu, sizeof(panel.cpu), "%d core%s", cpus, cpus == 1 ? "" : "s");
        }
        fclose(f);
    }
    snprintf(panel.display, sizeof(panel.display), "%d x %d", panel.comp->fb.w, panel.comp->fb.h);
}

static int rows(void)
{
    return panel.welcome ? (panel.live || panel.tools ? 5 : 4) : 1;
}

static int action(int row)
{
    if (!panel.welcome || (!panel.live && row == INSTALL)) return DETAILS;
    if (panel.tools && row == DETAILS) return TOOLS;
    return row;
}

static int row_y(int row)
{
    return panel.welcome ? HEADER + row * ROW : HEIGHT - ROW - 12;
}

static glyph_rect_t row_rect(int row)
{
    return (glyph_rect_t){12,row_y(row),WIDTH-24,ROW-2};
}

static void draw_action(glyph_ui_t *ui, int row)
{
    int y = row_y(row), a = action(row);
    int active = panel.selected == row;
    glyph_colors_t p = ui->colors;
    glyph_rect_t r = row_rect(row);
    if (active) {
        glyph_ui_box(ui,r,12,p.tint);
        glyph_ui_outline(ui,r,12,panel.pressed == row ? 3 : 2,p.accent);
    }
    if (!panel.welcome || a == WINDOWS) {
        glyph_ui_symbol(ui,(glyph_rect_t){PAD+4,y+7,29,29},
                        panel.welcome ? GLYPH_WINDOW : GLYPH_BACK,p.accent);
    } else {
        glyph_icon_draw(ui->surface,actions[a].icon,actions[a].label,
                        glyph_px(ui,PAD+2),glyph_px(ui,y+4),glyph_px(ui,34));
    }
    glyph_ui_heading(ui,(glyph_rect_t){PAD+50,y,WIDTH-2*PAD-174,ROW-2},18,GLYPH_LEFT,
                     panel.welcome ? actions[a].label : "Back to Welcome",p.ink);
    const char *hint = a == SEARCH ? "Alt + Space" : a == WINDOWS ? "Alt + `" :
                       a == INSTALL ? "Ctrl Alt I" : NULL;
    if (hint) {
        int w = glyph_ui_width(ui,15,hint)+20;
        glyph_rect_t cap = {WIDTH-PAD-w-5,y+8,w,26};
        glyph_ui_box(ui,cap,7,p.recessed);
        glyph_ui_text(ui,cap,15,GLYPH_CENTER,hint,p.muted);
    } else if (panel.welcome)
        glyph_ui_symbol(ui,(glyph_rect_t){WIDTH-PAD-28,y+13,20,20},GLYPH_NEXT,p.muted);
}

static void render(glyph_window_t *w)
{
    surface_t body = w->surface;
    body.buf += (GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH) * body.pitch + GLYPH_BORDER_WIDTH;
    body.w = w->client_w;
    body.h = w->client_h;
    glyph_ui_t ui = {0};
    glyph_ui_begin_glass(&ui,&body,WIDTH);
    glyph_colors_t p = ui.colors;
    draw_fill_rect(&body,0,0,body.w,body.h,p.canvas);
    draw_gradient_v(&body,0,0,body.w,glyph_px(&ui,HEADER),p.tint,p.canvas);
    glyph_ui_heading(&ui,(glyph_rect_t){PAD+4,13,WIDTH-130,43},34,GLYPH_LEFT,
                     panel.welcome ? "Welcome to LoricaOS" : "About LoricaOS",p.ink);
    char sub[80];
    snprintf(sub,sizeof(sub),"%s%s",panel.version,panel.live ? "   ·   Live session" : "");
    glyph_ui_text(&ui,(glyph_rect_t){PAD+5,55,WIDTH-130,22},16,GLYPH_LEFT,sub,p.muted);
    glyph_icon_draw(&body,"LoricaOS","LoricaOS",glyph_px(&ui,WIDTH-88),glyph_px(&ui,14),glyph_px(&ui,64));

    if (panel.welcome) {
        int y = HEIGHT-86;
        if (!panel.live && !panel.tools)
            glyph_ui_text(&ui,(glyph_rect_t){PAD+4,y-68,WIDTH-2*PAD,32},15,GLYPH_LEFT,
                          "Drag a title to either side to tile. Alt + 0 restores it.",p.muted);
        glyph_ui_text(&ui,(glyph_rect_t){PAD+4,y-32,WIDTH-2*PAD,28},15,GLYPH_LEFT,
                      "Alt G  Move     Alt R  Resize     Alt N / P  Cycle windows",p.muted);
        glyph_ui_box(&ui,(glyph_rect_t){14,y,WIDTH-28,74},13,p.raised);
        glyph_ui_symbol(&ui,(glyph_rect_t){25,y+12,24,24},GLYPH_WARNING,THEME_WARN);
        glyph_ui_heading(&ui,(glyph_rect_t){60,y+6,WIDTH-82,23},16,GLYPH_LEFT,"Early release",p.ink);
        glyph_ui_text(&ui,(glyph_rect_t){60,y+28,WIDTH-82,19},15,GLYPH_LEFT,
                      "The kernel may contain exploitable flaws.",p.muted);
        glyph_ui_text(&ui,(glyph_rect_t){60,y+47,WIDTH-82,19},15,GLYPH_LEFT,
                      "Keep sensitive data off this system.",p.muted);
    } else {
        const char *labels[] = { "Processor", "Memory", "Display" };
        const char *values[] = { panel.cpu, panel.memory, panel.display };
        glyph_ui_box(&ui,(glyph_rect_t){14,HEADER,WIDTH-28,144},14,p.raised);
        for (int i = 0; i < 3; ++i) {
            int y = HEADER + i*48;
            if (i) glyph_ui_box(&ui,(glyph_rect_t){30,y,WIDTH-60,1},0,p.line);
            glyph_ui_text(&ui,(glyph_rect_t){30,y,125,48},17,GLYPH_LEFT,labels[i],p.muted);
            glyph_ui_heading(&ui,(glyph_rect_t){160,y,WIDTH-190,48},18,GLYPH_RIGHT,values[i],p.ink);
        }
        glyph_ui_heading(&ui,(glyph_rect_t){26,258,WIDTH-52,28},19,GLYPH_LEFT,"The LoricaOS project",p.ink);
        glyph_ui_text(&ui,(glyph_rect_t){26,289,WIDTH-52,24},16,GLYPH_LEFT,"github.com/LoricaOS",p.muted);
        glyph_ui_text(&ui,(glyph_rect_t){26,315,WIDTH-52,24},15,GLYPH_LEFT,
                      "Made with models from OpenAI and Anthropic",p.muted);
    }
    for (int i = 0; i < rows(); ++i) draw_action(&ui, i);
}

static void close_panel(glyph_window_t *w)
{
    panel.window = NULL;
    comp_remove_window(panel.comp, w);
}

static void activate(int row)
{
    if (row < 0 || row >= rows()) return;
    int a = action(row);
    if (a == DETAILS) {
        panel.welcome = !panel.welcome;
        panel.selected = 0;
        panel.pressed = -1;
        glyph_window_mark_all_dirty(panel.window);
    } else {
        close_panel(panel.window);
        if (a == SEARCH) switcher_open(panel.comp);
        else if (a == WINDOWS) switcher_windows(panel.comp);
        else comp_invoke(panel.comp, actions[a].icon);
    }
}

static int row_at(int x, int y)
{
    x -= GLYPH_BORDER_WIDTH;
    y -= GLYPH_TITLEBAR_HEIGHT + GLYPH_BORDER_WIDTH;
    surface_t body = {.w=panel.window->client_w};
    glyph_ui_t ui = {.width=WIDTH,.surface=&body};
    for (int i = 0; i < rows(); ++i) {
        glyph_rect_t r = glyph_pixels(&ui,row_rect(i));
        if (x >= r.x && x < r.x+r.w && y >= r.y && y < r.y+r.h) return i;
    }
    return -1;
}

static void move(glyph_window_t *w, int x, int y)
{
    int row = row_at(x, y);
    if (row < 0 || panel.selected == row) return;
    panel.selected = row;
    glyph_window_mark_all_dirty(w);
}

static void down(glyph_window_t *w, int x, int y)
{
    panel.pressed = row_at(x, y);
    if (panel.pressed >= 0) panel.selected = panel.pressed;
    glyph_window_mark_all_dirty(w);
}

static void up(glyph_window_t *w, int x, int y)
{
    int row = panel.pressed;
    panel.pressed = -1;
    glyph_window_mark_all_dirty(w);
    if (row == row_at(x, y)) activate(row);
}

static void key(glyph_window_t *w, char ch)
{
    switch ((unsigned char)ch) {
    case 27: close_panel(w); return;
    case '\n': case '\r': case ' ': activate(panel.selected); return;
    case 0xf1: panel.selected = panel.selected <= 0 ? rows() - 1 : panel.selected - 1; break;
    case 0xf2: case '\t': panel.selected = (panel.selected + 1) % rows(); break;
    default: return;
    }
    glyph_window_mark_all_dirty(w);
}

void about_show(compositor_t *c, int welcome)
{
    panel.comp = c;
    panel.welcome = welcome;
    panel.selected = 0;
    panel.pressed = -1;
    glyph_app_t installer;
    panel.live = glyph_apps_find("gui-installer", &installer);
    panel.tools = !panel.live && glyph_apps_find("developer-tools", &installer);
    system_info();
    if (panel.window) {
        comp_activate_window(c, panel.window->gid);
        glyph_window_mark_all_dirty(panel.window);
        return;
    }
    int width = WIDTH, height = HEIGHT;
    comp_adapt_size(c,&width,&height);
    glyph_window_t *w = glyph_window_create("LoricaOS", width, height);
    if (!w) return;
    w->on_render = render;
    w->on_close = close_panel;
    w->on_mouse_down = down;
    w->on_mouse_move = move;
    w->on_mouse_up = up;
    w->on_key = key;
    w->glass_pixels = 1;
    comp_place_window(c, w, 0);
    if (welcome && c->fb.w >= 900) w->x = c->fb.w / 9;
    if (!comp_add_window(c, w)) { glyph_window_destroy(w); return; }
    panel.window = w;
}
