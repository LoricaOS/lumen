/* Exercise the same sender on a nonblocking stream without a display. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

/* Positive steps limit a real write, negative steps inject errno. */
static const int *steps;
static int persistent_error;
static ssize_t stepped_write(int fd, const void *buf, size_t len)
{
    int step = steps && *steps ? *steps++ : -persistent_error;
    if (step < 0) {
        errno = -step;
        return -1;
    }
    if (step && len > (size_t)step) len = step;
    return write(fd, buf, len);
}

/* Interpose only this sender so the test also works with non-GNU linkers. */
#define write stepped_write
#include "key_write.h"
#undef write

static void check_key(int fd, unsigned key)
{
    lumen_msg_hdr_t hdr;
    lumen_key_event_t ev;
    assert(recv(fd, &hdr, sizeof(hdr), MSG_WAITALL) == sizeof(hdr));
    assert(hdr.op == LUMEN_EV_KEY && hdr.len == sizeof(ev));
    assert(recv(fd, &ev, sizeof(ev), MSG_WAITALL) == sizeof(ev));
    assert(ev.window_id == 7 && ev.keycode == key);
    assert(ev.pressed == 1 && ev.modifiers == 0);
}

int main(void)
{
    alarm(5);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(!fcntl(pair[0], F_SETFL, O_NONBLOCK));
    int fd = pair[0];

    /* Split both header and body, then verify the next frame is aligned. */
    steps = (int[]){ -EINTR, 3, -EAGAIN, sizeof(lumen_msg_hdr_t), -EINTR, 0 };
    lumen_write_key(&fd, 7, (char)0xf3);
    assert(!*steps);
    lumen_write_key(&fd, 7, 'a');
    check_key(pair[1], 0xf3);
    check_key(pair[1], 'a');

    /* A reader that stalls before the first byte can resume safely. */
    char buf[4096] = {0};
    size_t filled = 0;
    ssize_t n;
    while ((n = write(fd, buf, sizeof(buf))) > 0) filled += n;
    assert(filled && n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    lumen_write_key(&fd, 7, 'b');
    assert(fd == pair[0]);
    while (filled) {
        n = read(pair[1], buf, filled < sizeof(buf) ? filled : sizeof(buf));
        assert(n > 0);
        filled -= n;
    }
    lumen_write_key(&fd, 7, 'c');
    check_key(pair[1], 'c');
    close(fd);
    close(pair[1]);

    /* Failure inside either part must leave only a prefix followed by EOF. */
    for (int i = 0; i < 2; ++i) {
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        assert(!fcntl(pair[0], F_SETFL, O_NONBLOCK));
        fd = pair[0];
        int prefix = i ? sizeof(lumen_msg_hdr_t) + 1 : 2;
        steps = (int[]){ prefix, 0 };
        persistent_error = i ? EAGAIN : EPIPE;
        lumen_write_key(&fd, 7, 'd');
        assert(fd == -1);
        persistent_error = 0;
        lumen_write_key(&fd, 7, 'e');
        assert(read(pair[1], buf, sizeof(buf)) == prefix);
        assert(read(pair[1], buf, sizeof(buf)) == 0);
        close(pair[1]);
    }
    puts("key_write: PASS (short writes, EINTR, backpressure, partial frame close)");
}
