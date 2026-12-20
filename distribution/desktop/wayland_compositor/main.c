/* distribution/desktop/wayland_compositor/main.c — the Ocarina Wayland compositor: start-up and event loop (docs/desktop/compositor.md). */
#include "compositor.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

uint32_t compositor_time_milliseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

/* Tells init that clients can connect now (ready=notify, docs/kernel/init.md). */
static void readiness_notify(void) {
    const char *descriptor_text = getenv("OCARINA_READY_FD");
    if (!descriptor_text) return;
    int descriptor = atoi(descriptor_text);
    if (write(descriptor, "\n", 1) != 1) fprintf(stderr, "[wayland] cannot tell init that the socket is ready\n");
    close(descriptor);
}

static int stop_requested(int signal_number, void *data) {
    fprintf(stderr, "[wayland] signal %d, shutting down\n", signal_number);
    wl_display_terminate(data);
    return 0;
}

int main(void) {
    static compositor_t compositor;
    compositor.display = wl_display_create();
    if (!compositor.display) return 1;
    compositor.loop = wl_display_get_event_loop(compositor.display);
    wl_event_loop_add_signal(compositor.loop, SIGTERM, stop_requested, compositor.display);
    wl_event_loop_add_signal(compositor.loop, SIGINT, stop_requested, compositor.display);
    wl_list_init(&compositor.windows);
    wl_list_init(&compositor.frame_callbacks);
    if (output_initialize(&compositor) < 0 || surface_globals_initialize(&compositor) < 0 ||
        xdg_shell_initialize(&compositor) < 0 || layer_shell_initialize(&compositor) < 0 ||
        foreign_toplevel_initialize(&compositor) < 0 || seat_initialize(&compositor) < 0) {
        fprintf(stderr, "[wayland] start-up failed\n");
        return 1;
    }
    const char *socket_name = wl_display_add_socket_auto(compositor.display);
    if (!socket_name) { fprintf(stderr, "[wayland] cannot create the socket in $XDG_RUNTIME_DIR\n"); return 1; }
    fprintf(stderr, "[wayland] listening on %s\n", socket_name);
    readiness_notify();
    wl_display_run(compositor.display);
    wl_display_destroy(compositor.display);   /* removes the socket and its lock file */
    return 0;
}
