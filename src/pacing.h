#ifndef LUMEN_PACING_H
#define LUMEN_PACING_H

#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { FRAME_NS = (1000000000 + 30) / 60 };

typedef struct {
    uint64_t deadline, period, resample;
} frame_clock_t;

/* Zero disarms the animation timer. A new animation paints immediately.
 * Keep the original cadence across late wakeups, dropping missed frames.
 * Only ask for a new display snapshot at startup and once a second. */
static inline int frame_advance(frame_clock_t *clock, uint64_t now)
{
    if (now < clock->deadline) return 0;
    uint64_t interval = clock->period ? clock->period : FRAME_NS;
    uint64_t late = clock->deadline ? now - clock->deadline : 0;
    clock->deadline = now + interval - late % interval;
    return now >= clock->resample;
}

static inline int frame_timing(const char *text, uint64_t now, uint64_t *blank,
                               uint64_t *refresh, unsigned *stride)
{
    uint64_t rate = 0, stamp = 0;
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line,'\n');
        if (!end) return 0; /* truncated proc snapshot */
        const char *value = NULL;
        uint64_t *field = NULL;
        if (!strncmp(line,"refresh_millihz ",16)) {
            value = line + 16;
            field = &rate;
        } else if (!strncmp(line,"vblank_ns ",10)) {
            value = line + 10;
            field = &stamp;
        }
        if (field) {
            if (*field || *value < '0' || *value > '9') return 0;
            char *tail;
            errno = 0;
            *field = strtoull(value,&tail,10);
            if (errno || tail != end || !*field) return 0;
        }
        line = end + 1;
    }
    if (rate < 24000 || rate > 240000 || !stamp || stamp > now) return 0;
    *refresh = (1000000000000ULL + rate/2) / rate;
    if (now - stamp > 2 * *refresh) return 0;
    *blank = stamp;
    /* Use a whole number of scan periods, e.g. every other blank at 120 Hz. */
    *stride = rate < 60000 ? 1 : (unsigned)((rate + 30000) / 60000);
    return 1;
}

/* Sample after painting. The kernel timestamps the previous vertical blank
 * when the file is read, so now must also be taken after that read. */
static inline void frame_sync(frame_clock_t *clock, const char *text, uint64_t now)
{
    uint64_t blank, refresh;
    unsigned stride;
    clock->resample = now + 1000000000ULL;
    if (!frame_timing(text,now,&blank,&refresh,&stride)) {
        /* Leave the regular software timer undisturbed on older kernels. */
        if (clock->period) clock->deadline = now + FRAME_NS;
        clock->period = 0;
        return;
    }
    uint64_t period = refresh * stride;
    /* Keep the same phase on high refresh panels even if we sample on
     * a different member of a group of two or more vertical blanks. */
    if (period == clock->period && clock->deadline > now) {
        uint64_t count = (clock->deadline - blank + refresh/2) / refresh;
        uint64_t aligned = blank + count * refresh;
        if (aligned > now) {
            clock->deadline = aligned;
            return;
        }
    }
    clock->period = period;
    clock->deadline = blank + ((now - blank) / refresh + stride) * refresh;
}

/* Round up only at the poll boundary. Preserve the existing idle wakeup
 * for session maintenance (child exits, live preferences and quit timers). */
static inline int frame_wait_ms(uint64_t deadline, uint64_t now)
{
    if (!deadline) return 250;
    if (now >= deadline) return 0;
    return (int)((deadline - now + 999999) / 1000000);
}

#endif
