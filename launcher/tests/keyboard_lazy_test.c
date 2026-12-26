/* Real Cairo decoding and rendering, with a counter around the PNG decode entry point. */
#include "keyboard_check.h"
#include <cairo.h>
#include <stdio.h>
#include "png-glyph.h"

static unsigned decodes;
static cairo_surface_t *counted_decode(const char *path)
{
    decodes++;
    return cairo_image_surface_create_from_png(path);
}

#define cairo_image_surface_create_from_png counted_decode
#include "../keyboard/png-glyph.c"
#undef cairo_image_surface_create_from_png

static unsigned painted_pixels(cairo_surface_t *surface)
{
    cairo_surface_flush(surface);
    unsigned count = 0;
    unsigned char *data = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < 120; y++) {
        const uint32_t *row = (const uint32_t *)(data + y * stride);
        for (int x = 0; x < 320; x++) count += (row[x] >> 24) != 0;
    }
    return count;
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    struct png_font font = {0};
    png_font_defer(&font, argv[1]);
    CHECK(!font.surface && !font.mask && decodes == 0);
    CHECK(png_font_label_width("Ä→⇧⌫") > 0 && decodes == 0);
    CHECK(png_font_has_codepoint(0x21e7) && decodes == 0);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 120);
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgb(cr, 1, 1, 1);
    png_font_draw(cr, &font, "", 20, 20, 180, 70, 5, 37.333333);
    png_font_draw(cr, &font, "A", 20, 20, 10, 70, 5, 37.333333);
    png_font_draw(cr, &font, "A", 20, 20, 180, 70, 5, 0);
    CHECK(!font.surface && !font.mask && decodes == 0);
    CHECK(painted_pixels(surface) == 0);

    png_font_draw(cr, &font, "Ä→⇧⌫", 20, 20, 180, 70, 5, 37.333333);
    CHECK(decodes == 1 && font.status == CAIRO_STATUS_SUCCESS);
    CHECK(font.surface && font.mask && painted_pixels(surface) > 200);
    cairo_surface_t *cached_surface = font.surface;
    cairo_pattern_t *cached_mask = font.mask;
    for (unsigned i = 0; i < 8; i++)
        png_font_draw(cr, &font, "CloseTab", 200, 20, 100, 70, 5, 37.333333);
    CHECK(decodes == 1 && font.surface == cached_surface && font.mask == cached_mask);

    /* Decode errors are retained so drawing more keys does not repeat failed reads. */
    png_font_defer(&font, "/missing/claw-keyboard-glyphs.png");
    CHECK(!font.surface && !font.mask && decodes == 1);
    png_font_draw(cr, &font, "A", 20, 20, 180, 70, 5, 37.333333);
    CHECK(font.status == CAIRO_STATUS_FILE_NOT_FOUND && decodes == 2);
    png_font_draw(cr, &font, "B", 20, 20, 180, 70, 5, 37.333333);
    CHECK(font.status == CAIRO_STATUS_FILE_NOT_FOUND && decodes == 2);
    CHECK(cairo_status(cr) == CAIRO_STATUS_SUCCESS);

    png_font_defer(&font, argv[2]);
    png_font_draw(cr, &font, "A", 20, 20, 180, 70, 5, 37.333333);
    CHECK(font.status == CAIRO_STATUS_READ_ERROR && decodes == 3);
    CHECK(!font.surface && !font.mask);
    png_font_draw(cr, &font, "B", 20, 20, 180, 70, 5, 37.333333);
    CHECK(decodes == 3);

    /* Reinitializing after a bad path clears its error and permits a fresh successful draw. */
    png_font_defer(&font, argv[1]);
    CHECK(font.status == CAIRO_STATUS_SUCCESS && decodes == 3);
    png_font_draw(cr, &font, "A", 20, 20, 180, 70, 5, 37.333333);
    CHECK(font.status == CAIRO_STATUS_SUCCESS && font.mask && decodes == 4);
    png_font_close(&font);
    png_font_close(&font);
    CHECK(!font.surface && !font.mask && !font.path);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    puts("PNG keyboard hidden-first, first-render-once, cache and decode-error checks passed");
    return 0;
}
