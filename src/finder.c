/* Search only while the palette is open. No background database. */
#define _GNU_SOURCE
#include "finder.h"
#include <apps.h>
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

enum { DEPTH = 12, PER_PASS = 40, MAX_ENTRIES = 8192 };
static struct {
    char query[48], path[256];
    struct { DIR *dir; size_t prefix; } stack[DEPTH];
    int level, visited, count;
    lookup_t results[LOOKUP_MAX];
} scan;

static const struct { const char *page, *keywords; } settings[] = {
    {"Appearance","wallpaper theme dark light glass accent"},
    {"Desktop & Dock","motion shortcuts animations night light"},
    {"Pointer","mouse trackpad speed"},
    {"Terminal","font shell"},
    {"Network","internet wifi wi-fi ethernet"},
    {"Sound & Alerts","audio notifications volume"},
    {"Date & Time","clock timezone"},
    {"Storage","drives disks mounts"},
    {"Account","user login"},
    {"App Access","permissions"},
    {"System","about memory monitor"},
    {"Power","battery shutdown restart display dim blank screen timeout keep awake"}
};

/* Side-effect free decimal arithmetic. Reject partial expressions, excessive
 * nesting, range errors and division by zero. */
typedef struct { const char *p; int bad, ops; } expression_t;
static int peek(expression_t *e)
{
    while (*e->p == ' ') ++e->p;
    return *e->p;
}
static double expression(expression_t *e, int depth);
static double factor(expression_t *e, int depth)
{
    int sign = 1;
    if (peek(e)=='-' || *e->p=='+') sign = *e->p++ == '-' ? -1 : 1;
    if (peek(e)=='(' && depth < 8) {
        ++e->p;
        double v = expression(e,depth+1);
        if (peek(e)!=')') e->bad=1;
        else ++e->p;
        return sign*v;
    }
    if (!isdigit((unsigned char)*e->p) && *e->p!='.') { e->bad=1; return 0; }
    char *end;
    double v = strtod(e->p,&end);
    if (end==e->p || !isfinite(v)) e->bad=1;
    e->p=end;
    return sign*v;
}
static double term(expression_t *e, int depth)
{
    double v=factor(e,depth);
    while (!e->bad && (peek(e)=='*' || *e->p=='/')) {
        char op=*e->p++;
        ++e->ops;
        double b=factor(e,depth);
        if (op=='/' && !b) { e->bad=1; break; }
        v=op=='*' ? v*b : v/b;
    }
    return v;
}
static double expression(expression_t *e, int depth)
{
    double v=term(e,depth);
    while (!e->bad && (peek(e)=='+' || *e->p=='-')) {
        char op=*e->p++;
        ++e->ops;
        double b=term(e,depth);
        v=op=='+' ? v+b : v-b;
    }
    return v;
}
static void push(void)
{
    DIR *dir=opendir(scan.path);
    if (!dir) return;
    scan.stack[scan.level].dir=dir;
    scan.stack[scan.level++].prefix=strlen(scan.path);
}
void finder_close(void)
{
    while (scan.level) closedir(scan.stack[--scan.level].dir);
    scan.count=0;
}
void finder_start(const char *home,const char *query)
{
    finder_close();
    scan.visited=0;
    if (!query || !*query || strlen(query)>=sizeof(scan.query)) return;
    expression_t e={.p=query+(*query=='=')};
    double v=expression(&e,0);
    if (!e.bad && !peek(&e) && isfinite(v) && (e.ops || *query=='=')) {
        lookup_t *r=&scan.results[scan.count++];
        r->action=COPY_RESULT;
        snprintf(r->title,sizeof(r->title),"%.12g",v);
        snprintf(r->subtitle,sizeof(r->subtitle),"%s   ·   Enter to copy",query);
    }
    if (glyph_name_matches("Projects",query) || glyph_name_matches("Restore session",query))
        scan.results[scan.count++]=(lookup_t){SHOW_PROJECTS,"Projects","Saved layouts and session restoration",0};
    for (size_t i=0; i<sizeof(settings)/sizeof(*settings); ++i) {
        if (!glyph_name_matches(settings[i].page,query) &&
            !glyph_name_matches(settings[i].keywords,query)) continue;
        lookup_t *r=&scan.results[scan.count++];
        r->action=OPEN_SETTING;
        strcpy(r->title,settings[i].page);
        strcpy(r->subtitle,"System Settings");
    }
    if (!home || home[0]!='/' || !home[1] || strlen(home)>=sizeof(scan.path) || strlen(query)<2 || *query=='=') return;
    strcpy(scan.path,home);
    strcpy(scan.query,query);
    push();
}
int finder_busy(void) { return scan.level>0; }

int finder_step(void)
{
    int before=scan.count;
    for (int i=0; scan.level && i<PER_PASS; ++i) {
        if (++scan.visited>MAX_ENTRIES || scan.count==LOOKUP_MAX) {
            while (scan.level) closedir(scan.stack[--scan.level].dir);
            break;
        }
        DIR *dir=scan.stack[scan.level-1].dir;
        size_t n=scan.stack[scan.level-1].prefix;
        struct dirent *d=readdir(dir);
        if (!d) { closedir(dir); --scan.level; continue; }
        if (*d->d_name=='.' || n+1+strlen(d->d_name)>=sizeof(scan.path)) continue;
        scan.path[n]='/';
        strcpy(scan.path+n+1,d->d_name);
        struct stat st;
        if (lstat(scan.path,&st) || !(S_ISDIR(st.st_mode)||S_ISREG(st.st_mode))) continue;
        int folder=S_ISDIR(st.st_mode);
        if (glyph_name_matches(d->d_name,scan.query)) {
            lookup_t *r=&scan.results[scan.count++];
            r->action=folder ? OPEN_DIR : OPEN_FILE;
            snprintf(r->title,sizeof(r->title),"%.79s",d->d_name);
            strcpy(r->subtitle,scan.path);
        }
        if (folder && scan.level<DEPTH) push();
    }
    return scan.count!=before;
}
int finder_results(lookup_t *items,int capacity)
{
    int n=scan.count < capacity ? scan.count : capacity;
    if (n>0) memcpy(items,scan.results,n*sizeof(*items));
    return n;
}
