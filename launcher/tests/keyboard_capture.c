/* Offscreen rendering through the production keyboard/Cairo code, without opening Wayland. */
#include <stdio.h>
#include <stdlib.h>
#include "keyboard_check.h"
#include <linux/input-event-codes.h>
#include "keyboard.h"

static Color rgb(unsigned r, unsigned g, unsigned b)
{
    Color color = {.bgra = {b, g, r, 255}};
    return color;
}

static uint32_t pixel(cairo_surface_t *surface, unsigned x, unsigned y)
{
    cairo_surface_flush(surface);
    unsigned char *data = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    return ((uint32_t *)(data + y * stride))[x];
}

static unsigned color_count(cairo_surface_t *surface, const struct key *key, uint32_t color)
{
    unsigned count = 0;
    for (unsigned y = key->y + 4; y < key->y + key->h - 4; y++)
        for (unsigned x = key->x + 4; x < key->x + key->w - 4; x++)
            count += pixel(surface, x, y) == color;
    return count;
}

static void check_focus_style(struct kbd *keyboard, cairo_surface_t *surface)
{
    struct key *focus = keyboard->controller_focus;
    CHECK(focus);
    CHECK(pixel(surface, focus->x + 6, focus->y + 6) == 0xff271f15);
    CHECK(color_count(surface, focus, 0xffd8b477) > 20);
    /* Selection has no colored border or bar; the ordinary key gutters remain. */
    for (unsigned x = focus->x + 1; x < focus->x + focus->w - 1; x++) {
        CHECK(pixel(surface, x, focus->y + 1) == 0xff060606);
        CHECK(pixel(surface, x, focus->y + focus->h - 2) == 0xff060606);
    }
    for (unsigned y = focus->y + 1; y < focus->y + focus->h - 1; y++) {
        CHECK(pixel(surface, focus->x + 1, y) == 0xff060606);
        CHECK(pixel(surface, focus->x + focus->w - 2, y) == 0xff060606);
    }
    /* Holding a key still uses press feedback; release restores the flat selected fill. */
    keyboard->show_highlight = true;
    kbd_draw_key(keyboard, focus, Press);
    CHECK(pixel(surface, focus->x + 6, focus->y + 6) == 0xff584935);
    CHECK(color_count(surface, focus, 0xffd8b477) > 20);
    kbd_draw_key(keyboard, focus, Unpress);
    CHECK(pixel(surface, focus->x + 6, focus->y + 6) == 0xff271f15);
    /* Non-selected touch/modifier highlight and normal fills remain distinct. */
    struct key *other = &keyboard->layout->keys[0];
    CHECK(other != focus || keyboard->layout->keys[1].type != EndRow);
    if (other == focus) other++;
    kbd_draw_key(keyboard, other, Press);
    CHECK(pixel(surface, other->x + 6, other->y + 6) == 0xff584935);
    kbd_draw_key(keyboard, other, Unpress);
    CHECK(pixel(surface, other->x + 6, other->y + 6) == 0xff0d0b09);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    const unsigned width = 1280, height = 360;
    struct drw context = {0};
    png_font_defer(&context.glyphs, argv[1]);
    CHECK(!context.glyphs.surface && !context.glyphs.mask);
    struct drwbuf buffer = {0};
    buffer.cairo_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    buffer.cairo = cairo_create(buffer.cairo_surf);
    cairo_set_antialias(buffer.cairo, CAIRO_ANTIALIAS_NONE);
    struct drwsurf surface = {.width=width, .height=height, .scale=1,
        .ctx=&context, .back_buffer=&buffer, .display_buffer=&buffer, .released=true};
    surface.damage = cairo_region_create();
    surface.backport_damage = cairo_region_create();
    struct clr_scheme schemes[2] = {0};
    for (unsigned i = 0; i < 2; i++) {
        schemes[i].bg = rgb(6, 6, 6);
        schemes[i].fg = rgb(13, 11, 9);
        schemes[i].high = rgb(88, 73, 53);
        schemes[i].text = i ? rgb(216,180,119) : rgb(242,235,222);
        schemes[i].text_press = rgb(242,235,222);
        schemes[i].text_swipe = schemes[i].text;
        schemes[i].glyph_size = 37.333333;
    }
    struct kbd keyboard = {.w=width,.h=height,.scale=1,.schemes=schemes,.surf=&surface};
    enum layout_id ids[] = {German,Coding,Shortcuts};
    cairo_surface_t *cached_atlas = NULL;
    for (unsigned i = 0; i < 3; i++) {
        keyboard.layout = &layouts[ids[i]];
        kbd_init_layout(keyboard.layout, width, height);
        kbd_reset_focus(&keyboard);
        kbd_draw_layout(&keyboard);
        CHECK(context.glyphs.status == CAIRO_STATUS_SUCCESS && context.glyphs.surface);
        if (cached_atlas) CHECK(context.glyphs.surface == cached_atlas);
        cached_atlas = context.glyphs.surface;
        check_focus_style(&keyboard, buffer.cairo_surf);
        char output[4096];
        snprintf(output, sizeof(output), "%s-%s.png", argv[2], keyboard.layout->name);
        if (cairo_surface_write_to_png(buffer.cairo_surf, output) != CAIRO_STATUS_SUCCESS) return 4;
    }
    cairo_region_destroy(surface.damage);
    cairo_region_destroy(surface.backport_damage);
    cairo_destroy(buffer.cairo);
    cairo_surface_destroy(buffer.cairo_surf);
    png_font_close(&context.glyphs);
    return 0;
}
