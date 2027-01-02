#include "pacing.h"
#include <assert.h>
#include <stdio.h>

static void fallback(void)
{
    const uint64_t ms = 1000000, start = 1995000000;
    assert(frame_wait_ms(0,start) == 250);
    frame_clock_t clock = {0};
    assert(frame_advance(&clock,start));
    frame_sync(&clock,"backend virtio\n",start+6*ms);
    uint64_t due = clock.deadline;
    assert(due == start+FRAME_NS);
    assert(frame_wait_ms(due,start) == 17);
    assert(frame_wait_ms(due,start+6*ms) == 11);
    assert(frame_wait_ms(due,due-1) == 1);
    assert(frame_wait_ms(due,due) == 0);
    assert(frame_wait_ms(due,due+1) == 0);

    /* A busy input queue does not move the deadline. */
    for (int i = 1; i <= 16; ++i) {
        assert(!frame_advance(&clock,start+i*ms));
        assert(clock.deadline == due);
    }

    /* A late paint skips expired deadlines, without replaying missed ticks. */
    frame_clock_t late = clock;
    assert(!frame_advance(&late,due+3*FRAME_NS+ms));
    assert(late.deadline == due+4*FRAME_NS);
    assert(frame_advance(&late,due+360000ULL*FRAME_NS));
    assert(late.deadline == due+360001ULL*FRAME_NS);

    /* Simulate variable paint times and millisecond poll rounding. */
    uint64_t now = start;
    for (int i = 1; i <= 600; ++i) {
        now += (i%13)*ms;
        now += frame_wait_ms(due,now)*ms;
        assert(now >= due && now < due+ms);
        if (frame_advance(&clock,now)) frame_sync(&clock,NULL,now);
        due = clock.deadline;
    }
    assert(now >= start+10000*ms && now < start+10002*ms);
}

static void samples(void)
{
    const char *bad[] = {
        NULL, "", "refresh_millihz 60000\n", "vblank_ns 500000000\n",
        "refresh_millihz 60000\nvblank_ns 0\n",
        "refresh_millihz 60000\nvblank_ns 500000001\n", /* future */
        "refresh_millihz 60000\nvblank_ns 400000000\n", /* stale */
        "refresh_millihz 60000\nvblank_ns 500000000",
        "refresh_millihz 60000\nvblank_ns 500000000x\n",
        "refresh_millihz 60000\nvblank_ns 500000000\nvblank_ns 500000000\n",
        "refresh_millihz +60000\nvblank_ns 500000000\n",
        "refresh_millihz 23999\nvblank_ns 500000000\n",
        "refresh_millihz 240001\nvblank_ns 500000000\n",
        "refresh_millihz 18446744073709611616\nvblank_ns 500000000\n",
    };
    frame_clock_t clock = {0};
    for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        frame_sync(&clock,bad[i],500000000);
        assert(!clock.period);
    }
    frame_sync(&clock,"device panel\nvblank_ns 483340000\n"
               "refresh_millihz 59940\nscanline 123\n",500000000);
    assert(clock.period == 16683350 && clock.deadline == 500023350);
    frame_sync(&clock,NULL,1500000000);
    assert(!clock.period && clock.deadline == 1500000000+FRAME_NS);
}

static void cadence(void)
{
    const struct { unsigned rate, stride; } cases[] = {
        {24000,1}, {60000,1}, {90000,2}, {120000,2},
        {144000,2}, {165000,3}, {240000,4},
    };
    const uint64_t start = 1000000000;
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        char snapshot[96];
        unsigned rate = cases[i].rate;
        uint64_t period = (1000000000000ULL + rate/2)/rate * cases[i].stride;
        snprintf(snapshot,sizeof(snapshot),"refresh_millihz %u\nvblank_ns 1000000000\n",rate);
        frame_clock_t clock = {0};
        assert(frame_advance(&clock,start));
        frame_sync(&clock,snapshot,start+1000000);
        assert(clock.period == period && clock.deadline == start+period);
        assert(!frame_advance(&clock,start+4*period+1000000));
        assert(clock.deadline == start+5*period);
    }

    /* Sample on an odd blank after a second of even-blank frames. */
    const uint64_t refresh = 8333333;
    frame_clock_t clock = {0};
    frame_sync(&clock,"refresh_millihz 120000\nvblank_ns 1000000000\n",start);
    for (unsigned i = 1; i <= 60; ++i)
        assert(!frame_advance(&clock,start+2*i*refresh));
    assert(frame_advance(&clock,start+122*refresh));
    assert(clock.deadline == start+124*refresh);
    uint64_t odd = start+123*refresh+10000;
    char snapshot[96];
    snprintf(snapshot,sizeof(snapshot),"refresh_millihz 120000\nvblank_ns %llu\n",
             (unsigned long long)odd);
    frame_sync(&clock,snapshot,odd+1);
    assert(clock.deadline == odd+refresh);
}

int main(void)
{
    fallback();
    samples();
    cadence();
    puts("PACING: PASS (idle, input, overruns, 60 Hz fallback and 24-240 Hz display timing)");
}
