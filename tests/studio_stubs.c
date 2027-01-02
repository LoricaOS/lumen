/* Exercise the real project files and search cursor. Only the external
 * launcher and the IPC connection are replaced with recording stand-ins. */
#define _GNU_SOURCE
#include "projects.h"
#include "studio.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static glyph_window_t *client;
static lumen_work_t report;
static int starts;
static const char *expected[9];
static const char *new_root,*new_document;
static int panes;

void comp_levels_draw(compositor_t *c) { (void)c; }
uint64_t comp_open_args(compositor_t *c, const char *app, const char **args)
{
    (void)c;
    if (!client) return 0;
    if (new_root) {
        assert(panes<2 && args && args[0] && !args[1]);
        assert(!strcmp(app,panes?"terminal":new_document?"editor":"filemanager"));
        assert(!strcmp(args[0],!panes && new_document?new_document:new_root));
        ++panes;
        return ++starts;
    }
    assert(!strcmp(app,"terminal") && args && args[0]);
    int i=0;
    for (; expected[i]; ++i) assert(args[i] && !strcmp(args[i],expected[i]));
    assert(!args[i]);
    return ++starts;
}
const lumen_work_t *lumen_window_work(glyph_window_t *w)
{ return w==client ? &report : NULL; }
void studio_clip(compositor_t *c) { (void)c; }
void studio_reveal(compositor_t *c,const char *path) { (void)c; (void)path; }

static void expect_new(compositor_t *c,const char *folder,const char *root,const char *document)
{
    int before=c->desk;
    new_root=root;
    new_document=document;
    panes=0;
    projects_new(c,folder);
    assert(panes==2 && c->desk!=before);
    assert(!strcmp(c->desk_names[c->desk],strrchr(root,'/')+1));
    projects_reaped(starts-1);
    projects_reaped(starts);
    assert(comp_switch_desk(c,before));
    new_root=new_document=NULL;
}

static void touch_file(const char *path)
{
    FILE *file=fopen(path,"w");
    assert(file && !fclose(file));
}

void test_work(compositor_t *c,glyph_window_t *w)
{
    char home[]="/tmp/lumen-projects.XXXXXX", path[256];
    char *saved=getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    assert(mkdtemp(home) && !setenv("HOME",home,1));
    lookup_t rows[LOOKUP_MAX];
    finder_start(home,"=-(2.5+1)*4/2");
    assert(finder_results(rows,LOOKUP_MAX)==1 && rows[0].action==COPY_RESULT);
    assert(!strcmp(rows[0].title,"-7"));
    finder_start(home,"=1/(3-3)");
    assert(!finder_results(rows,LOOKUP_MAX));
    finder_start(home,"=3+4bogus");
    assert(!finder_results(rows,LOOKUP_MAX));
    snprintf(path,sizeof(path),"%s/.hidden-saffron",home);
    assert(!mkdir(path,0700));
    char link[256];
    snprintf(link,sizeof(link),"%s/link-saffron",home);
    assert(!symlink(path,link));
    finder_start(home,"saffron");
    while (finder_busy()) finder_step();
    assert(!finder_results(rows,LOOKUP_MAX));
    assert(!unlink(link) && !rmdir(path));
    snprintf(path,sizeof(path),"%s/saffron",home);
    assert(!mkdir(path,0700));
    finder_start(home,"SAFFRON");
    while (finder_busy()) finder_step();
    assert(finder_results(rows,LOOKUP_MAX)==1 && rows[0].action==OPEN_DIR);
    assert(!strcmp(rows[0].subtitle,path));
    finder_close();

    client=w;
    report=(lumen_work_t){.kind=LUMEN_WORK_TERM,.count=1};
    strcpy(report.paths[0],path);
    expected[0]=report.paths[0];
    assert(project_valid(&report));
    report.count=2;
    assert(!project_valid(&report));
    report.count=1;
    report.active=1;
    assert(!project_valid(&report));
    report.active=0;
    projects_start(c);
    /* An explicit side wins over a previous ordinary window of this kind. */
    int saved_x=w->x,saved_y=w->y;
    projects_forget(w,0);
    int placed=comp_place_window(c,w,LUMEN_WIN_FLAG_PREFER_RIGHT);
    int right_x=w->x;
    projects_present(c,w,0,placed);
    assert(placed && right_x>c->fb.w/2 && w->x==right_x);
    /* Closing a placed preview must not move the next ordinary window. */
    projects_forget(w,placed);
    projects_present(c,w,0,0);
    assert(w->x==saved_x && w->y==saved_y);
    assert(projects_save_session(c));
    snprintf(path,sizeof(path),"%s/.config/aegis/project-8",home);
    assert(access(path,F_OK)); /* off by default */
    lookup_t toggle={.action=TOGGLE_RESUME};
    projects_action(c,&toggle);
    assert(projects_save_session(c));
    assert(!access(path,F_OK));
    /* A project marker appearing later must not change a saved shell cwd. */
    char marker[256];
    snprintf(marker,sizeof(marker),"%s/Forge.ini",home);
    touch_file(marker);
    projects_start(c);
    assert(!unlink(marker));
    assert(starts==1);
    /* A matching session restore still takes precedence over the hint. */
    placed=comp_place_window(c,w,LUMEN_WIN_FLAG_PREFER_RIGHT);
    assert(placed && w->x==right_x);
    projects_present(c,w,starts,placed);
    assert(w->x==saved_x && w->y==saved_y);
    projects_reaped(1);

    /* Keep the original order, including a focused right pane and a
     * duplicate folder in a different tab. A second '+' cannot chain. */
    report.count=3;
    report.active=1;
    snprintf(report.paths[1],sizeof(report.paths[1]),"+%s",home);
    strcpy(report.paths[2],"+/");
    assert(!project_valid(&report));
    strcpy(report.paths[2],report.paths[0]);
    assert(project_valid(&report));
    char selected[258];
    snprintf(selected,sizeof(selected),"*%s",report.paths[1]);
    expected[1]=selected;
    expected[2]=report.paths[2];
    assert(projects_save_session(c));
    projects_start(c);
    assert(starts==2);
    projects_reaped(2);

    /* When only the right pane remains, it must launch as a standalone
     * folder and the compositor must still report the missing paths. */
    int before=c->nwindows;
    assert(!rmdir(report.paths[0]));
    expected[0]=home;
    expected[1]=expected[2]=NULL;
    projects_start(c);
    assert(starts==3 && c->nwindows==before+1 && c->focused && c->focused!=client);
    c->focused->on_key(c->focused,27);
    assert(c->nwindows==before);
    projects_reaped(3);
    assert(!mkdir(report.paths[0],0700));

    assert(!truncate(path,7));
    projects_start(c);
    assert(starts==3); /* don't launch a partial layout */
    assert(!unlink(path) && !mkdir(path,0700));
    int previous=c->nwindows;
    assert(!projects_save_session(c)); /* publication failed, cancel restart */
    assert(c->nwindows==previous+1 && c->focused && c->focused!=client);
    c->focused->on_key(c->focused,27);
    assert(c->nwindows==previous);
    assert(!rmdir(path));
    projects_action(c,&toggle);

    char src[256],makefile[256],main_c[256],entry[256],nested[256];
    snprintf(src,sizeof(src),"%s/src",home);
    snprintf(makefile,sizeof(makefile),"%s/Makefile",home);
    snprintf(main_c,sizeof(main_c),"%s/main.c",home);
    snprintf(entry,sizeof(entry),"%s/src/main.c",home);
    snprintf(nested,sizeof(nested),"%s/src/Makefile",home);
    assert(!mkdir(src,0700));
    touch_file(entry);
    expect_new(c,src,src,NULL); /* just a folder, even with a C file */
    touch_file(makefile);
    expect_new(c,src,home,entry); /* classic Make project */
    touch_file(nested);
    expect_new(c,src,src,entry); /* closest Makefile */
    touch_file(marker);
    touch_file(main_c);
    expect_new(c,src,home,main_c); /* explicit Forge project wins */
    assert(!unlink(main_c) && !unlink(entry));
    expect_new(c,src,home,makefile);
    assert(!unlink(makefile));
    expect_new(c,src,home,marker);
    assert(!unlink(marker) && !unlink(nested) && !rmdir(src));

    snprintf(path,sizeof(path),"%s/.config/aegis",home);
    assert(!rmdir(path)); /* no stranded temporary files */
    snprintf(path,sizeof(path),"%s/.config",home);
    assert(!rmdir(path) && !rmdir(report.paths[0]) && !rmdir(home));
    if (saved) { setenv("HOME",saved,1); free(saved); } else unsetenv("HOME");
    client=NULL;
    puts("finder and projects: PASS");
}
