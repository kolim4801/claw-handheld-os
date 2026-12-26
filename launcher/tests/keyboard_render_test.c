#include "keyboard_check.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "png-glyph.h"
#include "../assets/font-metrics.h"

static unsigned painted_pixels(cairo_surface_t *surface, unsigned *bad_color)
{
    cairo_surface_flush(surface);
    unsigned count = 0;
    unsigned char *data = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < 120; y++) {
        const uint32_t *row = (const uint32_t *)(data + y * stride);
        for (int x = 0; x < 320; x++) {
            uint32_t pixel = row[x];
            if (pixel >> 24) {
                count++;
                if ((pixel & 0xffff00) || (pixel & 0xff) != (pixel >> 24)) (*bad_color)++;
            }
        }
    }
    return count;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    struct png_font font = {0};
    CHECK(png_font_load(&font, "/missing/claw-atlas.png") != CAIRO_STATUS_SUCCESS);
    CHECK(!font.surface && !font.mask);
    CHECK(png_font_load(&font, argv[1]) == CAIRO_STATUS_SUCCESS);
    cairo_surface_t *loaded = font.surface;
    CHECK(png_font_has_codepoint(0x21e7));
    CHECK(png_font_has_codepoint(0x21eb));
    CHECK(png_font_has_codepoint(0x232b));
    CHECK(!png_font_has_codepoint(0x1e9e));
    CHECK(fabs(png_font_label_width("ABC") - 3 * claw_font_find_glyph('A')->advance) < 0.01);
    CHECK(fabs(png_font_label_width("äöü") - png_font_label_width("ABC")) < 0.01);
    /* Invalid and truncated UTF-8 consumes a byte and uses the raster replacement glyph. */
    CHECK(png_font_label_width("\xc3") > 0);
    CHECK(png_font_label_width("\xc0\xaf") > 0);
    CHECK(png_font_label_width("") == 0);

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 120);
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgba(cr, 0, 0, 1, 1);
    png_font_draw(cr, &font, "Ä→⇧⌫", 30, 20, 180, 70, 5, 37.333333);
    unsigned bad_color = 0;
    unsigned first_count = painted_pixels(surface, &bad_color);
    CHECK(first_count > 200 && bad_color == 0);
    /* No image reload per key draw, and wide labels fit without spilling outside the box. */
    png_font_draw(cr, &font, "CloseTab", 230, 20, 60, 70, 5, 37.333333);
    CHECK(font.surface == loaded);
    CHECK(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
    cairo_surface_flush(surface);
    int stride = cairo_image_surface_get_stride(surface);
    unsigned char *data = cairo_image_surface_get_data(surface);
    for (int y = 0; y < 120; y++) {
        uint32_t *row = (uint32_t *)(data + y * stride);
        for (int x = 0; x < 320; x++) {
            if (x < 30 || x >= 290 || y < 20 || y >= 90) CHECK(row[x] == 0);
        }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    png_font_close(&font);
    png_font_close(&font);
    CHECK(!font.surface && !font.mask);
    puts("PNG keyboard rendering, UTF-8, tint, clipping and atlas reuse checks passed");
    return 0;
}
