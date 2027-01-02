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

void comp_levels_draw(compositor_t *c) { (void)c; }
uint64_t comp_open_args(compositor_t *c, const char *app, const char **args)
{
    (void)c;
    if (!client) return 0;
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
    assert(projects_save_session(c));
    snprintf(path,sizeof(path),"%s/.config/aegis/project-8",home);
    assert(access(path,F_OK)); /* off by default */
    lookup_t toggle={.action=TOGGLE_RESUME};
    projects_action(c,&toggle);
    assert(projects_save_session(c));
    assert(!access(path,F_OK));
    projects_start(c);
    assert(starts==1);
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
    snprintf(path,sizeof(path),"%s/.config/aegis",home);
    assert(!rmdir(path)); /* no stranded temporary files */
    snprintf(path,sizeof(path),"%s/.config",home);
    assert(!rmdir(path) && !rmdir(report.paths[0]) && !rmdir(home));
    if (saved) { setenv("HOME",saved,1); free(saved); } else unsetenv("HOME");
    client=NULL;
    puts("finder and projects: PASS");
}
