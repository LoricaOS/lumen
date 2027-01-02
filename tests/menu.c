/* Exercise the real Glyph client and the server's wire adapters over a
 * stream. No compositor, framebuffer, or guest-specific socket paths. */
#include "menu.h"
#include <lumen_client.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static lumen_set_menu_t receive_menu(int fd, uint32_t gid)
{
    lumen_event_t ev;
    assert(lumen_wait_event(fd, &ev, 500) == 1);
    assert(ev.type == LUMEN_EV_MENU_STATE && ev.window_id == gid);
    return *ev.menu_state.menu;
}

static void check_bounds(int app, int server, lumen_set_menu_t *menu)
{
    /* Reject the v1 layout before waiting for any body bytes. */
    assert(menu_read(server, 4360, menu) < 0);
    lumen_set_menu_t request = {
        .window_id = 1, .col_count = 8,
        .cols = {
            { .title = "File", .item_count = 1, .items = {{"New Folder...", 1}} },
            { .title = "Edit", .item_count = 16, .items = {{"Copy", 5}, [11] = {"Last", 17}} }
        }
    };
    assert(!lumen_write_full(app, &request, sizeof(request)));
    assert(!menu_read(server, sizeof(request), menu));
    assert(menu->window_id == 1 && menu->col_count == 6);
    assert(!strcmp(menu->cols[1].title, "Edit"));
    assert(menu->cols[1].item_count == 12);
    assert(menu->cols[1].items[11].command == 17);
}

int main(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    int client = pair[0], server = pair[1];
    /* A broken adapter must fail the test, not hang on missing bytes. */
    alarm(5);
    lumen_set_menu_t menu, last = {0}, restarted = {0};
    check_bounds(client, server, &menu);
    assert(!menu_publish(server, &last, 20, &menu));
    lumen_set_menu_t bar = receive_menu(client, 20);
    assert(!strcmp(bar.cols[1].items[0].label, "Copy"));

    /* The same content should not flood the bar. Another process's
     * window 1, or a fresh bar connection, still needs a full snapshot. */
    assert(!menu_publish(server, &last, 20, &menu));
    lumen_event_t ev;
    assert(lumen_poll_event(client, &ev) == 0);
    assert(!menu_publish(server, &last, 21, &menu));
    receive_menu(client, 21);
    assert(!menu_publish(server, &restarted, 21, &menu));
    receive_menu(client, 21);

    lumen_window_t editor = { .fd = client, .id = 1 };
    glyph_menu_reset(&menu, editor.id);
    int col = glyph_menu_add_col(&menu, "File");
    glyph_menu_add_item(&menu, col, "Save", 42);
    glyph_menu_add_item(&menu, col, "Go to Line", LUMEN_CTRL_SHIFT('G'));
    lumen_window_set_menu(&editor, &menu);
    lumen_msg_hdr_t hdr;
    assert(!lumen_read_full(server, &hdr, sizeof(hdr)));
    assert(hdr.op == LUMEN_OP_SET_MENU && hdr.len == 2504);
    assert(!menu_read(server, hdr.len, &menu));
    assert(!menu_publish(server, &last, 21, &menu));
    bar = receive_menu(client, 21);
    assert(!strcmp(bar.cols[0].items[0].label, "Save"));
    assert(!lumen_invoke_focused_menu(client, bar.cols[0].items[0].command));
    assert(!lumen_read_full(server, &hdr, sizeof(hdr)));
    lumen_invoke_focused_menu_t selection;
    assert(hdr.op == LUMEN_OP_INVOKE_FOCUSED_MENU && hdr.len == sizeof(selection));
    assert(!lumen_read_full(server, &selection, sizeof(selection)));
    assert(menu_matches(&last, 21, 21, selection.command));
    assert(!menu_matches(&last, 0, 21, selection.command));
    assert(!menu_matches(&last, 21, 22, selection.command));
    assert(!menu_matches(&last, 20, 20, selection.command));
    assert(!menu_matches(&last, 21, 21, 99));
    assert(menu_matches(&last, 21, 21, LUMEN_CTRL_SHIFT(7)));
    assert(!menu_matches(&last, 21, 22, LUMEN_CTRL_SHIFT('G')));
    assert(!menu_matches(&last, 21, 21, LUMEN_CTRL_SHIFT('F')));
    glyph_menu_add_sep(&last, 0);
    assert(!menu_matches(&last, 21, 21, last.cols[0].items[2].command));
    assert(!menu_invoke(server, menu.window_id, selection.command));
    assert(lumen_wait_event(client, &ev, 500) == 1);
    assert(ev.type == LUMEN_EV_MENU_INVOKE && ev.window_id == 1 && ev.menu.command == 42);

    assert(!menu_publish(server, &last, 0, NULL));
    assert(receive_menu(client, 0).col_count == 0);
    assert(menu_read(server, 2503, &menu) < 0);
    close(client);
    close(server);
    puts("menu: PASS (v2 bounds, handoff, panel restart, invoke, clear, incompatible size)");
}
