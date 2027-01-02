/* RGB8 PNG streaming writer for the compositor. Glyph includes a decoder
 * only. Use stored DEFLATE blocks so saving needs at most one row and no
 * new package dependency. Each IDAT contributes to the same zlib stream. */
#ifndef LUMEN_SHOT_PNG_H
#define LUMEN_SHOT_PNG_H

#include <draw.h>
#include <stdlib.h>
#include <stdio.h>

static void png_be32(unsigned char *p, uint32_t v)
{
    p[0] = v>>24; p[1] = v>>16; p[2] = v>>8; p[3] = v;
}

static int png_chunk(FILE *file, const char *type, const unsigned char *data, unsigned n)
{
    static uint32_t table[256];
    if (!table[1]) {
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t v = i;
            for (int j = 0; j < 8; ++j) v = (v>>1) ^ ((v&1) ? 0xedb88320u : 0);
            table[i] = v;
        }
    }
    uint32_t crc = ~0u;
    for (int i = 0; i < 4; ++i) crc = table[(crc ^ type[i]) & 255] ^ (crc>>8);
    for (unsigned i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 255] ^ (crc>>8);
    unsigned char len[4], sum[4];
    png_be32(len,n);
    png_be32(sum,~crc);
    return fwrite(len,1,4,file)==4 && fwrite(type,1,4,file)==4 &&
           (!n || fwrite(data,1,n,file)==n) && fwrite(sum,1,4,file)==4;
}

static int shot_png(FILE *file, const surface_t *s)
{
    if (s->w < 1 || s->w > (65535-1)/3 || s->h < 1) return 0;
    unsigned char ihdr[13] = { [8]=8,[9]=2 };
    png_be32(ihdr,s->w);
    png_be32(ihdr+4,s->h);
    if (fwrite("\211PNG\r\n\032\n",1,8,file) != 8 ||
        !png_chunk(file,"IHDR",ihdr,13)) return 0;
    unsigned bytes = 1+3*s->w;
    unsigned char *buf = malloc(2+5+bytes+4);
    if (!buf) return 0;
    uint32_t a = 1, b = 0;
    int good = 1;
    for (int y = 0; y < s->h && good; ++y) {
        int last = y == s->h-1;
        unsigned char *p = buf;
        if (!y) { *p++ = 0x78; *p++ = 0x01; }
        *p++ = last;
        *p++ = bytes; *p++ = bytes>>8;
        *p++ = ~bytes; *p++ = (~bytes)>>8;
        const unsigned char *row = p;
        *p++ = 0; /* no filter */
        const uint32_t *src = s->buf + (size_t)y*s->pitch;
        for (int x = 0; x < s->w; ++x) {
            *p++ = src[x]>>16; *p++ = src[x]>>8; *p++ = src[x];
        }
        for (; row < p; ++row) {
            a += *row;
            if (a >= 65521) a -= 65521;
            b += a;
            if (b >= 65521) b -= 65521;
        }
        if (last) { png_be32(p,b<<16|a); p += 4; }
        good = png_chunk(file,"IDAT",buf,(unsigned)(p-buf));
    }
    free(buf);
    return good && png_chunk(file,"IEND",NULL,0);
}
#endif
