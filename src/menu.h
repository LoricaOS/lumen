/* Menu wire adapters. Applications use connection-local window IDs; the
 * desktop shell needs an identity that survives switching connections. */
#ifndef LUMEN_MENU_H
#define LUMEN_MENU_H

#include <lumen_proto.h>

/* Read a SET_MENU body into the current layout. Reject unknown lengths
 * before reading; the caller must then disconnect the sender. */
int menu_read(int fd, uint32_t length, lumen_set_menu_t *menu);
int menu_decode(const void *buf, uint32_t length, lumen_set_menu_t *menu);

/* Each shell connection owns its own initially empty last snapshot.
 * NULL or a menu with no columns clears the bar. */
int menu_publish(int fd, lumen_set_menu_t *last, uint32_t gid,
                 const lumen_set_menu_t *menu);

/* Require the original displayed window and an actual (non-separator)
 * command. Application-local numbers can coincide across clients. */
int menu_matches(const lumen_set_menu_t *shown, uint32_t target, uint32_t focused,
                 uint32_t command);

/* This ID belongs to the receiving application, not to the desktop. */
int menu_invoke(int fd, uint32_t window_id, uint32_t command);

#endif
