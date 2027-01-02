/* The packed asset must decode to the original desktop, including at
 * row boundaries where PNG's horizontal predictor starts over. */
#include <assert.h>
#include <image_load.h>
#include <stdio.h>

static void compare_raw(const char *original, const char *png, int icon)
{
    FILE *raw = fopen(original, "rb");
    assert(raw);
    uint32_t dims[2];
    assert(fread(dims, sizeof(dims), 1, raw) == 1);
    glyph_pixbuf_t image;
    assert((icon ? glyph_pixbuf_load_icon(png, &image)
                 : glyph_pixbuf_load_file(png, &image)) == 0);
    assert(dims[0] == (uint32_t)image.w && dims[1] == (uint32_t)image.h);
    for (int y = 0; y < image.h; ++y) {
        for (int x = 0; x < image.w; ++x) {
            uint32_t pixel;
            assert(fread(&pixel, sizeof(pixel), 1, raw) == 1);
            assert(image.px[y * image.w + x] == pixel);
        }
    }
    assert(fgetc(raw) == EOF && !ferror(raw));
    fclose(raw);
    glyph_pixbuf_free(&image);
}

int main(int argc, char **argv)
{
    assert(argc == 7);
    compare_raw(argv[1], argv[2], 0);
    /* The fast greeter path must preserve every raw pixel, including alpha. */
    compare_raw(argv[5], argv[6], 1);
    glyph_pixbuf_t image;
    uint32_t sky[2];
    for (int i = 0; i < 2; ++i) {
        assert(glyph_pixbuf_load_file(argv[3+i], &image) == 0);
        assert(image.w == 1280 && image.h == 800);
        sky[i] = image.px[0];
        glyph_pixbuf_free(&image);
    }
    assert(sky[0] != sky[1]);
    puts("wallpaper: PASS (Ridge XRGB round trip and both Afterglow prints)");
    return 0;
}
