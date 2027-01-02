#ifndef LUMEN_STUDIO_H
#define LUMEN_STUDIO_H

#include "compositor.h"

/* Print Screen enters screenshot_take(). Alt+V opens the session clipboard.
 * While either overlay is open, only the studio receives pointer and keys. */
int studio_active(void);
void studio_history(compositor_t *c);
void studio_clip(compositor_t *c);
void studio_key(compositor_t *c, unsigned char key);
void studio_mouse(compositor_t *c, int pressed, int scroll, int moved);
void studio_draw(compositor_t *c);
void studio_reset(compositor_t *c);

/* Desktop callbacks. The path is borrowed for the duration of the call. */
void studio_saved(compositor_t *c, const char *path);
void studio_reveal(compositor_t *c, const char *path);

#endif
