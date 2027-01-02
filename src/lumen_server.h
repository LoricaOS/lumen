/* lumen_server.h — Lumen external window server interface */
#ifndef LUMEN_SERVER_H
#define LUMEN_SERVER_H

#include "compositor.h"

#define LUMEN_MAX_CLIENTS MAX_WINDOWS

void lumen_pointer_modifiers(uint8_t bits);
int lumen_server_init(int bound_fd);
void lumen_server_greet(compositor_t *comp, int listen_fd);
int lumen_server_panels_visible(void);
int lumen_server_tick(compositor_t *comp, int listen_fd);
/* Ask the first unsaved document to resolve its close before session exit. */
int lumen_review_changes(compositor_t *comp);
int lumen_window_dirty_document(glyph_window_t *win);
/* Local keyboard only. Neither action is available over INVOKE. */
void lumen_quit_app(compositor_t *comp);
void lumen_check_quit(compositor_t *comp);
/* End this display's connections, without writing to the framebuffer. */
void lumen_server_disconnect(int reviewed);

/* Fill fds[] with every connected client fd (for the main loop's idle poll —
 * a client frame then wakes the loop instead of waiting out the idle sleep).
 * Returns the count written (≤ max). */
int lumen_server_collect_fds(int *fds, int max);

/* Notify a proxy window of focus change. win may be NULL or non-proxy (no-op). */
void lumen_proxy_notify_focus(glyph_window_t *win, int focused);

/* Ask a resizable proxy window to resize to a new client-area size. Sends
 * LUMEN_EV_RESIZED; the client answers with LUMEN_OP_RESIZE_BUFFER and both
 * sides remap. No-op for non-proxy/in-process windows. */
void lumen_proxy_request_resize(glyph_window_t *win, int cw, int ch);

/* Push the open-window list to the dock (panel clients). The compositor calls
 * this once per frame when comp->windows_changed is set. */
void lumen_server_push_window_list(compositor_t *comp);
void lumen_server_theme_changed(void);
int lumen_server_shutter(void);

/* Push the focused window's menu to the desktop shell (is_shell clients).
 * Same call site/trigger as lumen_server_push_window_list. */
void lumen_server_push_focused_menu(compositor_t *comp);
/* Explicit keyboard navigation of the supervised top bar. A zero key
 * cancels navigation. Returns nonzero if the key belongs to the bar. */
enum { SHELL_MENU_KEY = 0xf5 }; /* Alt+/; follows the four arrow codes */
int lumen_shell_key(compositor_t *comp, unsigned key);
/* A borrowed view of the focused application's published commands, valid
 * until the next server tick. Command dispatch rechecks membership. */
const lumen_set_menu_t *lumen_focused_menu(compositor_t *comp);
int lumen_run_command(compositor_t *comp, uint32_t command);

/* Drag-and-drop event delivery to proxy windows (called from the
 * compositor while it brokers a drag). x,y are window-local; the
 * helpers convert to client-area coords like mouse events do. */
void lumen_proxy_send_drag_over(glyph_window_t *win, int x, int y, uint8_t op);
void lumen_proxy_send_drag_leave(glyph_window_t *win);
void lumen_proxy_send_drop(glyph_window_t *win, int x, int y, uint8_t op,
                           const char *path);

#endif /* LUMEN_SERVER_H */
