#ifndef LUMEN_SWITCHER_H
#define LUMEN_SWITCHER_H

#include "compositor.h"

enum { SWITCHER_HOME = 0xf5, SWITCHER_END };

int switcher_active(void);
void switcher_open(compositor_t *c);
void switcher_projects(compositor_t *c);
int switcher_tick(compositor_t *c);
void switcher_commands(compositor_t *c);
void switcher_windows(compositor_t *c);
/* Alt+Tab steps 1 or -1. Zero ends a held selection. */
void switcher_cycle(compositor_t *c, int step);
void switcher_confirm(compositor_t *c, enum session_action action);
/* Invalidate both an unanswered request and an already selected action. */
void switcher_cancel_quit(compositor_t *c);
void switcher_refresh(compositor_t *c);
void switcher_key(compositor_t *c, unsigned char key);
void switcher_mouse(compositor_t *c, int pressed, int scroll, int moved);
void switcher_draw(compositor_t *c);

#endif
