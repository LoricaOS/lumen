#ifndef LUMEN_FINDER_H
#define LUMEN_FINDER_H
enum lookup_action {
    OPEN_FILE = 1, OPEN_DIR, OPEN_SETTING, COPY_RESULT, SHOW_PROJECTS,
    OPEN_PROJECT, SAVE_PROJECT, TOGGLE_RESUME, REOPEN_SESSION, FORGET_PROJECT
};
typedef struct {
    enum lookup_action action;
    char title[80], subtitle[256];
    int slot;
} lookup_t;
enum { LOOKUP_MAX = 40 };
/* One search for the active palette. Release all directory handles on close. */
void finder_start(const char *home, const char *query);
int finder_step(void);
int finder_busy(void);
int finder_results(lookup_t *items, int capacity);
void finder_close(void);
#endif
