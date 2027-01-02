#include "menu.h"
#include <lumen_client.h>
#include <stdio.h>
#include <string.h>

int menu_decode(const void *buf, uint32_t length, lumen_set_menu_t *menu)
{
    if (length != sizeof(*menu)) {
        dprintf(2, "[LUMEN-SRV] unsupported SET_MENU length %u; closing client\n", length);
        return -1;
    }
    memcpy(menu, buf, length);

    if (menu->col_count > LUMEN_MENU_MAX_COLS)
        menu->col_count = LUMEN_MENU_MAX_COLS;
    for (int i = 0; i < menu->col_count; ++i) {
        lumen_menu_col_t *col = &menu->cols[i];
        col->title[sizeof(col->title) - 1] = '\0';
        if (col->item_count > LUMEN_MENU_MAX_ITEMS)
            col->item_count = LUMEN_MENU_MAX_ITEMS;
        for (int j = 0; j < col->item_count; ++j)
            col->items[j].label[LUMEN_MENU_LABEL_LEN - 1] = '\0';
    }
    return 0;
}

int menu_read(int fd, uint32_t length, lumen_set_menu_t *menu)
{
    lumen_set_menu_t raw;
    if (length != sizeof(raw)) {
        dprintf(2, "[LUMEN-SRV] unsupported SET_MENU length %u; closing client\n", length);
        return -1;
    }
    if (lumen_read_full(fd, &raw, length)) return -1;
    return menu_decode(&raw, length, menu);
}

int menu_publish(int fd, lumen_set_menu_t *last, uint32_t gid,
                 const lumen_set_menu_t *menu)
{
    lumen_set_menu_t state = {0};
    if (menu && menu->col_count) {
        state = *menu;
        state.window_id = gid;
    }
    if (memcmp(last, &state, sizeof(state)) == 0) return 0;

    lumen_msg_hdr_t hdr = { LUMEN_EV_MENU_STATE, sizeof(state) };
    if (lumen_write_full(fd, &hdr, sizeof(hdr)) ||
        lumen_write_full(fd, &state, sizeof(state))) return -1;
    *last = state;
    return 0;
}

int menu_matches(const lumen_set_menu_t *shown, uint32_t target, uint32_t focused,
                 uint32_t command)
{
    if (!target || target != focused || target != shown->window_id) return 0;
    for (int i = 0; i < shown->col_count; ++i) {
        const lumen_menu_col_t *col = &shown->cols[i];
        for (int j = 0; j < col->item_count; ++j)
            if (*col->items[j].label && col->items[j].command == command) return 1;
    }
    return 0;
}

int menu_invoke(int fd, uint32_t window_id, uint32_t command)
{
    lumen_msg_hdr_t hdr = { LUMEN_EV_MENU_INVOKE, sizeof(lumen_menu_invoke_t) };
    lumen_menu_invoke_t ev = { window_id, command };
    if (lumen_write_full(fd, &hdr, sizeof(hdr))) return -1;
    return lumen_write_full(fd, &ev, sizeof(ev));
}
