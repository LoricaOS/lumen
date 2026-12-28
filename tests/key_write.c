/* Exercise the real callback on a nonblocking stream without a display. */
#include "../src/lumen_server.c"
#include <assert.h>

/* Positive steps limit a real write, negative steps inject errno. */
static const int *steps;
static int persistent_error;
ssize_t __real_write(int fd, const void *buf, size_t len);
ssize_t __wrap_write(int fd, const void *buf, size_t len)
{
    int step = steps && *steps ? *steps++ : -persistent_error;
    if (step < 0) {
        errno = -step;
        return -1;
    }
    if (step && len > (size_t)step) len = step;
    return __real_write(fd, buf, len);
}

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
    lumen_client_t cli = { .fd = pair[0] };
    proxy_window_t pw = { .client = &cli, .id = 7 };
    glyph_window_t win = { .priv = &pw };

    /* Split both header and body, then verify the next frame is aligned. */
    steps = (int[]){ -EINTR, 3, -EAGAIN, sizeof(lumen_msg_hdr_t), -EINTR, 0 };
    proxy_on_key(&win, (char)0xf3);
    assert(!*steps);
    proxy_on_key(&win, 'a');
    check_key(pair[1], 0xf3);
    check_key(pair[1], 'a');

    /* A reader that stalls before the first byte can resume safely. */
    char buf[4096] = {0};
    size_t filled = 0;
    ssize_t n;
    while ((n = write(cli.fd, buf, sizeof(buf))) > 0) filled += n;
    assert(filled && n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    proxy_on_key(&win, 'b');
    assert(cli.fd == pair[0]);
    while (filled) {
        n = read(pair[1], buf, filled < sizeof(buf) ? filled : sizeof(buf));
        assert(n > 0);
        filled -= n;
    }
    proxy_on_key(&win, 'c');
    check_key(pair[1], 'c');
    close(cli.fd);
    close(pair[1]);

    /* Failure inside either part must leave only a prefix followed by EOF. */
    for (int i = 0; i < 2; ++i) {
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        assert(!fcntl(pair[0], F_SETFL, O_NONBLOCK));
        cli.fd = pair[0];
        int prefix = i ? sizeof(lumen_msg_hdr_t) + 1 : 2;
        steps = (int[]){ prefix, 0 };
        persistent_error = i ? EAGAIN : EPIPE;
        proxy_on_key(&win, 'd');
        assert(cli.fd == -1);
        persistent_error = 0;
        proxy_on_key(&win, 'e');
        assert(read(pair[1], buf, sizeof(buf)) == prefix);
        assert(read(pair[1], buf, sizeof(buf)) == 0);
        close(pair[1]);
    }
    puts("key_write: PASS (short writes, EINTR, backpressure, partial frame close)");
}
