/* Saved desks hold layout and ordinary document names. Apps still own
 * their content, draft policy, and how an open document is reconstructed. */
#define _GNU_SOURCE
#include "projects.h"
#include "error_viewer.h"
#include <apps.h>
#include <forge_project.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum { SLOTS = 8, LAST = SLOTS, MAGIC = 0x31504d4c };
typedef struct {
    lumen_work_t work;
    glyph_rect_t frame;
    int desk, minimized;
} saved_window_t;
typedef struct {
    unsigned magic, count;
    char title[DESK_NAME], names[DESK_COUNT][DESK_NAME];
    int desk, split[DESK_COUNT];
} header_t;
typedef struct { header_t h; saved_window_t items[MAX_WINDOWS]; } project_t;

static struct {
    uint64_t attempt;
    int desk, minimized, web;
    glyph_rect_t frame;
} pending[MAX_WINDOWS];
static const char *const jobs[] = { NULL,"filemanager","editor","terminal","lantern" };
static glyph_rect_t recent[5];
static int automatic;
static char directory[448];

int project_valid(const lumen_work_t *w)
{
    if (!w || w->kind<LUMEN_WORK_FILES || w->kind>LUMEN_WORK_WEB ||
        !w->count || w->count>8 || w->active>=w->count ||
        (w->kind==LUMEN_WORK_FILES && w->count>4) ||
        (w->kind==LUMEN_WORK_WEB && w->count!=1)) return 0;
    int tabs=0;
    for (unsigned i=0; i<w->count; ++i) {
        const char *p=w->paths[i];
        if (!memchr(p,0,sizeof(w->paths[i]))) return 0;
        if (w->kind==LUMEN_WORK_WEB) {
            if (strncmp(p,"https://",8) || !p[8]) return 0;
        } else if (w->kind==LUMEN_WORK_TERM && *p=='+') {
            /* A right pane must immediately follow its tab's primary path. */
            if (!i || p[1]!='/' || w->paths[i-1][0]!='/') return 0;
        } else if (*p!='/' || (w->kind==LUMEN_WORK_TERM && ++tabs>4)) return 0;
    }
    return 1;
}

static int slot_path(char *path,int slot)
{
    if (!directory[0] || slot<0 || slot>LAST) return 0;
    snprintf(path,512,"%s/project-%d",directory,slot);
    return 1;
}
static int read_project(int slot,header_t *h,saved_window_t *windows)
{
    char path[512];
    if (!slot_path(path,slot)) return 0;
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    int ok=fread(h,sizeof(*h),1,f)==1 && h->magic==MAGIC && h->count<=MAX_WINDOWS &&
           h->desk>=0 && h->desk<DESK_COUNT && h->title[0] && !h->title[DESK_NAME-1];
    for (int i=0; ok && i<DESK_COUNT; ++i)
        ok=h->names[i][0] && !h->names[i][DESK_NAME-1] &&
           h->split[i]>=-1 && h->split[i]<=1;
    if (ok && windows) {
        ok=fread(windows,sizeof(*windows),h->count,f)==h->count && fgetc(f)==EOF && !ferror(f);
        for (unsigned i=0; ok && i<h->count; ++i) {
            const saved_window_t *s=&windows[i];
            ok=project_valid(&s->work) && s->desk>=0 && s->desk<DESK_COUNT &&
               s->frame.w>0 && s->frame.w<=32768 && s->frame.h>0 && s->frame.h<=32768 &&
               s->frame.x>=-32768 && s->frame.x<=32768 && s->frame.y>=-32768 && s->frame.y<=32768;
        }
    }
    fclose(f);
    return ok;
}
static int publish(const char *path,const void *data,size_t size)
{
    char tmp[536];
    snprintf(tmp,sizeof(tmp),"%s.XXXXXX",path);
    int fd=mkstemp(tmp);
    if (fd<0) return 0;
    size_t n=0;
    while (n<size) {
        ssize_t written=write(fd,(const char *)data+n,size-n);
        if (written<0 && errno==EINTR) continue;
        if (written<=0) break;
        n+=written;
    }
    int ok=n==size && !fsync(fd);
    if (close(fd) || !ok || rename(tmp,path)) { unlink(tmp); return 0; }
    return 1;
}
static int save(compositor_t *c,int slot,const char *title)
{
    char path[512];
    if (!slot_path(path,slot) || !title[0] || strlen(title)>=DESK_NAME) return 0;
    project_t *p=calloc(1,sizeof(*p));
    if (!p) return 0;
    p->h.magic=MAGIC;
    p->h.desk=c->desk;
    strcpy(p->h.title,title);
    memcpy(p->h.names,c->desk_names,sizeof(p->h.names));
    memcpy(p->h.split,c->split,sizeof(p->h.split));
    for (int i=0; i<c->nwindows; ++i) {
        glyph_window_t *w=c->windows[i];
        if (w->chromeless || !w->presented) continue;
        int desk=comp_window_desk(c,w);
        if (desk<0 || (slot!=LAST && desk!=c->desk)) continue;
        const lumen_work_t *work=lumen_window_work(w);
        if (!project_valid(work)) continue;
        saved_window_t *s=&p->items[p->h.count++];
        s->work=*work;
        s->work.window_id=0;
        s->frame=(glyph_rect_t){w->x,w->y,w->surf_w,w->surf_h};
        s->desk=desk;
        s->minimized=w->minimized;
    }
    int ok=(p->h.count || slot==LAST) &&
        publish(path,p,sizeof(p->h)+p->h.count*sizeof(p->items[0]));
    if (ok) dprintf(2,"[PROJECTS] saved slot=%d windows=%u\n",slot,p->h.count);
    free(p);
    return ok;
}

static int start_window(compositor_t *c,const saved_window_t *s,int desk)
{
    const lumen_work_t *w=&s->work;
    int slot=0;
    while (slot<MAX_WINDOWS && pending[slot].attempt) ++slot;
    if (slot==MAX_WINDOWS || !project_valid(w)) return 0;
    /* Files and Editor select the last argument. Terminal preserves the
     * exact pair order and takes a leading '*' on the selected pane. */
    const char *args[9]={0};
    char selected[sizeof(w->paths[0])+1];
    int n=0, previous=-2, terminal=w->kind==LUMEN_WORK_TERM;
    for (unsigned i=0; i<w->count; ++i) {
        const char *path=w->paths[terminal ? i : (i+1+w->active)%w->count];
        int split=terminal && path[0]=='+';
        if (w->kind!=LUMEN_WORK_WEB) {
            struct stat st;
            if (stat(path+split,&st) || !(w->kind==LUMEN_WORK_EDITOR ?
                S_ISREG(st.st_mode) : S_ISDIR(st.st_mode))) continue;
        }
        /* A missing primary must not attach its companion to another tab. */
        if (split && previous!=(int)i-1) ++path;
        if (terminal && w->count>1 && i==w->active) {
            selected[0]='*';
            strcpy(selected+1,path);
            path=selected;
        }
        previous=(int)i;
        args[n++]=path;
    }
    if (!n) return 0;
    /* Missing folders may leave the focused shell as the only survivor.
     * A single-argument Terminal launch takes the bare directory. */
    if (n==1 && args[0]==selected) ++args[0];
    uint64_t attempt=comp_open_args(c,jobs[w->kind],args);
    if (!attempt) return 0;
    pending[slot].attempt=attempt;
    pending[slot].frame=s->frame;
    pending[slot].desk=desk;
    pending[slot].minimized=s->minimized;
    pending[slot].web=w->kind==LUMEN_WORK_WEB;
    return n==(int)w->count;
}
void projects_reaped(uint64_t attempt)
{
    for (int i=0; i<MAX_WINDOWS; ++i)
        if (pending[i].attempt==attempt) pending[i].attempt=0;
}

void projects_present(compositor_t *c,glyph_window_t *w,uint64_t attempt,int placed)
{
    if (w->chromeless) return;
    const lumen_work_t *work=lumen_window_work(w);
    for (int i=0; i<MAX_WINDOWS; ++i) {
        if (!pending[i].attempt) continue;
        if (pending[i].attempt!=attempt && !(pending[i].web && work && work->kind==LUMEN_WORK_WEB)) continue;
        if (pending[i].desk!=c->desk) comp_move_to_desk(c,w,pending[i].desk);
        comp_restore_frame(c,w,pending[i].frame);
        if (pending[i].minimized) comp_minimize_window(c,w);
        dprintf(2,"[PROJECTS] restored gid=%u desk=%d frame=%d,%d %dx%d\n",
                w->gid,pending[i].desk,w->x,w->y,pending[i].frame.w,pending[i].frame.h);
        pending[i].attempt=0;
        return;
    }
    /* A saved desk wins over a launch preference. A remembered position
     * from the last ordinary window is only a fallback. */
    if (placed || !project_valid(work) || !recent[work->kind].w) return;
    for (int i=0; i<c->nwindows; ++i) {
        glyph_window_t *other=c->windows[i];
        if (w==other || comp_window_desk(c,other)!=c->desk) continue;
        const lumen_work_t *r=lumen_window_work(other);
        if (r && r->kind==work->kind) return;
    }
    comp_restore_frame(c,w,recent[work->kind]);
}

void projects_forget(glyph_window_t *w,int placed)
{
    /* A window with a launch-specific layout, such as an example beside
     * its source, must not replace the user's ordinary window geometry. */
    if (placed) return;
    const lumen_work_t *work=lumen_window_work(w);
    if (w->presented && project_valid(work))
        recent[work->kind]=(glyph_rect_t){w->x,w->y,w->surf_w,w->surf_h};
}

static int empty_desk(compositor_t *c)
{
    int used[DESK_COUNT]={0};
    for (int i=0; i<c->nwindows; ++i) {
        glyph_window_t *w=c->windows[i];
        int d=comp_window_desk(c,w);
        if (!w->chromeless && d>=0) used[d]=1;
    }
    for (int i=1; i<=DESK_COUNT; ++i) {
        int d=(c->desk+i)%DESK_COUNT;
        if (!used[d]) return d;
    }
    return -1;
}
/* Keep project discovery on the explicit Files action. Restored desks use
 * their original documents and working directories, even inside a project. */
static int project_document(const char *root,char *path,size_t size)
{
    static const char *const names[]={"main.c","src/main.c","Makefile","Forge.ini"};
    for (size_t i=0; i<sizeof(names)/sizeof(*names); ++i) {
        int n=snprintf(path,size,"%s%s%s",root,!strcmp(root,"/")?"":"/",names[i]);
        struct stat st;
        if (n>0 && (size_t)n<size && !stat(path,&st) && S_ISREG(st.st_mode)) return 1;
    }
    return 0;
}

void projects_new(compositor_t *c,const char *folder)
{
    int desk=empty_desk(c);
    if (desk<0 || !comp_switch_desk(c,desk)) {
        error_viewer_report(c,"Projects","Make an empty desk first.");
        return;
    }
    saved_window_t s={.work={.kind=LUMEN_WORK_FILES,.count=1}};
    char root[sizeof(s.work.paths[0])];
    int project=!forge_project_root(folder,root,sizeof(root));
    const char *dir=project?root:folder;
    const char *name=strrchr(dir,'/');
    if (name && name[1]) comp_set_desk_name(c,desk,name+1);
    int edit=project && project_document(root,s.work.paths[0],sizeof(s.work.paths[0]));
    if (edit) s.work.kind=LUMEN_WORK_EDITOR;
    else strcpy(s.work.paths[0],dir);
    s.frame=comp_snap_rect(c,SNAP_LEFT);
    int ok=start_window(c,&s,desk);
    s.work.kind=LUMEN_WORK_TERM;
    strcpy(s.work.paths[0],dir);
    s.frame=comp_snap_rect(c,SNAP_RIGHT);
    if (!start_window(c,&s,desk) || !ok)
        error_viewer_report(c,"Projects",edit?"Could not open both Editor and Terminal.":
                                             "Could not open both Files and Terminal.");
}

static void restore(compositor_t *c,int slot)
{
    project_t *p=calloc(1,sizeof(*p));
    if (!p || !read_project(slot,&p->h,p->items)) {
        free(p);
        error_viewer_report(c,"Projects","Could not read the saved layout.");
        return;
    }
    int desk=slot==LAST ? p->h.desk : empty_desk(c);
    if (desk<0) {
        free(p);
        error_viewer_report(c,"Projects","Make an empty desk before opening a project.");
        return;
    }
    if (slot==LAST) {
        memcpy(c->split,p->h.split,sizeof(c->split));
        for (int i=0; i<DESK_COUNT; ++i) comp_set_desk_name(c,i,p->h.names[i]);
    } else {
        c->split[desk]=p->h.split[p->h.desk];
        comp_set_desk_name(c,desk,p->h.title);
    }
    comp_switch_desk(c,desk);
    int complete=1;
    for (unsigned i=0; i<p->h.count; ++i)
        if (!start_window(c,&p->items[i],slot==LAST ? p->items[i].desk : desk)) complete=0;
    if (!complete) error_viewer_report(c,"Projects","Some files or applications are unavailable.");
    free(p);
}

static int preference(int enable)
{
    if (!directory[0]) return 0;
    char path[512];
    snprintf(path,sizeof(path),"%s/reopen",directory);
    if (enable<0) { automatic=access(path,F_OK)==0; return 1; }
    if (enable ? !publish(path,"1\n",2) : unlink(path)!=0) return 0;
    automatic=enable;
    dprintf(2,"[PROJECTS] automatic=%d\n",automatic);
    return 1;
}

void projects_start(compositor_t *c)
{
    const char *home=getenv("HOME");
    if (!home || home[0]!='/' || strlen(home)>400) return;
    snprintf(directory,sizeof(directory),"%s/.config",home);
    mkdir(directory,0700);
    strcat(directory,"/aegis");
    mkdir(directory,0700);
    preference(-1);
    header_t h;
    if (automatic && read_project(LAST,&h,NULL)) restore(c,LAST);
}
int projects_save_session(compositor_t *c)
{
    if (!automatic || save(c,LAST,"Previous session")) return 1;
    error_viewer_report(c,"Projects","Could not save session. Retry or turn off Reopen at login in Alt+B.");
    return 0;
}
int projects_list(compositor_t *c,const char *query,lookup_t *rows,int max)
{
    int n=0,slot=-1,exists=0;
    const char *name=query[0]?query:c->desk_names[c->desk];
    header_t h;
    if (max<SLOTS+3) return 0;
    for (int i=0; i<SLOTS; ++i) {
        if (!read_project(i,&h,NULL)) { if (slot<0) slot=i; continue; }
        if (!strcasecmp(h.title,name)) exists=1;
        if (!glyph_name_matches(h.title,query)) continue;
        rows[n]=(lookup_t){.action=OPEN_PROJECT,.slot=i};
        strcpy(rows[n].title,h.title);
        snprintf(rows[n++].subtitle,256,"%u window%s   ·   Open on an empty desk",h.count,h.count==1?"":"s");
    }
    if (slot>=0 && !exists && strlen(name)<DESK_NAME && name[strspn(name," ")]) {
        rows[n]=(lookup_t){.action=SAVE_PROJECT,.slot=slot};
        strcpy(rows[n].title,name);
        strcpy(rows[n++].subtitle,"Save this desk as a new project");
    }
    if (!*query) {
        rows[n++]=(lookup_t){TOGGLE_RESUME,"Reopen at login",
                "Files, Editor, Terminal and Lantern after a clean restart",0};
        strcat(rows[n-1].title,automatic ? "   ·   On" : "   ·   Off");
        if (read_project(LAST,&h,NULL) && h.count)
            rows[n++]=(lookup_t){REOPEN_SESSION,"Previous session","Reopen all saved desks",LAST};
    }
    return n;
}
void projects_action(compositor_t *c,const lookup_t *r)
{
    if (r->action==FORGET_PROJECT) {
        char path[512];
        header_t h;
        if (r->slot>=LAST || !read_project(r->slot,&h,NULL) || strcmp(h.title,r->title) ||
            !slot_path(path,r->slot) || unlink(path))
            error_viewer_report(c,"Projects","Could not remove the selected layout.");
        else dprintf(2,"[PROJECTS] forgot slot=%d\n",r->slot);
    } else if (r->action==TOGGLE_RESUME) {
        if (!preference(!automatic)) error_viewer_report(c,"Projects","Could not save login preference.");
    } else if (r->action==OPEN_PROJECT || r->action==REOPEN_SESSION) restore(c,r->slot);
    else if (r->action==SAVE_PROJECT) {
        if (save(c,r->slot,r->title)) comp_set_desk_name(c,c->desk,r->title);
        else error_viewer_report(c,"Projects","Open Files, Editor or Terminal on this desk first.");
    }
}
