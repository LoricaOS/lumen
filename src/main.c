/* main.c -- Lumen compositor entry point and event loop */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <time.h>
#include <sys/syscall.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <glyph.h>
#include <font.h>
#include <apps.h>
#include <usb_events.h>
#include <idle_power.h>
#include <glyph_cursor.h>
#include "compositor.h"
#include "terminal.h"
#include "about.h"
#include "switcher.h"
#include "studio.h"
#include "projects.h"
#include <controls.h>
#include "error_viewer.h"
#include "lumen_server.h"
#include "pacing.h"
#include <image_load.h>

typedef struct {
    uint64_t addr;
    uint32_t width, height, pitch, bpp;
} fb_info_t;

typedef struct __attribute__((packed)) {
    uint8_t  buttons;
    int16_t  dx;
    int16_t  dy;
    int16_t  scroll;
} mouse_event_t;

static struct termios s_orig_termios;
static int s_input_frozen;
static int s_lock_fd = -1, s_resume_fd = -1;

static uint64_t monotonic_ns(void)
{
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void schedule_frame(frame_clock_t *clock, uint64_t paint_start)
{
    if (!frame_advance(clock,paint_start)) return;
    char snapshot[1024];
    ssize_t n = 0;
    int fd = open("/proc/display", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        n = read(fd,snapshot,sizeof(snapshot));
        close(fd);
    }
    if (n <= 0 || (size_t)n >= sizeof(snapshot)) n = 0;
    snapshot[n] = 0;
    frame_sync(clock,snapshot,monotonic_ns());
    static int reported;
    if (clock->period && !reported) {
        dprintf(2, "[LUMEN] display clock acquired, animation period %llu ns\n",
                (unsigned long long)clock->period);
        reported = 1;
    }
}

static void
restore_terminal(void)
{
    tcsetattr(0, TCSANOW, &s_orig_termios);
}

static int
inherited_fd(const char *arg)
{
    char *end;
    errno = 0;
    long fd = strtol(arg, &end, 10);
    if (errno || *end || fd < 3 || fd > INT32_MAX ||
        fcntl((int)fd,F_SETFD,FD_CLOEXEC) < 0) return -1;
    return (int)fd;
}

/* ---- Wallpaper loading ---- */

/* Our bespoke wallpaper blob: [w:u32][h:u32] then w*h BGRA pixels (little-endian
 * uint32 = 0x00RRGGBB, the framebuffer's layout). Returns 0 on success. */
static int
load_wallpaper_raw(wallpaper_t *wp, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    uint32_t hdr[2];
    ssize_t n = read(fd, hdr, 8);
    if (n != 8 || hdr[0] == 0 || hdr[1] == 0 ||
        hdr[0] > 8192 || hdr[1] > 8192) {
        close(fd);
        return -1;
    }

    uint32_t w = hdr[0], h = hdr[1];
    size_t sz = (size_t)w * h * 4;
    uint32_t *px = malloc(sz);
    if (!px) {
        close(fd);
        return -1;
    }

    /* Read all pixel data (may need multiple reads) */
    size_t total = 0;
    while (total < sz) {
        n = read(fd, (char *)px + total, sz - total);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    close(fd);

    if (total < sz) {
        free(px);
        return -1;
    }

    wp->pixels = px;
    wp->w = w;
    wp->h = h;
    return 0;
}

/* Decode one wallpaper file. .raw uses the bespoke blob above; png/jpg/bmp go
 * through glyph's stb_image loader (both yield 0x00RRGGBB). Returns 0 / -1. */
static int
load_wallpaper_file(wallpaper_t *wp, const char *path)
{
    size_t n = strlen(path);
    if (n >= 4 && strcmp(path + n - 4, ".raw") == 0)
        return load_wallpaper_raw(wp, path);

    glyph_pixbuf_t pb;
    if (glyph_pixbuf_load_file(path, &pb) != 0 || !pb.px)
        return -1;
    wp->pixels = pb.px;               /* take ownership; freed with free() */
    wp->w = (uint32_t)pb.w;
    wp->h = (uint32_t)pb.h;
    return 0;
}

/* Picture presets. Keep only the active print at framebuffer resolution.
 * Gradients don't need an image; user pictures win over automatic styling. */
static void
load_wallpaper(wallpaper_t *wp)
{
    wp->pixels = NULL;
    wp->w = 0;
    wp->h = 0;
    int preset = glyph_theme_wallpaper();
    const char *print = glyph_theme_wallpaper_path(preset, glyph_theme_light());
    if (!print) return;

    /* A missing removable drive or an unreadable image must not prevent
     * login. Never try to open devices or streams as a wallpaper. */
    const char *path = g_glyph_theme.picture;
    if (preset == 0 && *path) {
        struct stat st;
        glyph_pixbuf_t pb;
        if (!lstat(path,&st) && S_ISREG(st.st_mode) &&
            !glyph_pixbuf_load_file(path,&pb)) {
            *wp = (wallpaper_t){pb.px,pb.w,pb.h};
            return;
        }
    }

    if (load_wallpaper_file(wp,print) == 0) return;
    static const char *const cands[] = {
        "/usr/share/wallpaper.png",  "/usr/share/wallpaper.jpg",
        "/usr/share/wallpaper.jpeg", "/usr/share/wallpaper.bmp",
        "/usr/share/wallpaper.raw",
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++)
        if (strcmp(print, cands[i]) && load_wallpaper_file(wp, cands[i]) == 0)
            return;
}

/* ---- Compositor globals (used by the invoke handler) ---- */

static int s_fb_w, s_fb_h;
/* Setup can lose its socket during an in-place reexec. Only its terminal
 * wait releases the singleton, not a window destroy or hangup. */
static uint64_t s_setup_attempt;
static int s_quick_pid;
static int s_unresolved_jobs;

/* ---- Built-in spawners exposed to citadel-dock via LUMEN_OP_INVOKE ---- */

#define SYS_SPAWN 514

/* Keep device I/O and decoding out of the frame loop. The ordinary child
 * reap handles this worker without registering it as a desktop app. */
static pid_t s_sound_pid;

void comp_play_sound(const char *event)
{
    if (!strcmp(event,"screenshot") && lumen_server_shutter()) return;
    if (s_sound_pid > 0) return;
    char *args[] = {"startup-chime", (char *)event, NULL};
    s_sound_pid = syscall(SYS_SPAWN, "/bin/startup-chime", args, NULL, 2, 0);
}

/* Spawn an external Lumen client by absolute path. The child connects
 * back to /run/lumen.sock via the external window protocol. fd 0/1/2
 * are inherited from the compositor's stderr (which is /dev/console),
 * so the child's diag prints reach the serial harness. */
static uint64_t
spawn_external_client(compositor_t *comp, const char *app, const char *path, const char **args)
{
    glyph_launch_t *launch = glyph_launch_begin(&comp->launches,app,path);
    if (!launch) {
        error_viewer_report(comp,"Desktop","Cannot track another application.");
        return 0;
    }
    uint64_t attempt = launch->attempt;
    /* LUMEN_FB_W/H let clients size their first window sensibly (the
     * protocol has no resize op in v1). /bin/terminal uses them to
     * clamp its 80x24 default on small framebuffers. */
    char fbw[32], fbh[32];
    snprintf(fbw, sizeof(fbw), "LUMEN_FB_W=%d", s_fb_w);
    snprintf(fbh, sizeof(fbh), "LUMEN_FB_H=%d", s_fb_h);
    /* Propagate the session's HOME/USER (set by Bastion from the
     * authenticated user's passwd entry) rather than hardcoding root, so a
     * non-root GUI session's apps get the right home (e.g. the editor's
     * default save path). */
    const char *h = getenv("HOME");
    const char *u = getenv("USER");
    char home[288], user[96];
    snprintf(home, sizeof(home), "HOME=%s", (h && h[0]) ? h : "/root");
    snprintf(user, sizeof(user), "USER=%s", (u && u[0]) ? u : "root");
    char *argv[10] = { (char *)path };
    for (int i=0; args && i<8 && args[i]; ++i) argv[i+1]=(char *)args[i];
    char *envp[] = { "PATH=/bin", home, user, fbw, fbh,
                     !strcmp(app,"lantern") ? "LANTERN_INTERACTIVE=1" : NULL, NULL };
    long pid = syscall(SYS_SPAWN, path, argv, envp, 2 /* stderr→/dev/console */, 0);
    int error = errno;
    const glyph_failure_t *failure = glyph_launch_started(&comp->launches,attempt,pid,error);
    if (pid <= 0) {
        error_viewer_app(comp,failure);
        return 0;
    }
    if (!strcmp(app,"gui-installer")) s_setup_attempt = attempt;
    dprintf(2,"[LUMEN] spawned=%s pid=%ld attempt=%llu\n",app,pid,(unsigned long long)attempt);
    return attempt;
}

uint64_t comp_open_args(compositor_t *c,const char *id,const char **args)
{
    glyph_app_t app;
    if (!strcmp(id,"lantern") && !access("/bin/lantern",X_OK))
        return spawn_external_client(c,id,"/bin/lantern",args);
    if (!glyph_apps_find(id,&app)) {
        error_viewer_report(c,"Desktop","This application is not installed.");
        return 0;
    }
    return spawn_external_client(c,app.id,app.exec,args);
}

void studio_saved(compositor_t *c,const char *path)
{
    if (strlen(path)>=256) return;
    lumen_activity_t note={.kind=LUMEN_SHOT};
    strcpy(note.path,path);
    lumen_activity_post(c,&note);
}

void studio_reveal(compositor_t *c,const char *path)
{
    const char *args[]={"--reveal",path,NULL};
    comp_open_args(c,"filemanager",args);
}

/* Keep idle dimming separate from the user's display level. Never change
 * the session state. A key or a button used to wake a black screen is eaten. */
static struct {
    glyph_power_t config;
    glyph_history_t history;
    uint64_t last,polled;
    unsigned before;
    int mode,preview,wait_release;
} idle;

static void idle_show(compositor_t *c,int mode)
{
    if (mode==idle.mode) return;
    if (!idle.mode) idle.before=c->dim;
    c->dim=mode==2 ? 256 : mode==1 && idle.before<176 ? 176 : idle.before;
    idle.mode=mode;
    c->full_redraw=1;
    dprintf(2,"[POWER] %s\n",mode==2 ? "blank" : mode==1 ? "dim" : "wake");
}

static void idle_awake(compositor_t *c)
{
    idle.last=monotonic_ns();
    idle.preview=0;
    idle_show(c,0);
}

static void idle_tick(compositor_t *c)
{
    uint64_t now=monotonic_ns(),seconds=now/1000000000ULL;
    if (s_setup_attempt || c->prev_buttons) { idle_awake(c); return; }
    if (seconds==idle.polled && !idle.preview) return;
    if (seconds!=idle.polled) {
        idle.polled=seconds;
        glyph_charge_t sample=glyph_charge_read(seconds);
        if (glyph_charge_push(&idle.history,sample) &&
            !power_store("power-history",(const char *)&idle.history,sizeof(idle.history)))
            dprintf(2,"[POWER] battery history unavailable\n");
        if (!idle.preview)
            idle_show(c,glyph_idle_level(idle.config,sample.ac,(now-idle.last)/1000000000ULL));
    }
    if (idle.preview) {
        uint64_t elapsed=(now-idle.last)/1000000000ULL;
        idle_show(c,elapsed>=6 ? 2 : elapsed>=3 ? 1 : 0);
    }
}

/* Draw the readback above the dock. The scanout pass dims the display,
 * leaving captured images and the scene's original colors intact. */
static int shown_level, dimming, previous_volume=65;
static uint64_t hide_level;
void comp_levels_draw(compositor_t *c)
{
    if (!c->level_visible) return;
    glyph_ui_t ui={0};
    glyph_ui_begin(&ui,&c->back,comp_ui_width(c));
    int width=ui.width>360 ? 308 : ui.width-28;
    int x=(ui.width-width)/2;
    int y=ui.height-90-WORK_BOTTOM_RESERVE*ui.width/c->fb.w;
    glyph_ui_box(&ui,(glyph_rect_t){x,y,width,74},17,ui.colors.canvas);
    glyph_ui_outline(&ui,(glyph_rect_t){x,y,width,74},17,1,ui.colors.line);
    glyph_ui_symbol(&ui,(glyph_rect_t){x+18,y+12,24,24},
                    dimming?GLYPH_SUN:GLYPH_SPEAKER,ui.colors.accent);
    const char *name=dimming ? "Display dimming" : shown_level ? "Volume" : "Muted";
    glyph_ui_heading(&ui,(glyph_rect_t){x+52,y+8,width-134,32},18,GLYPH_LEFT,name,ui.colors.ink);
    char value[12];
    snprintf(value,sizeof(value),"%d%%",shown_level);
    glyph_ui_text(&ui,(glyph_rect_t){x+width-80,y+8,59,32},17,GLYPH_RIGHT,value,ui.colors.muted);
    glyph_rect_t meter={x+19,y+48,width-38,7};
    glyph_ui_box(&ui,meter,4,ui.colors.line);
    meter.w=meter.w*shown_level/100;
    if (meter.w) glyph_ui_box(&ui,meter,4,ui.colors.accent);
}

static void media_key(compositor_t *c,int code)
{
    if (code==5) { lumen_media_key(); return; }
    dimming=code>=3;
    if (dimming) {
        int amount=(int)c->dim+(code==3 ? 18 : -18);
        c->dim=amount<0 ? 0 : amount>180 ? 180 : amount;
        shown_level=(c->dim*100+128)/256;
    } else {
        glyph_theme_t before=g_glyph_theme;
        glyph_theme_load();
        int volume=g_glyph_theme.media_volume;
        if (volume>0) previous_volume=volume;
        int next=code ? volume+(code==1 ? -5 : 5) : volume ? 0 : previous_volume;
        shown_level=g_glyph_theme.media_volume=next<0 ? 0 : next>100 ? 100 : next;
        int saved=glyph_theme_save();
        g_glyph_theme=before;
        if (!saved) {
            error_viewer_report(c,"Volume","Cannot save the playback level.");
            return;
        }
        g_glyph_theme.media_volume=shown_level;
        lumen_server_theme_changed();
    }
    dprintf(2,"[LEVEL] %s=%d\n",dimming?"dim":"volume",shown_level);
    c->level_visible=1;
    hide_level=monotonic_ns()+1200000000ULL;
    c->full_redraw=1;
}

static int reap_clients(compositor_t *comp, int ending)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1,&status,WNOHANG);
        if (pid < 0 && errno == EINTR) continue;
        if (pid <= 0) return pid < 0 && errno == ECHILD;
        if (pid == s_sound_pid) {
            s_sound_pid = 0;
            continue;
        }
        if (pid == s_quick_pid) {
            s_quick_pid = 0;
            if (!WIFEXITED(status) || WEXITSTATUS(status) == 124) s_unresolved_jobs = 1;
            dprintf(2,"[LUMEN] quick shell reaped pid=%d\n",pid);
            continue;
        }
        glyph_launch_t *child = glyph_launch_child(&comp->launches,pid);
        if (!child || !(WIFEXITED(status) || WIFSIGNALED(status))) continue;
        uint64_t attempt = child->attempt;
        projects_reaped(attempt);
        if (attempt == comp->quit.attempt) switcher_cancel_quit(comp);
        if (child->expected_signal && WIFSIGNALED(status) &&
            WTERMSIG(status) == child->expected_signal)
            dprintf(2,"[LUMEN] forced exit attempt=%llu\n",(unsigned long long)attempt);
        if (attempt == s_setup_attempt) s_setup_attempt = 0;
        if (!strcmp(child->app,"terminal") &&
            (!WIFEXITED(status) || WEXITSTATUS(status) == 124)) s_unresolved_jobs = 1;
        const glyph_failure_t *failure = glyph_launch_waited(&comp->launches,attempt,pid,status);
        dprintf(2,"[LUMEN] reaped pid=%d attempt=%llu\n",pid,(unsigned long long)attempt);
        if (!ending) error_viewer_app(comp,failure);
    }
}

/* Share the logout budget with Bastion and Vigil. This first stage
 * covers only our direct children. Never select by PID or group. */
static int end_clients(compositor_t *comp, glyph_window_t *quick, int reviewed)
{
    struct timespec start, now;
    int timed = !clock_gettime(CLOCK_MONOTONIC,&start);
    lumen_server_disconnect(reviewed);
    if (quick && quick->tag >= 0) close(quick->tag);
    for (;;) {
        if (reap_clients(comp,1)) {
            dprintf(2,"[LUMEN] direct children drained\n");
            if (s_unresolved_jobs) {
                dprintf(2,"[LUMEN] terminal job wait unresolved\n");
                return -1;
            }
            return 0;
        }
        if (!timed || clock_gettime(CLOCK_MONOTONIC,&now) ||
            now.tv_sec - start.tv_sec > 2 ||
            (now.tv_sec - start.tv_sec == 2 && now.tv_nsec >= start.tv_nsec))
            break;
        usleep(10000);
    }
    dprintf(2,"[LUMEN] direct child wait unresolved\n");
    return -1;
}

void
comp_invoke(compositor_t *comp, const char *name)
{
    if (!name || comp->confirmed) return;
    /* Only Bastion may resume this compositor. The shell and hotkey
     * both request a lock, never a display-manager password prompt. */
    if (strcmp(name, "lock") == 0) {
        if (s_input_frozen) return;
        lumen_shell_key(comp,0);
        comp_cancel_frame(comp);
        switcher_cancel_quit(comp);
        if (switcher_active()) switcher_key(comp, 27);
        if (studio_active()) studio_key(comp,27);
        comp_suspend_display(comp);
        s_input_frozen = 1;
        if (s_lock_fd < 0 || write(s_lock_fd,"L",1) != 1) {
            s_input_frozen = 0;
            error_viewer_report(comp, "Bastion", "Could not lock the session.");
            comp->full_redraw = 1;
        } else {
            dprintf(2, "[LUMEN] lock requested\n");
            comp_play_sound("lock");
        }
        return;
    }
    enum session_action action = SESSION_NONE;
    if (!strcmp(name, "sign-out")) action = SESSION_SIGN_OUT;
    /* The new request verbs must not trigger an old compositor's
     * immediate power action. Legacy callers still need confirmation. */
    else if (!strcmp(name, "request-restart") || !strcmp(name, "reboot"))
        action = SESSION_RESTART;
    else if (!strcmp(name, "request-shutdown") || !strcmp(name, "poweroff"))
        action = SESSION_POWER_OFF;
    if (action) {
        if (s_input_frozen || switcher_active()) return;
        if (s_setup_attempt) {
            error_viewer_report(comp, "Setup", "Close Setup before ending the session.");
            return;
        }
        if (!lumen_review_changes(comp)) switcher_confirm(comp, action);
        return;
    }
    if (!strcmp(name,"power-reload") || !strcmp(name,"power-preview")) {
        if (s_input_frozen || s_setup_attempt) return;
        idle_awake(comp);
        idle.config=glyph_power_load();
        idle.preview=!strcmp(name,"power-preview");
        dprintf(2,"[POWER] %s keep-awake=%d\n",idle.preview?"preview":"settings",idle.config.awake);
        return;
    }
    if (!strncmp(name,"usb-busy:",9)) {
        /* Offer leads, never claim these documents necessarily hold an FD.
         * The server has no authority over other users' file handles. */
        char base[48],message[150];
        snprintf(base,sizeof(base),"/mnt/%s",name+9);
        size_t n=strlen(base);
        int apps=0;
        for (int i=0;i<comp->nwindows;i++) {
            const lumen_work_t *w=lumen_window_work(comp->windows[i]);
            if (!project_valid(w)) continue;
            for (unsigned k=0;k<w->count;k++) {
                const char *path=w->paths[k];
                if (w->kind==LUMEN_WORK_TERM && *path=='+') ++path;
                if (!strncmp(path,base,n) && (!path[n] || path[n]=='/'))
                    apps |= 1<<w->kind;
            }
        }
        if (apps) {
            snprintf(message,sizeof(message),"Still in use. Check these windows on %s:%s%s%s",base,
                apps&(1<<LUMEN_WORK_FILES)?" Files":"",
                apps&(1<<LUMEN_WORK_EDITOR)?" Editor":"",
                apps&(1<<LUMEN_WORK_TERM)?" Terminal":"");
            error_viewer_report(comp,"Disk Utility",message);
        }
        return;
    }
    if (!strncmp(name,"usb-mount:usb",13) || !strncmp(name,"usb-eject:usb",13)) {
        char arg[32];
        unsigned slots[8];
        if (name[13]<'0' || name[13]>'7') return;
        unsigned i=name[13]-'0';
        if (glyph_usb_events(slots) || !slots[i]) {
            error_viewer_report(comp,"USB","The drive has disconnected. Refresh and retry.");
            return;
        }
        snprintf(arg,sizeof(arg),"%.14s:%u",name,slots[i]);
        if (name[14] && strcmp(name,arg)) {
            error_viewer_report(comp,"USB","The drive changed. Select it again.");
            return;
        }
        const char *args[]={arg,NULL};
        comp_open_args(comp,"disk-utility",args);
        return;
    }
    if (!strcmp(name,"projects")) { switcher_projects(comp); return; }
    if (!strcmp(name,"desks")) { comp_arrange_key(comp,'j'); return; }
    if (!strcmp(name,"capture")) { screenshot_take(comp); return; }
    if (!strcmp(name,"clipboard")) { studio_history(comp); return; }
    if (strcmp(name, "overview") == 0) {
        switcher_open(comp);
        return;
    }
    if (strcmp(name, "welcome") == 0) {
        about_show(comp, 1);
        return;
    }
    if (strcmp(name, "about") == 0) {
        about_show(comp, 0);
        return;
    }
    /* The Applications launcher is a shell component in /bin (it must
     * not index itself), so it's dispatched here, not via /apps. */
    if (strcmp(name, "applications") == 0) {
        spawn_external_client(comp,"applications","/bin/applications",NULL);
        return;
    }
    /* Everything else resolves through the /apps bundle registry. A
     * missing bundle covers the installed-system case too (vigil removes
     * the gui-installer bundle on first installed boot). */
    glyph_app_t app;
    if (!glyph_apps_find(name, &app)) {
        dprintf(2, "[LUMEN] invoke: not found name=%s\n", name);
        return;
    }
    if (!strcmp(app.id,"gui-installer") && s_setup_attempt) return;
    spawn_external_client(comp,app.id,app.exec,NULL);
}

/* boot_mark — timestamped boot-profiling milestone on CLOCK_MONOTONIC (same
 * base as vigil's [PROF] marks). Boot-profiling only; cheap. */
static void
boot_mark(const char *phase)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return;
    unsigned long ms = (unsigned long)ts.tv_sec * 1000UL +
                       (unsigned long)(ts.tv_nsec / 1000000L);
    char pbuf[96];
    int pn = snprintf(pbuf, sizeof(pbuf), "[PROF] %lu ms %s\n", ms, phase);
    if (pn <= 0) return;
    /* /dev/console = the kernel console (serial on the Pi). Use it, not fd 2:
     * once bastion starts the graphical session, lumen and its children get
     * stderr redirected off serial, so fd-2 marks never reach the boot log. */
    int cfd = open("/dev/console", O_WRONLY);
    if (cfd >= 0) { write(cfd, pbuf, (size_t)pn); close(cfd); }
    else write(2, pbuf, (size_t)pn);
}

int
main(int argc, char **argv)
{
    boot_mark("lumen-enter");
    if (argc != 5 || strcmp(argv[1], "--bastion")) {
        dprintf(2, "[LUMEN] requires a display socket from matching Bastion\n");
        return 127;
    }
    s_lock_fd = inherited_fd(argv[2]);
    s_resume_fd = inherited_fd(argv[3]);
    int display = inherited_fd(argv[4]);
    if (s_lock_fd < 3 || s_resume_fd < 3 || display < 3 || s_lock_fd == s_resume_fd ||
        display == s_lock_fd || display == s_resume_fd) return 127;
    /* Refuse to run nested. Lumen sets LUMEN_RUNNING=1 below before
     * spawning any children, so any descendant that re-execs lumen
     * (e.g. user types `lumen` in a Lumen terminal) will trip this
     * guard. Without it the framebuffer gets mapped twice, two cursors
     * appear, ctrl+c gets swallowed, and various other small horrors
     * unfold gracefully. */
    if (getenv("LUMEN_RUNNING")) {
        const char *msg = "lumen: you're already using lumen, pal\n";
        write(2, msg, strlen(msg));
        return 1;
    }
    setenv("LUMEN_RUNNING", "1", 1);

    fb_info_t fb_info;
    memset(&fb_info, 0, sizeof(fb_info));

    /* Map framebuffer via sys_fb_map (513) */
    long ret = syscall(513, &fb_info);
    if (ret < 0)
        return 1;

    uint32_t *fb = (uint32_t *)(uintptr_t)fb_info.addr;
    int fb_w = (int)fb_info.width;
    int fb_h = (int)fb_info.height;
    int pitch_px = (int)(fb_info.pitch / (fb_info.bpp / 8));

    /* Allocate backbuffer */
    uint32_t *backbuf = malloc((size_t)pitch_px * fb_h * 4);
    if (!backbuf)
        return 1;

    /* Initialize Glyph's desktop fonts and theme. */
    font_init();

    /* Ignore job control signals -- compositor always reads keyboard */
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    /* Set stdin to raw mode */
    tcgetattr(0, &s_orig_termios);
    atexit(restore_terminal);
    struct termios raw = s_orig_termios;
    raw.c_lflag &= ~(ECHO | ICANON | ISIG);
    /* Aegis K_ALTTAB opts the raw console into distinct press/release
     * sequences. restore_terminal restores the previous flags on exit. */
    raw.c_lflag |= 0x10000000U | 0x20000000U; /* K_ALTTAB | K_POINTER_MODS */
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &raw);

    /* Open mouse device */
    int mouse_fd = open("/dev/mouse", O_RDONLY);
    if (mouse_fd >= 0)
        fcntl(mouse_fd, F_SETFL, O_NONBLOCK);

    /* Init compositor and cursor */
    compositor_t comp;
    comp_init(&comp, fb, backbuf, fb_w, fb_h, pitch_px);
    glyph_cursor_init(&comp.fb);
    s_fb_w = fb_w;
    s_fb_h = fb_h;

    /* Start external window server */
    if (lumen_server_init(display) < 0) return 127;

    /* Decode and fit the selected picture once, before the first frame. */
    load_wallpaper(&comp.wallpaper);
    comp_fit_wallpaper(&comp);
    comp_load_pins(&comp);
    boot_mark("lumen-wallpaper");
    lumen_server_greet(&comp, display);
    const char *sunrise = getenv("LUMEN_SUNRISE");
    if (sunrise) {
        struct timespec ts;
        comp.from_greeter = !strcmp(sunrise,"greeter");
        unsetenv("LUMEN_SUNRISE");
        if (glyph_theme_animations() && !clock_gettime(CLOCK_MONOTONIC,&ts))
            comp.dawn_started = ts.tv_sec*1000ULL + ts.tv_nsec/1000000;
    }

    frame_clock_t animation = {0};
    uint64_t first_paint = monotonic_ns();
    comp_present(&comp,1);
    boot_mark("lumen-composited");
    boot_mark(comp.software_cursor ? "lumen-software-cursor" : "lumen-hardware-cursor");

    /* Signal test harness: desktop is on screen. */
    boot_mark("lumen-ready");
    if (write(s_lock_fd,"R",1) != 1) {
        comp_suspend_display(&comp);
        return 1;
    }
    dprintf(2, "[LUMEN] ready\n");
    if (comp.dawn_started) schedule_frame(&animation,first_paint);
    idle.config=glyph_power_load();
    idle_awake(&comp);
    if (comp.from_greeter) comp_play_sound("sign-in");

    /* Don't allocate a surface, PTY and shell for an unopened terminal.
     * Once opened the same session survives hiding and showing it. */
    glyph_window_t *dropdown_win = NULL;
    projects_start(&comp);

    /* Clock update counter */
    int clock_counter = 0;

    /* Main event loop */
    char kbd_byte;
    mouse_event_t mev;
    char pty_buf[512];
    struct pollfd manager = { .fd = s_resume_fd, .events = POLLIN };
    int reviewed = 0;
    int panels_painted = 0;

    for (;;) {
        int activity = 0;
        int cursor_x = comp.cursor_x, cursor_y = comp.cursor_y;
        int old_buttons = comp.prev_buttons;
        ssize_t n;

        int resumed = 0;
        /* Bastion owns the input devices AND framebuffer while locked.
         * Do not drain its events or let even a panel tick paint over it. */
        if (!s_input_frozen) {
            /* No unsolicited messages. EOF, even outside lock, means
             * Bastion no longer owns this session. Release the display. */
            int rc = poll(&manager,1,0);
            if (rc < 0 && errno == EINTR) continue;
            if (rc != 0) {
                dprintf(2,"[LUMEN] display manager disconnected\n");
                break;
            }
        } else {
            char byte;
            ssize_t got;
            do got = read(s_resume_fd,&byte,1); while (got < 0 && errno == EINTR);
            if (got != 1 || byte != 'U') break;
            s_input_frozen = 0;
            resumed = 1;
            animation = (frame_clock_t){0};
            comp.full_redraw = 1;
            comp.prev_buttons = 0;
            comp.drag_win = comp.content_drag_win = NULL;
            comp.dnd_active = 0;
            comp.dnd_source = comp.dnd_over = NULL;
            comp.pin_pressed = comp.dragging = comp.selecting = comp.resizing = 0;
            comp.pressed = CONTROL_NONE;
            comp.snap = SNAP_NONE;
            dprintf(2, "[LUMEN] session resumed\n");
        }
        /* Reap exited clients (launcher, apps, terminals). Lumen is their
         * parent (sys_spawn sets ppid), and the kernel does NOT auto-reap on
         * an ignored SIGCHLD — so without this each exited app lingers as a
         * zombie, holding ~3.6 MB of user pages until reaped and consuming a
         * MAX_PROCESSES slot (the GUI would stop spawning after ~63 opens). */
        reap_clients(&comp,0);
        if (resumed) { idle_awake(&comp); comp_play_sound("unlock"); }

        error_viewer_poll(&comp);

        /* Service external window clients */
        if (lumen_server_tick(&comp, display)) activity = 1;

        /* A focused client's SET_MENU also pushes directly on publication. */
        if (comp.windows_changed) {
            comp.windows_changed = 0;
            lumen_server_push_window_list(&comp);
            lumen_server_push_focused_menu(&comp);
            if (switcher_active()) switcher_refresh(&comp);
        }

        /* Poll keyboard (stdin, raw mode, non-blocking via VMIN=0) */
        if (s_input_frozen) continue;
        /* Pending replies and terminal waits take priority over a selection
         * from the previous frame. Never route app actions to PID 1. */
        if (switcher_tick(&comp)) activity=1;
        if (comp.level_visible && monotonic_ns()>=hide_level) {
            comp.level_visible=0;
            comp.full_redraw=1;
        }
        lumen_check_quit(&comp);
        if (comp.confirmed) {
            enum session_action action = comp.confirmed;
            comp.confirmed = SESSION_NONE;
            if (action != SESSION_SIGN_OUT && action != SESSION_RESTART &&
                action != SESSION_POWER_OFF) continue;
            if (!s_setup_attempt && !lumen_review_changes(&comp)) {
                if (!projects_save_session(&comp)) continue;
                if (action != SESSION_SIGN_OUT) {
                    /* Only PID 1 may coordinate the final waits and
                     * filesystem barrier. Never fall back to a raw reset. */
                    int restart = action == SESSION_RESTART;
                    dprintf(2, "[LUMEN] dispatch %s\n", restart ? "restart" : "shutdown");
                    if (kill(1, restart ? SIGINT : SIGTERM) != 0) {
                        error_viewer_report(&comp, "Power",
                            "Request failed. Dismiss and try again.");
                        continue;
                    }
                    /* End dispatch without acknowledging a sign-out.
                     * Vigil owns the login scope, including any client
                     * that outlives the compositor's direct waits. */
                    break;
                }
                /* Start the manager's deadline only AFTER confirmation
                 * and the last dirty-document check. */
                reviewed = write(s_lock_fd,"D",1) == 1;
                if (reviewed) comp_play_sound("sign-out");
                break;
            }
            continue;
        }
        n = read(0, &kbd_byte, 1);
        if (n == 1) {
            int blank=idle.mode==2;
            idle_awake(&comp);
            if (blank) {
                /* The keyboard ISR queues the rest of a function key together. */
                if (kbd_byte==27) {
                    struct pollfd tail={.fd=0,.events=POLLIN};
                    char bytes[16];
                    if (poll(&tail,1,15)>0) (void)read(0,bytes,sizeof(bytes));
                }
                activity=1;
                goto next_poll;
            }
            /* ESC prefix handling: collect the full escape sequence
             * immediately (no sleeping between bytes).  The kbd ISR pushes
             * all bytes of an escape sequence in one handler invocation,
             * so they are in the ring buffer within microseconds. */
            if (kbd_byte == '\033') {
                /* Try to read the next byte after ESC.  The kbd ISR
                 * pushes all bytes of an escape sequence together, but
                 * for USB HID the bytes come from PIT ISR polling at
                 * 100 Hz — the next byte might not arrive for up to
                 * 10 ms.  Use poll() with a short timeout. */
                char eb = 0;
                int got_eb = 0;
                {
                    struct pollfd pfd = { .fd = 0, .events = POLLIN };
                    if (poll(&pfd, 1, 15) > 0)  /* 15ms — covers one PIT tick */
                        got_eb = (read(0, &eb, 1) == 1);
                }

                if (!got_eb && studio_active()) {
                    studio_key(&comp,27);
                    goto next_poll;
                }
                if (!got_eb) {
                    if (comp_frame_key(&comp, 27)) {
                        activity = 1;
                        goto next_poll;
                    }
                    if (switcher_active()) {
                        switcher_key(&comp, 27);
                        activity = 1;
                        goto next_poll;
                    }
                    if (lumen_shell_key(&comp,27)) goto next_poll;
                    if (comp_dismiss_panel(&comp, NULL)) goto next_poll;
                    /* Bare ESC — dispatch to focused window's on_key */
                    if (comp.focused && comp.focused->on_key) {
                        comp.focused->on_key(comp.focused, '\033');
                    } else {
                        int mfd = (comp.focused && comp.focused->tag >= 0)
                                  ? comp.focused->tag : -1;
                        if (mfd >= 0) {
                            char esc = '\033';
                            write(mfd, &esc, 1);
                        }
                    }
                    activity = 1;
                    goto next_poll;
                }

                /* Another chord supersedes a preview. ESC [ is CSI, not
                 * an Alt chord; keep its arrows with the capture owner. */
                if (studio_active() && eb!='[' && eb!=0x0c) goto next_poll;
                if (eb != '[') comp_cancel_frame(&comp);
                if (eb == '/' && lumen_shell_key(&comp,SHELL_MENU_KEY)) {
                    activity = 1;
                    goto next_poll;
                }
                if (eb != '[') lumen_shell_key(&comp,0);
                if (eb == ' ') {
                    comp_dismiss_panel(&comp, NULL);
                    if (switcher_active()) switcher_key(&comp, 27);
                    else switcher_open(&comp);
                    activity = 1;
                    goto next_poll;
                }
                /* Backtick keeps the window gallery open until Enter or Esc. */
                if (eb == '`' && (!comp.focused || comp.focused->tag < 0)) {
                    comp_dismiss_panel(&comp, NULL);
                    switcher_windows(&comp);
                    activity = 1;
                    goto next_poll;
                }
                if (switcher_active() && eb != '[' && eb != 0x0C) {
                    if (eb == 27) switcher_key(&comp,27); /* Alt still down */
                    else if (eb == 0x10) switcher_commands(&comp); /* Ctrl+Shift+P */
                    goto next_poll;
                }

                if ((eb=='b' || eb=='v' || eb=='s') && (!comp.focused || comp.focused->tag<0)) {
                    comp_dismiss_panel(&comp,NULL);
                    if (eb=='b') switcher_projects(&comp);
                    else if (eb=='v') studio_history(&comp);
                    else screenshot_take(&comp);
                    activity=1;
                    goto next_poll;
                }

                if (comp_arrange_key(&comp, eb)) {
                    comp_dismiss_panel(&comp, NULL);
                    activity = 1;
                    goto next_poll;
                }

                /* Alt+W closes one window. Alt+Q asks just this instance
                 * to quit. Quick Terminal retains its Alt sequences. */
                if ((eb == 'w' || eb == 'q') && comp.focused && !comp.focused->chromeless) {
                    if (eb == 'q') lumen_quit_app(&comp);
                    else if (comp.focused->closeable && comp.focused->on_close) {
                        switcher_cancel_quit(&comp);
                        comp.focused->on_close(comp.focused);
                    }
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Alt+T (0x14) — toggle dropdown */
                if (eb == 0x14) {
                    if (!dropdown_win && comp.nwindows < MAX_WINDOWS && comp.next_gid != UINT32_MAX) {
                        dropdown_win = terminal_create_dropdown(fb_w, fb_h, &s_quick_pid);
                        if (dropdown_win) comp_add_window(&comp, dropdown_win);
                    }
                    if (!dropdown_win) {
                        error_viewer_report(&comp, "Quick terminal",
                                            "Close another window and try again.");
                        goto next_poll;
                    }
                    comp_toggle_dropdown(&comp,dropdown_win);
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Alt+I (0x09) — launch GUI installer */
                if (eb == 0x09) {
                    comp_invoke(&comp, "gui-installer");
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Alt+R (0x12) — Run launcher */
                if (eb == 0x12) {
                    comp_invoke(&comp, "run");
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Alt+L (0x0C) — lock screen */
                if (eb == 0x0C) {
                    comp_invoke(&comp, "lock");
                    activity = 1;
                    goto next_poll;
                }
                if (eb == 0x11) {
                    comp_invoke(&comp, "sign-out");
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Shift+C (0x03) or Alt+C ('c') — copy */
                if ((eb == 0x03 || eb == 'c') && comp.focused &&
                    terminal_has_selection(comp.focused)) {
                    char sel_buf[sizeof(comp.clipboard.data)+1];
                    int sel_len = terminal_copy_selection(comp.focused,
                                                         sel_buf, sizeof(sel_buf));
                    if (sel_len >= (int)sizeof(comp.clipboard.data)) {
                        error_viewer_report(&comp,"Clipboard","Copy up to 1,023 bytes at a time.");
                    } else if (sel_len > 0) {
                        comp.clipboard = (lumen_clip_t){.kind = LUMEN_CLIP_TEXT};
                        memcpy(comp.clipboard.data,sel_buf,(size_t)sel_len);
                        studio_clip(&comp);
                        terminal_clear_selection(comp.focused);
                    }
                    activity = 1;
                    goto next_poll;
                }

                /* Ctrl+Shift+V (0x16) or Alt+V ('v') — paste */
                if ((eb == 0x16 || eb == 'v') && comp.focused &&
                    comp.focused->tag >= 0 && comp.clipboard.data[0]) {
                    /* Never submit a pasted command or inject terminal
                     * controls. File tokens are for paste-aware apps. */
                    const char *text = comp.clipboard.data;
                    if (comp.clipboard.kind != LUMEN_CLIP_TEXT ||
                        !lumen_terminal_line(text))
                        error_viewer_report(&comp,"Clipboard","Paste one line of text at a time.");
                    else
                        write(comp.focused->tag,text,strlen(text));
                    activity = 1;
                    goto next_poll;
                }

                /* Remaining ESC + control-letter shortcuts belong only to
                 * a focused client that published the matching menu item. */
                if (eb == 0x10 && lumen_focused_menu(&comp)) { /* Ctrl+Shift+P */
                    comp_dismiss_panel(&comp,NULL);
                    switcher_commands(&comp);
                    activity = 1;
                    goto next_poll;
                }
                if (eb > 0 && eb <= 26 && lumen_run_command(&comp,LUMEN_CTRL_SHIFT(eb))) {
                    comp_dismiss_panel(&comp,NULL);
                    activity = 1;
                    goto next_poll;
                }

                /* CSI sequence (ESC [): collect params + final byte,
                 * then write the whole sequence in one shot. */
                if (eb == '[') {
                    /* Collect the CSI sequence regardless of target so we
                     * can either pass it through to a PTY or translate the
                     * common arrow keys into single-byte synthetic codes
                     * for proxy windows (which only see one byte at a time
                     * via on_key). Synthetic codes use the high range
                     * (0xF0-0xFF) so they don't collide with ASCII or
                     * UTF-8 bytes. gui-installer maps LEFT→back,
                     * RIGHT→next; new clients can do the same. */
                    char seq[16] = { '\033', '[' };
                    int slen = 2;
                    char cb;
                    while (slen < 15) {
                        struct pollfd cpfd = { .fd = 0, .events = POLLIN };
                        int got = 0;
                        if (poll(&cpfd, 1, 15) > 0)
                            got = (read(0, &cb, 1) == 1);
                        if (!got) break;
                        seq[slen++] = cb;
                        if (cb >= 0x40 && cb <= 0x7E)
                            break;  /* final byte */
                    }

                    if (studio_active()) {
                        if (slen==3 && seq[2]>='A' && seq[2]<='D')
                            studio_key(&comp,0xf1+seq[2]-'A');
                        goto next_poll;
                    }
                    if (slen==5 && seq[2]=='>' && seq[4]=='m' && seq[3]>='0' && seq[3]<='5') {
                        media_key(&comp,seq[3]-'0');
                        activity=1;
                        goto next_poll;
                    }
                    if (slen == 5 && seq[2] == '>' && seq[4] == 't' &&
                        seq[3] >= '0' && seq[3] <= '2') {
                        if (seq[3] != '0' && !switcher_active()) {
                            comp_dismiss_panel(&comp,NULL);
                            lumen_shell_key(&comp,0);
                        }
                        switcher_cycle(&comp,seq[3]=='0' ? 0 : seq[3]=='1' ? 1 : -1);
                        activity = 1;
                        goto next_poll;
                    }

                    /* PrintScreen (the kernel emits ESC[p for HID usage 0x46):
                     * a GLOBAL screenshot, handled here before any focus/PTY
                     * dispatch so it fires regardless of what's focused. */
                    if (slen == 3 && seq[2] == 'p') {
                        if (!switcher_active()) {
                            comp_cancel_frame(&comp);
                            comp_dismiss_panel(&comp,NULL);
                            lumen_shell_key(&comp,0);
                            screenshot_take(&comp);
                        }
                        activity = 1;
                        goto next_poll;
                    }

                    unsigned char arrow = slen == 3 && seq[2] >= 'A' && seq[2] <= 'D'
                                         ? 0xf1 + seq[2] - 'A' : 0;
                    if (switcher_active() || comp.frame) {
                        if (arrow) {
                            if (!comp_frame_key(&comp,arrow)) switcher_key(&comp,arrow);
                        } else if (switcher_active() && slen == 3) {
                            if (seq[2] == 'H') switcher_key(&comp, SWITCHER_HOME);
                            if (seq[2] == 'F') switcher_key(&comp, SWITCHER_END);
                        }
                        activity = 1;
                        goto next_poll;
                    }
                    if (lumen_shell_key(&comp,arrow)) {
                        activity = 1;
                        goto next_poll;
                    }
                    int mfd = (comp.focused && comp.focused->tag >= 0)
                              ? comp.focused->tag : -1;
                    if (mfd >= 0) {
                        write(mfd, seq, (unsigned)slen);
                    } else if (arrow && comp.focused && comp.focused->on_key) {
                        comp.focused->on_key(comp.focused,(char)arrow);
                    }
                    activity = 1;
                    goto next_poll;
                }

                /* Alt+key or unrecognized ESC combo — forward ESC + byte
                 * to focused PTY as a single write so crossterm sees it
                 * atomically. */
                {
                    int mfd = (comp.focused && comp.focused->tag >= 0)
                              ? comp.focused->tag : -1;
                    if (mfd >= 0) {
                        char pair[2] = { '\033', eb };
                        write(mfd, pair, 2);
                    }
                }
                activity = 1;
                goto next_poll;
            }

            /* Normal key -- prefer the window's on_key callback so external
             * proxy windows (gui-installer etc.) get LUMEN_EV_KEY. Fall back
             * to a direct PTY write only when the focused window has no
             * on_key handler (legacy path). */
            if (studio_active()) {
                studio_key(&comp,(unsigned char)kbd_byte);
            } else if (comp.frame) {
                comp_frame_key(&comp, (unsigned char)kbd_byte);
            } else if (switcher_active()) {
                switcher_key(&comp, (unsigned char)kbd_byte);
            } else if (lumen_shell_key(&comp,(unsigned char)kbd_byte < 128 ? kbd_byte : 0)) {
                activity = 1;
                goto next_poll;
            } else if (comp.focused && comp.focused->on_key) {
                comp.focused->on_key(comp.focused, kbd_byte);
            } else {
                int mfd = (comp.focused && comp.focused->tag >= 0)
                          ? comp.focused->tag : -1;
                if (mfd >= 0)
                    write(mfd, &kbd_byte, 1);
            }

            activity = 1;
        }
next_poll:
        if (s_input_frozen) continue;
        if (comp.confirmed) continue;

        /* Coalesce motion, never button transitions. A down/up pair can
         * easily arrive in one batch during a slow software frame. */
        if (mouse_fd >= 0) {
            int dx = 0, dy = 0, scroll = 0;
            for (int i = 0; i < 128; ++i) {
                n = read(mouse_fd, &mev, sizeof(mev));
                if (n != (ssize_t)sizeof(mev))
                    break;
                if (!mev.dx && !mev.dy && !mev.scroll && !idle.wait_release &&
                    (mev.buttons&0x3f)==comp.prev_buttons) continue;
                int blank=idle.mode==2;
                idle_awake(&comp);
                activity = 1;
                if (blank || idle.wait_release) {
                    idle.wait_release=mev.buttons&0x3f;
                    continue;
                }
                dx += mev.dx;
                dy += mev.dy;
                scroll += mev.scroll;
                lumen_pointer_modifiers(mev.buttons >> 6);
                mev.buttons &= 0x3f;
                if (mev.buttons != comp.prev_buttons) {
                    comp_handle_mouse(&comp, mev.buttons, dx, dy, scroll);
                    dx = dy = scroll = 0;
                }
            }
            if (dx || dy || scroll)
                comp_handle_mouse(&comp, comp.prev_buttons, dx, dy, scroll);
        }

        /* Poll PTY masters for ALL open terminal windows */
        for (int wi = 0; wi < comp.nwindows; wi++) {
            glyph_window_t *win = comp.windows[wi];
            if (win->tag < 0)
                continue;
            int mfd = win->tag;
            int pty_activity = 0;
            while (1) {
                n = read(mfd, pty_buf, sizeof(pty_buf));
                if (n <= 0)
                    break;
                terminal_write(win, pty_buf, (int)n);
                pty_activity = 1;
            }
            if (pty_activity)
                activity = 1;
        }

        /* Pick up live preferences including the accent, once per second. */
        {
            struct timespec mono;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            if (mono.tv_sec == clock_counter)
                goto clock_done;
            clock_counter = (int)mono.tv_sec;
        }
        {
            glyph_theme_t before = g_glyph_theme;
            glyph_theme_load();
            int picture_changed = strcmp(before.picture,g_glyph_theme.picture);
            if (picture_changed || before.wallpaper != glyph_theme_wallpaper() ||
                (before.light != glyph_theme_light() && !g_glyph_theme.picture[0] &&
                 glyph_theme_wallpaper() == 0)) {
                free(comp.wallpaper.pixels);
                load_wallpaper(&comp.wallpaper);
                comp_fit_wallpaper(&comp);
            }
            if (memcmp(&before,&g_glyph_theme,sizeof(before)))
                lumen_server_theme_changed();
            if (before.light != glyph_theme_light() || before.accent != THEME_ACCENT ||
                before.glass != g_glyph_theme.glass ||
                before.wallpaper != glyph_theme_wallpaper() || picture_changed ||
                before.night_light != glyph_theme_night_light()) {
                for (int i = 0; i < comp.nwindows; ++i)
                    glyph_window_mark_all_dirty(comp.windows[i]);
                comp.full_redraw = 1;
            }
        }
clock_done:;
        idle_tick(&comp);
        /* Early input wakes must not advance the animation clock. Cursor
         * moves and actual damage are still presented immediately. */
        uint64_t now = monotonic_ns();
        int tick = 0;
        if (now >= animation.deadline) {
            tick = comp_has_anim(&comp);
            tick |= terminal_scroll_tick(dropdown_win);
            if (!tick) animation = (frame_clock_t){0};
        }
        int moved = cursor_x != comp.cursor_x || cursor_y != comp.cursor_y ||
                    old_buttons != comp.prev_buttons;
        int redraw = tick || comp.full_redraw || comp.repaint || comp.ndirty || comp.preview_dirty;
        for (int i = 0; !redraw && i < comp.nwindows; ++i) {
            glyph_window_t *w = comp.windows[i];
            redraw = w->visible && w->presented && w->has_dirty;
        }
        if (moved || redraw) comp_present(&comp,redraw);
        if (!panels_painted && redraw && !comp.blanked && lumen_server_panels_visible()) {
            boot_mark("lumen-panels");
            panels_painted = 1;
        }
        if (tick) schedule_frame(&animation,now);
        if (!activity || animation.deadline) {
            struct pollfd pfds[8 + LUMEN_MAX_CLIENTS + MAX_WINDOWS];
            int npf = 0;
            pfds[npf++] = (struct pollfd){ .fd = 0, .events = POLLIN };
            if (mouse_fd >= 0)
                pfds[npf++] = (struct pollfd){ .fd = mouse_fd, .events = POLLIN };
            pfds[npf++] = manager;
            pfds[npf++] = (struct pollfd){ .fd = display, .events = POLLIN };
            int cfds[LUMEN_MAX_CLIENTS];
            int nc = lumen_server_collect_fds(cfds, LUMEN_MAX_CLIENTS);
            for (int ci = 0; ci < nc; ci++)
                pfds[npf++] = (struct pollfd){ .fd = cfds[ci], .events = POLLIN };
            for (int wi = 0; wi < comp.nwindows; wi++)
                if (comp.windows[wi]->tag >= 0)
                    pfds[npf++] = (struct pollfd){ .fd = comp.windows[wi]->tag,
                                                   .events = POLLIN };
            int timeout = frame_wait_ms(animation.deadline,animation.deadline ? monotonic_ns() : 0);
            if (timeout) poll(pfds, (nfds_t)npf, timeout);
        }
    }

    if (!s_input_frozen) {
        comp_suspend_display(&comp);
        draw_fill_rect(&comp.fb,0,0,fb_w,fb_h,0x101320);
        syscall(515,0L);
    }
    studio_reset(&comp);
    /* Stop listening BEFORE closing panel connections. Otherwise a panel
     * can reconnect to a server no longer accepting hellos and see a
     * broken handshake instead of a retryable refusal. Vigil gates the
     * next greeter on the whole login, not the lifetime of this fd. */
    close(display);
    int pending = end_clients(&comp,dropdown_win,reviewed);
    if (!reviewed) return 1;
    /* Never forge a clean direct wait. A reviewed logout with outstanding
     * work transfers completion to the supervisor's login scope. */
    if (pending) return 124;
    if (write(s_lock_fd,"S",1) != 1) return 1;
    dprintf(2,"[LUMEN] signed out\n");
    return 0;
}
