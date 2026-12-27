#define _GNU_SOURCE

#include <cairo.h>
#include <errno.h>
#include <glib.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-client-protocol.h"

enum {
    CAPTION_LIMIT = 4096,
    SURFACE_HEIGHT = 112,
    BOTTOM_MARGIN = 48,
    BUFFER_LIMIT = 3,
    MAX_SURFACE_WIDTH = 16384,
    OUTPUT_LIMIT = 8,
};

struct output {
    struct overlay *overlay;
    struct wl_output *proxy;
    uint32_t global;
    char *name;
};

struct overlay {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *shell;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct output outputs[OUTPUT_LIMIT];
    struct wl_output *bound_output;
    char *text;
    char input[CAPTION_LIMIT];
    size_t input_size;
    int width;
    int height;
    unsigned buffers_in_use;
    bool dirty;
};

static struct wl_output *preferred_output(struct overlay *overlay)
{
    struct wl_output *internal = NULL;
    for (size_t i = 0; i < OUTPUT_LIMIT; i++) {
        const struct output *output = &overlay->outputs[i];
        if (!output->name || !*output->name)
            continue;
        if (strcmp(output->name, "eDP-1") != 0)
            return output->proxy;
        internal = output->proxy;
    }
    return internal;
}

static void remove_surface(struct overlay *overlay)
{
    if (overlay->layer) {
        zwlr_layer_surface_v1_destroy(overlay->layer);
        overlay->layer = NULL;
    }
    if (overlay->surface) {
        wl_surface_destroy(overlay->surface);
        overlay->surface = NULL;
    }
    overlay->width = 0;
    overlay->height = 0;
    overlay->bound_output = NULL;
}

static void configure(void *data, struct zwlr_layer_surface_v1 *layer,
                      uint32_t serial, uint32_t width, uint32_t height)
{
    struct overlay *overlay = data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (width > MAX_SURFACE_WIDTH || height > 2 * SURFACE_HEIGHT)
        return;

    const int new_height = height ? (int)height : SURFACE_HEIGHT;
    if (overlay->width != (int)width || overlay->height != new_height) {
        overlay->width = (int)width;
        overlay->height = new_height;
        overlay->dirty = true;
    }
}

static void closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
    (void)layer;
    struct overlay *overlay = data;
    remove_surface(overlay);
    /* A new caption can map a new surface after the output changes. */
    overlay->dirty = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = configure,
    .closed = closed,
};

static bool create_surface(struct overlay *overlay)
{
    overlay->surface = wl_compositor_create_surface(overlay->compositor);
    if (!overlay->surface)
        return false;

    struct wl_region *empty = wl_compositor_create_region(overlay->compositor);
    if (!empty)
        return false;
    wl_surface_set_input_region(overlay->surface, empty);
    wl_region_destroy(empty);

    overlay->bound_output = preferred_output(overlay);
    overlay->layer = zwlr_layer_shell_v1_get_layer_surface(
        overlay->shell, overlay->surface, overlay->bound_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "claw-captions");
    if (!overlay->layer)
        return false;

    zwlr_layer_surface_v1_add_listener(overlay->layer, &layer_listener, overlay);
    zwlr_layer_surface_v1_set_size(overlay->layer, 0, SURFACE_HEIGHT);
    zwlr_layer_surface_v1_set_anchor(
        overlay->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                            ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    zwlr_layer_surface_v1_set_margin(overlay->layer, 0, 0, BOTTOM_MARGIN, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(overlay->layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        overlay->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(overlay->surface);
    return true;
}

static void buffer_released(void *data, struct wl_buffer *buffer)
{
    struct overlay *overlay = data;
    wl_buffer_destroy(buffer);
    overlay->buffers_in_use--;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_released,
};

static bool paint(unsigned char *pixels, int width, int height, int stride,
                  const char *text)
{
    cairo_surface_t *image = cairo_image_surface_create_for_data(
        pixels, CAIRO_FORMAT_ARGB32, width, height, stride);
    cairo_t *cr = cairo_create(image);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    const int padding = 12;
    const int text_width = MAX(1, MIN(1320, width * 4 / 5));
    const int font_size = CLAMP(width / 52, 23, 34);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans Semi-Bold");
    pango_font_description_set_absolute_size(font, font_size * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_width(layout, text_width * PANGO_SCALE);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_height(layout, -2);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    pango_layout_set_text(layout, text, -1);

    PangoRectangle bounds;
    pango_layout_get_pixel_extents(layout, NULL, &bounds);
    const double x = (width - text_width) / 2.0;
    const double y = height - bounds.height - padding - bounds.y;
    cairo_move_to(cr, x, y + 1.5);
    pango_cairo_layout_path(cr, layout);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
    cairo_fill(cr);

    cairo_move_to(cr, x, y);
    pango_cairo_layout_path(cr, layout);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, font_size * 0.14);
    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_stroke_preserve(cr);
    cairo_set_source_rgb(cr, 242.0 / 255.0, 220.0 / 255.0, 175.0 / 255.0);
    cairo_fill(cr);

    pango_font_description_free(font);
    g_object_unref(layout);
    const bool success = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_flush(image);
    cairo_surface_destroy(image);
    return success;
}

static bool draw(struct overlay *overlay)
{
    const int width = overlay->width;
    const int height = overlay->height;
    const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
    if (stride <= 0)
        return false;

    const size_t size = (size_t)stride * height;
    const int fd = memfd_create("claw-caption", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return false;
    }
    unsigned char *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        close(fd);
        return false;
    }

    struct wl_buffer *buffer = NULL;
    if (paint(pixels, width, height, stride, overlay->text)) {
        struct wl_shm_pool *pool = wl_shm_create_pool(overlay->shm, fd, (int)size);
        if (pool) {
            buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
                                               WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
        }
    }
    munmap(pixels, size);
    close(fd);
    if (!buffer)
        return false;

    overlay->buffers_in_use++;
    wl_buffer_add_listener(buffer, &buffer_listener, overlay);
    wl_surface_attach(overlay->surface, buffer, 0, 0);
    wl_surface_damage(overlay->surface, 0, 0, width, height);
    wl_surface_commit(overlay->surface);
    return true;
}

static bool update(struct overlay *overlay)
{
    if (!overlay->dirty)
        return true;
    if (!overlay->text || !*overlay->text) {
        remove_surface(overlay);
        overlay->dirty = false;
        return true;
    }
    if (!overlay->surface && !create_surface(overlay))
        return false;
    if (!overlay->width || overlay->buffers_in_use >= BUFFER_LIMIT)
        return true;
    overlay->dirty = false;
    return draw(overlay);
}

static void feed(struct overlay *overlay, const char *data, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        unsigned char byte = (unsigned char)data[i];
        if (byte == '\n') {
            g_free(overlay->text);
            overlay->text = g_utf8_make_valid(overlay->input, (gssize)overlay->input_size);
            g_strstrip(overlay->text);
            overlay->input_size = 0;
            overlay->dirty = true;
        } else if (byte != '\r' && overlay->input_size < sizeof(overlay->input)) {
            overlay->input[overlay->input_size++] = byte < ' ' ? ' ' : (char)byte;
        }
    }
}

static void output_changed(struct overlay *overlay)
{
    if (overlay->layer && overlay->bound_output != preferred_output(overlay)) {
        remove_surface(overlay);
        overlay->dirty = overlay->text && *overlay->text;
    }
}

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t width, int32_t height, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    (void)data; (void)output; (void)x; (void)y; (void)width; (void)height;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    (void)data; (void)output; (void)flags; (void)width; (void)height; (void)refresh;
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data; (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t scale)
{
    (void)data; (void)output; (void)scale;
}

static void output_name(void *data, struct wl_output *proxy, const char *name)
{
    (void)proxy;
    struct output *output = data;
    g_free(output->name);
    output->name = g_strdup(name);
    output_changed(output->overlay);
}

static void output_description(void *data, struct wl_output *output, const char *description)
{
    (void)data; (void)output; (void)description;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void release_output(struct wl_output *output)
{
    if (wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
        wl_output_release(output);
    else
        wl_output_destroy(output);
}

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
    struct overlay *overlay = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0)
        overlay->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    else if (strcmp(interface, wl_shm_interface.name) == 0)
        overlay->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
        overlay->shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
    else if (strcmp(interface, wl_output_interface.name) == 0) {
        for (size_t i = 0; i < OUTPUT_LIMIT; i++) {
            struct output *output = &overlay->outputs[i];
            if (output->proxy)
                continue;
            output->proxy = wl_registry_bind(registry, name, &wl_output_interface, MIN(version, 4u));
            if (output->proxy) {
                output->overlay = overlay;
                output->global = name;
                wl_output_add_listener(output->proxy, &output_listener, output);
            }
            break;
        }
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)registry;
    struct overlay *overlay = data;
    for (size_t i = 0; i < OUTPUT_LIMIT; i++) {
        struct output *output = &overlay->outputs[i];
        if (!output->proxy || output->global != name)
            continue;
        g_clear_pointer(&output->name, g_free);
        output_changed(overlay);
        release_output(output->proxy);
        output->proxy = NULL;
        break;
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static int process_events(struct overlay *overlay)
{
    struct pollfd fds[] = {
        { .fd = wl_display_get_fd(overlay->display) },
        { .fd = STDIN_FILENO, .events = POLLIN },
    };
    for (;;) {
        while (wl_display_prepare_read(overlay->display) != 0) {
            if (wl_display_dispatch_pending(overlay->display) < 0)
                return 1;
        }
        if (!update(overlay)) {
            wl_display_cancel_read(overlay->display);
            return 1;
        }

        fds[0].events = POLLIN;
        if (wl_display_flush(overlay->display) < 0) {
            if (errno != EAGAIN) {
                wl_display_cancel_read(overlay->display);
                return 1;
            }
            fds[0].events |= POLLOUT;
        }
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]), -1);
        const int poll_error = errno;
        if (ready > 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(overlay->display) < 0)
                return 1;
        } else {
            wl_display_cancel_read(overlay->display);
        }
        if (ready < 0) {
            if (poll_error == EINTR)
                continue;
            return 1;
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            return 1;

        if (fds[1].revents & (POLLIN | POLLHUP)) {
            char input[CAPTION_LIMIT];
            ssize_t count = read(STDIN_FILENO, input, sizeof(input));
            if (count == 0)
                return 0;
            if (count > 0)
                feed(overlay, input, (size_t)count);
            else if (errno != EINTR && errno != EAGAIN)
                return 1;
        }
        if (fds[1].revents & (POLLERR | POLLNVAL))
            return 1;
    }
}

int main(void)
{
    struct overlay overlay = {0};
    overlay.display = wl_display_connect(NULL);
    if (!overlay.display) {
        fputs("claw-caption-overlay: could not connect to Wayland\n", stderr);
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(overlay.display);
    wl_registry_add_listener(registry, &registry_listener, &overlay);
    int init = wl_display_roundtrip(overlay.display);
    if (init >= 0)
        init = wl_display_roundtrip(overlay.display);
    int status = 1;
    if (init >= 0 && overlay.compositor && overlay.shm && overlay.shell)
        status = process_events(&overlay);
    else
        fputs("claw-caption-overlay: missing Wayland compositor, shared memory or layer shell\n", stderr);

    g_free(overlay.text);
    remove_surface(&overlay);
    for (size_t i = 0; i < OUTPUT_LIMIT; i++) {
        if (overlay.outputs[i].proxy)
            release_output(overlay.outputs[i].proxy);
        g_free(overlay.outputs[i].name);
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(overlay.display);
    return status;
}
