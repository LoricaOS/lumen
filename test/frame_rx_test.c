#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "frame_rx.h"
static void pair(int sv[2]) { assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv)==0); assert(fcntl(sv[0],F_SETFL,O_NONBLOCK)==0); }
int main(void) {
    int sv[2], other[2]; pair(sv); pair(other);
    lumen_frame_rx_t rx={0}, other_rx={0};
    lumen_msg_hdr_t h={LUMEN_OP_DAMAGE, sizeof(lumen_damage_t)};
    lumen_damage_t d={123};
    /* A peer can pause at every header/body boundary without blocking. */
    assert(lumen_frame_receive(sv[0],&rx)==0);
    for(size_t i=0;i<sizeof(h);i++) {
        assert(write(sv[1],(char*)&h+i,1)==1);
        assert(lumen_frame_receive(sv[0],&rx)==0);
    }
    /* Another client progresses while the first has an incomplete body. */
    assert(write(other[1],&h,sizeof(h))==sizeof(h));
    assert(write(other[1],&d,sizeof(d))==sizeof(d));
    assert(lumen_frame_receive(other[0],&other_rx)==1);
    for(size_t i=0;i<sizeof(d);i++) {
        assert(write(sv[1],(char*)&d+i,1)==1);
        assert(lumen_frame_receive(sv[0],&rx)==(i+1==sizeof(d)?1:0));
    }
    assert(rx.hdr.op==h.op && memcmp(rx.body,&d,sizeof(d))==0);
    rx.header_used=rx.body_used=0;
    /* Multiple queued frames stay separate and are consumed one per call. */
    for(int i=0;i<2;i++) {
        assert(write(sv[1],&h,sizeof(h))==sizeof(h));
        assert(write(sv[1],&d,sizeof(d))==sizeof(d));
    }
    for(int i=0;i<2;i++) {assert(lumen_frame_receive(sv[0],&rx)==1);rx.header_used=rx.body_used=0;}
    h.len=LUMEN_FRAME_BODY_MAX+1;
    assert(write(sv[1],&h,sizeof(h))==sizeof(h));
    assert(lumen_frame_receive(sv[0],&rx)==-1);
    close(sv[0]);close(sv[1]);pair(sv);memset(&rx,0,sizeof(rx));
    assert(write(sv[1],&h,1)==1);
    close(sv[1]);assert(lumen_frame_receive(sv[0],&rx)==-1);
    close(sv[0]);close(other[0]);close(other[1]);
    puts("frame receive tests passed");
}
