/* Key events must survive short writes on a nonblocking socket. */
#ifndef LUMEN_KEY_WRITE_H
#define LUMEN_KEY_WRITE_H

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <unistd.h>
#include <lumen_proto.h>

static void lumen_write_key(int *connection, uint32_t window_id, char key)
{
    int fd = *connection;
    if (fd < 0) return;
    struct {
        lumen_msg_hdr_t hdr;
        lumen_key_event_t ev;
    } frame = {
        { LUMEN_EV_KEY, sizeof(frame.ev) },
        { .window_id = window_id, .keycode = (uint8_t)key, .pressed = 1 }
    };

    /* Accepted sockets are nonblocking. Share a small retry budget across
     * the whole frame, even if poll repeatedly reports a writable socket. */
    size_t sent = 0;
    int retries = 4;
    while (sent < sizeof(frame)) {
        ssize_t n = write(fd, (const uint8_t *)&frame + sent, sizeof(frame) - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n == 0 || retries == 0) break;
        --retries;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) break;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        if (poll(&pfd, 1, 1) < 0 && errno != EINTR) break;
    }
    /* Only an entirely unsent key can be dropped without losing framing. */
    if (sent && sent < sizeof(frame)) {
        close(fd);
        *connection = -1;
    }
}

#endif
