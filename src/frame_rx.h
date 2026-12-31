/* Incremental receive state for the nonblocking compositor event loop.
 * Never wait for a peer to finish a frame inside a tick. */
#ifndef LUMEN_FRAME_RX_H
#define LUMEN_FRAME_RX_H
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <lumen_proto.h>

#define LUMEN_FRAME_BODY_MAX 8192

typedef struct {
    lumen_msg_hdr_t hdr;
    size_t header_used, body_used;
    unsigned char body[LUMEN_FRAME_BODY_MAX];
} lumen_frame_rx_t;

/* 1: complete frame, 0: incomplete, -1: EOF/error/oversized frame.
 * Caller consumes hdr/body then resets the counters. At most one frame is
 * read, so an active client cannot monopolize a compositor tick. */
static int lumen_frame_receive(int fd, lumen_frame_rx_t *rx)
{
    while (rx->header_used < sizeof(rx->hdr)) {
        ssize_t n = read(fd, (char *)&rx->hdr + rx->header_used,
                         sizeof(rx->hdr) - rx->header_used);
        if (n > 0) { rx->header_used += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) return 0;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }
    if (rx->hdr.len > sizeof(rx->body)) return -1;
    while (rx->body_used < rx->hdr.len) {
        ssize_t n = read(fd, rx->body + rx->body_used,
                         rx->hdr.len - rx->body_used);
        if (n > 0) { rx->body_used += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) return 0;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }
    return 1;
}
#endif
