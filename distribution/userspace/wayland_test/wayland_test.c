/* distribution/userspace/wayland_test/wayland_test.c — boot check: an upstream libwayland-client window on the compositor (docs/desktop/compositor.md). */
#include "xdg-shell-client-protocol.h"
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>

#define WINDOW_WIDTH  480
#define WINDOW_HEIGHT 320
#define TIMEOUT_ROUNDS 2000
#define SETTLE_SECONDS 5     /* the shell starts meanwhile */
#define IDLE_SECONDS   3

typedef struct {
    struct wl_compositor *compositor;
    struct wl_shm        *shm;
    struct xdg_wm_base   *wm_base;
    struct wl_seat       *seat;
    int configured, frame_done, keymap_received, focused;
} client_t;

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t descriptor, uint32_t size) {
    (void)keyboard;
    client_t *client = data;
    char *keymap = mmap(NULL, size, PROT_READ, MAP_PRIVATE, descriptor, 0);
    client->keymap_received = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && keymap != MAP_FAILED &&
                              strstr(keymap, "xkb_keymap") != NULL;
    if (keymap != MAP_FAILED) munmap(keymap, size);
    close(descriptor);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys) {
    (void)keyboard; (void)serial; (void)surface; (void)keys;
    ((client_t *)data)->focused = 1;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)keyboard; (void)serial; (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    (void)data; (void)keyboard; (void)serial; (void)time; (void)key; (void)state;
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group) {
    (void)data; (void)keyboard; (void)serial; (void)depressed; (void)latched; (void)locked; (void)group;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay) {
    (void)data; (void)keyboard; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key, keyboard_modifiers, keyboard_repeat_info,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    (void)version;
    client_t *client = data;
    if (!strcmp(interface, wl_compositor_interface.name)) client->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    else if (!strcmp(interface, wl_shm_interface.name)) client->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, xdg_wm_base_interface.name)) client->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(interface, wl_seat_interface.name)) client->seat = wl_registry_bind(registry, name, &wl_seat_interface, 5);
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = { registry_global, registry_global_remove };

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
    xdg_surface_ack_configure(xdg_surface, serial);
    ((client_t *)data)->configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = { xdg_surface_configure };

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
    (void)time;
    wl_callback_destroy(callback);
    ((client_t *)data)->frame_done = 1;
}

static const struct wl_callback_listener frame_listener = { frame_done };

/* A gradient window in a memfd-backed wl_shm buffer. */
static struct wl_buffer *buffer_create(client_t *client) {
    int stride = WINDOW_WIDTH * 4, size = stride * WINDOW_HEIGHT;
    int descriptor = memfd_create("wayland-test", MFD_CLOEXEC);
    if (descriptor < 0 || ftruncate(descriptor, size) < 0) return NULL;
    uint32_t *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    if (pixels == MAP_FAILED) { close(descriptor); return NULL; }
    for (int y = 0; y < WINDOW_HEIGHT; y++)
        for (int x = 0; x < WINDOW_WIDTH; x++) pixels[y * WINDOW_WIDTH + x] = 0xFF000000 | (uint32_t)(x * 255 / WINDOW_WIDTH) << 16 | 0x40C0;
    struct wl_shm_pool *pool = wl_shm_create_pool(client->shm, descriptor, size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, WINDOW_WIDTH, WINDOW_HEIGHT, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(pixels, (size_t)size);
    close(descriptor);
    return buffer;
}

static int wait_for(struct wl_display *display, const int *condition) {
    for (int round = 0; round < TIMEOUT_ROUNDS && !*condition; round++)
        if (wl_display_dispatch(display) < 0) return 0;
    return *condition;
}

/* The compositor logs its presented frames on SIGUSR1: before and after an idle wait, so make test sees no flip storm. */
static void idle_frames_report(struct wl_display *display) {
    struct ucred compositor;
    socklen_t length = sizeof(compositor);
    if (getsockopt(wl_display_get_fd(display), SOL_SOCKET, SO_PEERCRED, &compositor, &length) < 0) {
        perror("[wayland-test] SO_PEERCRED");
        return;
    }
    sleep(SETTLE_SECONDS);
    kill(compositor.pid, SIGUSR1);
    wl_display_roundtrip(display);
    sleep(IDLE_SECONDS);
    kill(compositor.pid, SIGUSR1);
    wl_display_roundtrip(display);   /* the compositor's report comes before our line */
    printf("[wayland-test] idle for %d s\n", IDLE_SECONDS);
}

int main(void) {
    struct wl_display *display = NULL;
    for (int attempt = 0; attempt < 50 && !(display = wl_display_connect(NULL)); attempt++) usleep(100000);
    if (!display) { fprintf(stderr, "[wayland-test] cannot connect to the compositor\n"); return 1; }
    static client_t client;
    wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, &client);
    wl_display_roundtrip(display);
    if (!client.compositor || !client.shm || !client.wm_base || !client.seat) { fprintf(stderr, "[wayland-test] globals missing\n"); return 1; }
    xdg_wm_base_add_listener(client.wm_base, &wm_base_listener, NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(client.seat), &keyboard_listener, &client);
    struct wl_surface *surface = wl_compositor_create_surface(client.compositor);
    struct xdg_surface *xdg_surface = xdg_wm_base_get_xdg_surface(client.wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, &client);
    xdg_toplevel_set_title(xdg_surface_get_toplevel(xdg_surface), "Wayland test");
    wl_surface_commit(surface);
    if (!wait_for(display, &client.configured)) { fprintf(stderr, "[wayland-test] no configure\n"); return 1; }
    struct wl_buffer *buffer = buffer_create(&client);
    if (!buffer) { fprintf(stderr, "[wayland-test] no shm buffer\n"); return 1; }
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, WINDOW_WIDTH, WINDOW_HEIGHT);
    wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, &client);
    wl_surface_commit(surface);
    if (!wait_for(display, &client.frame_done) || !wait_for(display, &client.focused)) {
        fprintf(stderr, "[wayland-test] window not shown\n");
        return 1;
    }
    printf("[wayland-test] window shown, frame callback received, keyboard focus%s\n",
           client.keymap_received ? " and xkb keymap received" : ", but no keymap");
    fflush(stdout);
    idle_frames_report(display);
    fflush(stdout);
    wl_display_disconnect(display);
    return client.keymap_received ? 0 : 1;
}
