#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#define DRM_FORMAT_ARGB8888 0x34325241u

/* Minimal inline wl_interface descriptors for zwp_linux_dmabuf_v1 and
 * wp_viewporter so we have zero build deps beyond -lwayland-client. */
static const struct wl_interface *dmabuf_types_create_params[] = { NULL };
static const struct wl_interface *dmabuf_types_add[] = { NULL, NULL, NULL, NULL, NULL, NULL };
static const struct wl_interface *dmabuf_types_create_immed[] = { &wl_buffer_interface, NULL, NULL, NULL, NULL };
static const struct wl_interface *dmabuf_types_fmt[] = { NULL };
static const struct wl_interface *dmabuf_types_mod[] = { NULL, NULL, NULL };

static const struct wl_message zwp_linux_buffer_params_v1_requests[] = {
    { "destroy", "", dmabuf_types_create_params },
    { "add", "huuuuu", dmabuf_types_add },
    { "create", "iiuu", dmabuf_types_add },
    { "create_immed", "niiuu", dmabuf_types_create_immed },
};

static const struct wl_interface *dmabuf_types_created[] = { &wl_buffer_interface };

static const struct wl_message zwp_linux_buffer_params_v1_events[] = {
    { "created", "n", dmabuf_types_created },
    { "failed", "", dmabuf_types_create_params },
};

static const struct wl_interface zwp_linux_buffer_params_v1_interface = {
    "zwp_linux_buffer_params_v1", 4,
    4, zwp_linux_buffer_params_v1_requests,
    2, zwp_linux_buffer_params_v1_events,
};

static const struct wl_interface *dmabuf_req_params_types[] = { &zwp_linux_buffer_params_v1_interface };

static const struct wl_message zwp_linux_dmabuf_v1_requests[] = {
    { "destroy", "", dmabuf_types_create_params },
    { "create_params", "n", dmabuf_req_params_types },
};

static const struct wl_message zwp_linux_dmabuf_v1_events[] = {
    { "format", "u", dmabuf_types_fmt },
    { "modifier", "uuu", dmabuf_types_mod },
};

static const struct wl_interface zwp_linux_dmabuf_v1_interface = {
    "zwp_linux_dmabuf_v1", 4,
    2, zwp_linux_dmabuf_v1_requests,
    2, zwp_linux_dmabuf_v1_events,
};

static const struct wl_interface *viewport_types_empty[] = { NULL, NULL, NULL, NULL };
static const struct wl_message wp_viewport_requests[] = {
    { "destroy", "", viewport_types_empty },
    { "set_source", "ffff", viewport_types_empty },
    { "set_destination", "ii", viewport_types_empty },
};

static const struct wl_interface wp_viewport_interface = {
    "wp_viewport", 1,
    3, wp_viewport_requests,
    0, NULL,
};

static const struct wl_interface *viewporter_types_get[] = { &wp_viewport_interface, &wl_surface_interface };
static const struct wl_message wp_viewporter_requests[] = {
    { "destroy", "", viewport_types_empty },
    { "get_viewport", "no", viewporter_types_get },
};

static const struct wl_interface wp_viewporter_interface = {
    "wp_viewporter", 1,
    2, wp_viewporter_requests,
    0, NULL,
};

struct dmabuf_listener {
    void (*format)(void *data, struct wl_proxy *dmabuf, uint32_t format);
    void (*modifier)(void *data, struct wl_proxy *dmabuf, uint32_t format, uint32_t mod_hi, uint32_t mod_lo);
};

struct test_state {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_output *output;
    struct wl_seat *seat;
    struct wl_data_device_manager *data_device_manager;
    struct wl_proxy *dmabuf;
    struct wl_proxy *viewporter;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_touch *touch;
    int got_shm_argb8888;
    int got_dmabuf_format;
    int got_dmabuf_modifier;
    int got_data_source_cancelled;
    int got_output_mode;
    int output_width;
    int output_height;
    int output_refresh;
    int got_output_done;
    int got_keymap;
    int got_frame_done;
    struct wl_proxy *wm_base;
    int got_ping;
    int buffer_releases;
    int frames_done;
};

struct wm_base_listener {
    void (*ping)(void *data, struct wl_proxy *wm_base, uint32_t serial);
};

static const struct wl_interface *wm_base_types[] = { NULL, NULL };
static const struct wl_message xdg_wm_base_requests[] = {
    { "destroy", "", wm_base_types },
    { "create_positioner", "n", wm_base_types },
    { "get_xdg_surface", "no", wm_base_types },
    { "pong", "u", wm_base_types },
};
static const struct wl_message xdg_wm_base_events[] = {
    { "ping", "u", wm_base_types },
};
static const struct wl_interface xdg_wm_base_interface = {
    "xdg_wm_base", 1,
    4, xdg_wm_base_requests,
    1, xdg_wm_base_events,
};

static void wm_base_ping(void *data, struct wl_proxy *wm_base, uint32_t serial) {
    struct test_state *st = data;
    st->got_ping = 1;
    wl_proxy_marshal(wm_base, 3 /* pong */, serial);
}

static const struct wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void buffer_release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    struct test_state *st = data;
    st->buffer_releases++;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void dmabuf_format(void *data, struct wl_proxy *dmabuf, uint32_t format) {
    (void)dmabuf;
    struct test_state *st = data;
    if (format == DRM_FORMAT_ARGB8888) {
        st->got_dmabuf_format = 1;
    }
}

static void dmabuf_modifier(void *data, struct wl_proxy *dmabuf,
                            uint32_t format, uint32_t mod_hi, uint32_t mod_lo) {
    (void)dmabuf;
    struct test_state *st = data;
    if (format == DRM_FORMAT_ARGB8888 && mod_hi == 0 && mod_lo == 0) {
        st->got_dmabuf_modifier = 1;
    }
}

static const struct dmabuf_listener dmabuf_listener = {
    .format = dmabuf_format,
    .modifier = dmabuf_modifier,
};

static void data_source_target(void *data, struct wl_data_source *src, const char *mime) {
    (void)data; (void)src; (void)mime;
}

static void data_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd) {
    (void)data; (void)src; (void)mime;
    if (fd >= 0) {
        close(fd);
    }
}

static void data_source_cancelled(void *data, struct wl_data_source *src) {
    (void)src;
    struct test_state *st = data;
    st->got_data_source_cancelled = 1;
}

static const struct wl_data_source_listener data_source_listener = {
    .target = data_source_target,
    .send = data_source_send,
    .cancelled = data_source_cancelled,
};

static void shm_format(void *data, struct wl_shm *shm, uint32_t format) {
    (void)shm;
    struct test_state *st = data;
    if (format == WL_SHM_FORMAT_ARGB8888) {
        st->got_shm_argb8888 = 1;
    }
}

static const struct wl_shm_listener shm_listener = {
    .format = shm_format,
};

static void output_geometry(void *data, struct wl_output *output,
                            int32_t x, int32_t y, int32_t phys_w, int32_t phys_h,
                            int32_t subpixel, const char *make, const char *model,
                            int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)phys_w; (void)phys_h;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output,
                        uint32_t flags, int32_t width, int32_t height,
                        int32_t refresh) {
    (void)output; (void)flags;
    struct test_state *st = data;
    st->got_output_mode = 1;
    st->output_width = width;
    st->output_height = height;
    st->output_refresh = refresh;
}

static void output_done(void *data, struct wl_output *output) {
    (void)output;
    struct test_state *st = data;
    st->got_output_done = 1;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor) {
    (void)data; (void)output; (void)factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void keyboard_keymap(void *data, struct wl_keyboard *kb,
                            uint32_t format, int32_t fd, uint32_t size) {
    (void)kb;
    struct test_state *st = data;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
        st->got_keymap = 1;
    }
    if (fd >= 0) {
        close(fd);
    }
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                           struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t time, uint32_t key, uint32_t state) {
    (void)data; (void)kb; (void)serial; (void)time; (void)key; (void)state;
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                               uint32_t mods_depressed, uint32_t mods_latched,
                               uint32_t mods_locked, uint32_t group) {
    (void)data; (void)kb; (void)serial; (void)mods_depressed;
    (void)mods_latched; (void)mods_locked; (void)group;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb,
                                 int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void registry_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *interface, uint32_t version) {
    struct test_state *st = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        uint32_t v = version < 5 ? version : 5;
        st->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        st->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        wl_shm_add_listener(st->shm, &shm_listener, st);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        uint32_t v = version < 3 ? version : 3;
        st->output = wl_registry_bind(reg, name, &wl_output_interface, v);
        wl_output_add_listener(st->output, &output_listener, st);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        uint32_t v = version < 7 ? version : 7;
        st->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
        uint32_t v = version < 3 ? version : 3;
        st->data_device_manager = wl_registry_bind(reg, name, &wl_data_device_manager_interface, v);
    } else if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        uint32_t v = version < 3 ? version : 3;
        st->dmabuf = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, v);
        wl_proxy_add_listener(st->dmabuf, (void (**)(void))&dmabuf_listener, st);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        st->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        st->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        wl_proxy_add_listener(st->wm_base, (void (**)(void))&wm_base_listener, st);
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    struct test_state *st = data;
    st->got_frame_done = 1;
    st->frames_done++;
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static int make_solid_shm(int size, uint32_t argb) {
    int fd = memfd_create("blood-droid-interop-pool", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    uint32_t *px = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < size / 4; i++) {
        px[i] = argb;
    }
    munmap(px, (size_t)size);
    return fd;
}

/* Two-colour bands, so a stale or blank read cannot pass for this buffer. */
static int make_banded_shm(int size, uint32_t first, uint32_t second) {
    int fd = make_solid_shm(size, first);
    if (fd < 0) return -1;
    uint32_t *px = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < size / 4; i++) {
        if ((i / 200 / 20) % 2) px[i] = second;
    }
    munmap(px, (size_t)size);
    return fd;
}

static int commit_with_frame(struct wl_display *display, struct test_state *st,
                             struct wl_surface *surface, struct wl_buffer *buffer) {
    st->got_frame_done = 0;
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, 200, 200);
    struct wl_callback *cb = wl_surface_frame(surface);
    wl_callback_add_listener(cb, &frame_listener, st);
    wl_surface_commit(surface);
    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        return -1;
    }
    return st->got_frame_done ? 0 : -1;
}

/* hwcomposer.waydroid order: create_pool, create_buffer, destroy the pool,
 * close the fd, only then attach + commit. Then reuse the freed pool ID. */
static int check_pool_destroy_before_commit(struct wl_display *display, struct test_state *st,
                                            struct wl_surface *surface) {
    const int size = 200 * 200 * 4;
    int fd = make_banded_shm(size, 0xFFFF00FFu, 0xFFFFA500u);
    if (fd < 0) return -1;
    struct wl_shm_pool *first = wl_shm_create_pool(st->shm, fd, size);
    struct wl_buffer *first_buf = wl_shm_pool_create_buffer(
        first, 0, 200, 200, 200 * 4, WL_SHM_FORMAT_ARGB8888);
    uint32_t first_id = wl_proxy_get_id((struct wl_proxy *)first);
    wl_shm_pool_destroy(first);
    close(fd);
    if (commit_with_frame(display, st, surface, first_buf) != 0) return -1;
    if (wl_display_get_error(display) != 0) return -1;

    /* libwayland recycles freed IDs; allocate until the pool's comes back. */
    struct wl_shm_pool *pools[8];
    struct wl_shm_pool *reused = NULL;
    int n = 0;
    fd = make_solid_shm(size, 0xFF00FF00u);
    if (fd < 0) return -1;
    while (n < 8 && !reused) {
        pools[n] = wl_shm_create_pool(st->shm, fd, size);
        if (wl_proxy_get_id((struct wl_proxy *)pools[n]) == first_id) reused = pools[n];
        n++;
    }
    close(fd);
    if (!reused) return -1;
    struct wl_buffer *second_buf = wl_shm_pool_create_buffer(
        reused, 0, 200, 200, 200 * 4, WL_SHM_FORMAT_ARGB8888);
    for (int i = 0; i < n; i++) {
        wl_shm_pool_destroy(pools[i]);
    }
    /* The older buffer must still be readable while its ID has a new owner. */
    if (commit_with_frame(display, st, surface, first_buf) != 0) return -1;
    if (commit_with_frame(display, st, surface, second_buf) != 0) return -1;
    wl_buffer_destroy(first_buf);
    wl_buffer_destroy(second_buf);
    return wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0 ? -1 : 0;
}

/* Release exactly once per attach, every queued frame callback, and region ID reuse. */
static int check_release_frames_region(struct wl_display *display, struct test_state *st,
                                       struct wl_surface *surface) {
    const int size = 200 * 200 * 4;
    int fd = make_solid_shm(size, 0xFF0000FFu);
    if (fd < 0) return -1;
    struct wl_shm_pool *pool = wl_shm_create_pool(st->shm, fd, size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(
        pool, 0, 200, 200, 200 * 4, WL_SHM_FORMAT_ARGB8888);
    close(fd);
    wl_buffer_add_listener(buffer, &buffer_listener, st);
    st->buffer_releases = 0;
    st->frames_done = 0;
    wl_surface_attach(surface, buffer, 0, 0);
    for (int i = 0; i < 3; i++) {
        wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, st);
    }
    wl_surface_commit(surface);
    if (wl_display_roundtrip(display) < 0 || st->buffer_releases != 1 || st->frames_done != 3) {
        return -1;
    }
    wl_surface_commit(surface); /* no attach: no second release */
    if (wl_display_roundtrip(display) < 0 || st->buffer_releases != 1) return -1;

    struct wl_region *region = wl_compositor_create_region(st->compositor);
    uint32_t region_id = wl_proxy_get_id((struct wl_proxy *)region);
    wl_region_destroy(region);
    if (wl_display_roundtrip(display) < 0) return -1;
    struct wl_region *again[4];
    int reused = 0;
    for (int i = 0; i < 4; i++) {
        again[i] = wl_compositor_create_region(st->compositor);
        reused |= wl_proxy_get_id((struct wl_proxy *)again[i]) == region_id;
    }
    for (int i = 0; i < 4; i++) {
        wl_region_destroy(again[i]);
    }
    wl_buffer_destroy(buffer);
    wl_shm_pool_destroy(pool);
    return !reused || wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0 ? -1 : 0;
}

int main(void) {
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "wl_display_connect failed: %s\n", strerror(errno));
        return 1;
    }

    struct test_state st;
    memset(&st, 0, sizeof(st));

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, &st);

    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "initial roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 2;
    }
    if (!st.compositor || !st.shm || !st.output || !st.seat ||
        !st.data_device_manager || !st.dmabuf || !st.viewporter || !st.wm_base) {
        fprintf(stderr, "missing required globals\n");
        return 3;
    }

    st.pointer = wl_seat_get_pointer(st.seat);
    st.keyboard = wl_seat_get_keyboard(st.seat);
    wl_keyboard_add_listener(st.keyboard, &keyboard_listener, &st);
    st.touch = wl_seat_get_touch(st.seat);

    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "second roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 4;
    }

    /* The ping is answered during dispatch; the next roundtrip carries the pong. */
    if (!st.got_ping || wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "xdg_wm_base ping/pong failed (ping=%d)\n", st.got_ping);
        return 19;
    }

    if (!st.got_shm_argb8888) {
        fprintf(stderr, "missing wl_shm ARGB8888 format\n");
        return 5;
    }
    if (!st.got_output_mode || !st.got_output_done ||
        st.output_width != 412 || st.output_height != 915 || st.output_refresh != 120000) {
        fprintf(stderr, "unexpected wl_output mode: %dx%d @ %d (done=%d)\n",
                st.output_width, st.output_height, st.output_refresh, st.got_output_done);
        return 6;
    }
    if (!st.got_keymap) {
        fprintf(stderr, "missing wl_keyboard XKB keymap\n");
        return 7;
    }

    const int width = 200;
    const int height = 200;
    const int stride = width * 4;
    const int size = stride * height;

    int fd = memfd_create("blood-droid-interop-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) {
        if (fd >= 0) close(fd);
        fprintf(stderr, "memfd_create/ftruncate failed\n");
        return 8;
    }
    uint32_t *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        close(fd);
        fprintf(stderr, "mmap failed\n");
        return 9;
    }
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint32_t r = (uint32_t)(x * 255 / width);
            uint32_t g = (uint32_t)(y * 255 / height);
            uint32_t b = 128;
            pixels[y * width + x] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
        }
    }
    munmap(pixels, (size_t)size);

    struct wl_shm_pool *pool = wl_shm_create_pool(st.shm, fd, size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(
        pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    close(fd);

    struct wl_surface *surface = wl_compositor_create_surface(st.compositor);
    wl_surface_set_buffer_scale(surface, 1);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    struct wl_callback *cb = wl_surface_frame(surface);
    wl_callback_add_listener(cb, &frame_listener, &st);
    wl_surface_commit(surface);

    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "commit roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 10;
    }
    if (!st.got_frame_done) {
        fprintf(stderr, "frame_done callback did not fire\n");
        return 11;
    }

    /* Verify wl_data_device_manager (default-deny clipboard policy). */
    struct wl_data_source *data_src = wl_data_device_manager_create_data_source(st.data_device_manager);
    wl_data_source_add_listener(data_src, &data_source_listener, &st);
    wl_data_source_offer(data_src, "text/plain");
    struct wl_data_device *data_dev = wl_data_device_manager_get_data_device(st.data_device_manager, st.seat);
    wl_data_device_set_selection(data_dev, data_src, 0);
    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "data_device roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 12;
    }
    if (!st.got_data_source_cancelled) {
        fprintf(stderr, "expected wl_data_source.cancelled under default-deny clipboard\n");
        return 13;
    }

    /* Verify wp_viewporter. */
    struct wl_proxy *viewport = wl_proxy_marshal_constructor(
        st.viewporter, 1 /* get_viewport */, &wp_viewport_interface, NULL, surface);
    wl_proxy_marshal(viewport, 2 /* set_destination */, width, height);
    wl_surface_commit(surface);
    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "viewporter roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 14;
    }

    /* Verify zwp_linux_dmabuf_v1 format/modifier + create_params + add + create_immed. */
    if (!st.got_dmabuf_format || !st.got_dmabuf_modifier) {
        fprintf(stderr, "missing dmabuf format/modifier events (fmt=%d mod=%d)\n",
                st.got_dmabuf_format, st.got_dmabuf_modifier);
        return 15;
    }
    int dmabuf_fd = memfd_create("blood-droid-interop-dmabuf", MFD_CLOEXEC);
    if (dmabuf_fd < 0 || ftruncate(dmabuf_fd, size) < 0) {
        if (dmabuf_fd >= 0) close(dmabuf_fd);
        fprintf(stderr, "dmabuf memfd_create/ftruncate failed\n");
        return 16;
    }
    struct wl_proxy *params = wl_proxy_marshal_constructor(
        st.dmabuf, 1 /* create_params */, &zwp_linux_buffer_params_v1_interface, NULL);
    wl_proxy_marshal(params, 1 /* add */, dmabuf_fd, 0u, 0u, (uint32_t)stride, 0u, 0u);
    close(dmabuf_fd);
    struct wl_buffer *dmabuf_buf = (struct wl_buffer *)wl_proxy_marshal_constructor(
        params, 3 /* create_immed */, &wl_buffer_interface, NULL,
        width, height, DRM_FORMAT_ARGB8888, 0u);
    wl_surface_attach(surface, dmabuf_buf, 0, 0);
    wl_surface_commit(surface);
    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "dmabuf commit roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 17;
    }

    if (check_pool_destroy_before_commit(display, &st, surface) != 0) {
        fprintf(stderr, "pool destroy-before-commit failed (err=%d)\n", wl_display_get_error(display));
        return 18;
    }

    if (check_release_frames_region(display, &st, surface) != 0) {
        fprintf(stderr, "release/frame/region check failed (releases=%d frames=%d err=%d)\n",
                st.buffer_releases, st.frames_done, wl_display_get_error(display));
        return 20;
    }

    wl_buffer_destroy(dmabuf_buf);
    wl_proxy_marshal(params, 0 /* destroy */);
    wl_proxy_destroy(params);
    wl_proxy_marshal(viewport, 0 /* destroy */);
    wl_proxy_destroy(viewport);
    wl_data_device_release(data_dev);
    wl_data_source_destroy(data_src);
    wl_proxy_marshal(st.viewporter, 0 /* destroy */);
    wl_proxy_destroy(st.viewporter);
    wl_proxy_marshal(st.dmabuf, 0 /* destroy */);
    wl_proxy_destroy(st.dmabuf);
    wl_data_device_manager_destroy(st.data_device_manager);

    wl_surface_destroy(surface);
    wl_buffer_destroy(buffer);
    wl_shm_pool_destroy(pool);
    wl_proxy_marshal(st.wm_base, 0 /* destroy */);
    wl_proxy_destroy(st.wm_base);
    wl_touch_release(st.touch);
    wl_keyboard_release(st.keyboard);
    wl_pointer_release(st.pointer);
    wl_seat_release(st.seat);
    wl_output_release(st.output);
    if (wl_display_roundtrip(display) < 0 || wl_display_get_error(display) != 0) {
        fprintf(stderr, "release roundtrip failed (err=%d)\n", wl_display_get_error(display));
        return 21;
    }
    wl_shm_destroy(st.shm);
    wl_compositor_destroy(st.compositor);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);

    printf("LIBWAYLAND_INTEROP_PASS\n");
    return 0;
}
