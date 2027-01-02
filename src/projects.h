#ifndef LUMEN_PROJECTS_H
#define LUMEN_PROJECTS_H
#include "compositor.h"
#include "finder.h"

/* The launcher owns process accounting. The display server owns window data. */
uint64_t comp_open_args(compositor_t *, const char *app, const char **args);
const lumen_work_t *lumen_window_work(glyph_window_t *);
void lumen_activity_post(compositor_t *, lumen_activity_t *);
void lumen_media_key(void);
int project_valid(const lumen_work_t *);
void projects_start(compositor_t *);
int projects_save_session(compositor_t *);
int projects_list(compositor_t *, const char *, lookup_t *, int);
void projects_action(compositor_t *, const lookup_t *);
void projects_present(compositor_t *, glyph_window_t *, uint64_t, int placed);
void projects_reaped(uint64_t);
void projects_forget(compositor_t *,glyph_window_t *);
void projects_new(compositor_t *,const char *folder);
#endif
