/* distribution/userspace/time_sync/time_sync.c — ocarina-time-sync: keeps the clock right over SNTP and the time zone
   from the network location while /etc/ocarina/clock.conf allows it; sleeps in sigtimedwait between rounds (docs/desktop/time-sync.md). */
#include "location.h"
#include "sntp.h"
#include "system_clock.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CLOCK_SETTINGS       "/etc/ocarina/clock.conf"
#define SYNC_SETTINGS        "/etc/ocarina/time-sync.conf"
#define DHCP_SERVERS         "/run/systemd/timesyncd.conf.d/ocarina-dhcp.conf"
#define STATUS_FILE          "/run/ocarina/time-sync.status"
#define DEFAULT_SERVER       "time.cloudflare.com"
#define SERVER_LIMIT         4
#define URL_CAPACITY         256
#define LINE_CAPACITY        512
#define STATUS_CAPACITY      512
#define SYNC_INTERVAL        3600            /* seconds between rounds once the clock is right */
#define LOCATION_INTERVAL    (6 * 3600)      /* the location is asked again after this, for a moved laptop */
#define FIRST_RETRY          4               /* seconds; doubled after each failure up to SYNC_INTERVAL */
#define NEVER                0
#define NANOSECONDS_PER_MILLISECOND 1000000LL

typedef struct {
    int                clock_automatic, time_zone_automatic;
    network_endpoint_t servers[SERVER_LIMIT];
    int                server_count;
    char               location_url[URL_CAPACITY];
} settings_t;

typedef struct {
    time_t clock_due, location_due;          /* CLOCK_MONOTONIC seconds; NEVER: not wanted */
    int    clock_retry, location_retry;      /* the next retry delay in seconds */
    time_t synchronized_at;                  /* CLOCK_REALTIME seconds of the last good answer, 0: none yet */
    char   server[NETWORK_HOST_CAPACITY];    /* the server that answered */
    char   time_zone[TIME_ZONE_NAME_LIMIT];  /* the zone the location service named */
    int    clock_failed;
    char   status[STATUS_CAPACITY];          /* the status file as last written */
} state_t;

static time_t monotonic_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static void server_add(settings_t *settings, const char *text) {
    if (settings->server_count < SERVER_LIMIT && network_endpoint_parse(text, NTP_PORT, &settings->servers[settings->server_count]) == 0)
        settings->server_count++;
}

/* Calls line_handler(key, value) for each "key=value" line of the file; a missing file has no lines. */
static void settings_file_read(const char *path, void (*line_handler)(settings_t *, const char *, char *), settings_t *settings) {
    FILE *file = fopen(path, "re");
    char line[LINE_CAPACITY];
    while (file && fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *equals = strchr(line, '=');
        if (line[0] == '#' || line[0] == '[' || !equals) continue;
        *equals = '\0';
        line_handler(settings, line, equals + 1);
    }
    if (file) fclose(file);
}

static void clock_line(settings_t *settings, const char *key, char *value) {
    if (strcmp(key, "clock_automatic") == 0) settings->clock_automatic = atoi(value) != 0;
    else if (strcmp(key, "time_zone_automatic") == 0) settings->time_zone_automatic = atoi(value) != 0;
}

static void sync_line(settings_t *settings, const char *key, char *value) {
    if (strcmp(key, "server") == 0) server_add(settings, value);
    else if (strcmp(key, "location") == 0) snprintf(settings->location_url, sizeof(settings->location_url), "%s", value);
}

/* systemd-timesyncd's "NTP=a b c", which the kernel's DHCP client writes from option 42. */
static void dhcp_line(settings_t *settings, const char *key, char *value) {
    if (strcmp(key, "NTP") != 0) return;
    for (char *server = strtok(value, " "); server; server = strtok(NULL, " ")) server_add(settings, server);
}

/* Servers from time-sync.conf replace the others; otherwise the network's own (DHCP) come before the default. */
static void settings_read(settings_t *settings) {
    *settings = (settings_t){ .clock_automatic = 1, .time_zone_automatic = 1 };
    snprintf(settings->location_url, sizeof(settings->location_url), "%s", LOCATION_DEFAULT_URL);
    settings_file_read(CLOCK_SETTINGS, clock_line, settings);
    settings_file_read(SYNC_SETTINGS, sync_line, settings);
    if (settings->server_count) return;
    settings_file_read(DHCP_SERVERS, dhcp_line, settings);
    server_add(settings, DEFAULT_SERVER);
}

/* Only a changed status is written: the taskbar wakes and redraws on every write to /run/ocarina. */
static void status_write(const settings_t *settings, state_t *state) {
    char text[STATUS_CAPACITY];
    const char *clock = !settings->clock_automatic ? "off" : state->clock_failed ? "unreachable" : state->synchronized_at ? "synchronized" : "waiting";
    int length = snprintf(text, sizeof(text), "clock=%s\nsynchronized_at=%lld\nserver=%s\ntime_zone=%s\n", clock,
                          (long long)state->synchronized_at, state->server, settings->time_zone_automatic ? state->time_zone : "");
    if (strcmp(text, state->status) == 0) return;
    if (text_file_replace(STATUS_FILE, text, (size_t)length) < 0) fprintf(stderr, "[time-sync] cannot write %s: %s\n", STATUS_FILE, strerror(errno));
    else snprintf(state->status, sizeof(state->status), "%s", text);
}

static int backoff(int *retry) {
    int delay = *retry;
    *retry = delay * 2 < SYNC_INTERVAL ? delay * 2 : SYNC_INTERVAL;
    return delay;
}

/* Asks each server in turn and corrects the clock with the first valid answer. */
static void clock_round(const settings_t *settings, state_t *state) {
    for (int index = 0; index < settings->server_count; index++) {
        const network_endpoint_t *server = &settings->servers[index];
        sntp_result_t result;
        if (sntp_query(server, &result) < 0) continue;
        if (system_clock_adjust(result.offset_nanoseconds) < 0) fprintf(stderr, "[time-sync] cannot set the clock: %s\n", strerror(errno));
        printf("[time-sync] clock synchronized with %s: offset %lld ms\n", server->host, (long long)(result.offset_nanoseconds / NANOSECONDS_PER_MILLISECOND));
        state->synchronized_at = time(NULL);
        snprintf(state->server, sizeof(state->server), "%s", server->host);
        state->clock_failed = 0;
        state->clock_retry = FIRST_RETRY;
        state->clock_due = monotonic_seconds() + SYNC_INTERVAL;
        return;
    }
    if (!state->clock_failed) printf("[time-sync] no time server answered\n");
    state->clock_failed = 1;
    state->clock_due = monotonic_seconds() + backoff(&state->clock_retry);
}

static void location_round(const settings_t *settings, state_t *state) {
    char zone[TIME_ZONE_NAME_LIMIT];
    if (location_time_zone(settings->location_url, zone, sizeof(zone)) < 0) {
        if (state->location_retry == FIRST_RETRY) printf("[time-sync] the location service did not answer\n");
        state->location_due = monotonic_seconds() + backoff(&state->location_retry);
        return;
    }
    if (strcmp(zone, state->time_zone) != 0) {
        printf("[time-sync] time zone from the network location: %s\n", zone);
        if (time_zone_apply(zone) < 0) fprintf(stderr, "[time-sync] cannot apply the time zone %s: %s\n", zone, strerror(errno));
        snprintf(state->time_zone, sizeof(state->time_zone), "%s", zone);
    }
    state->location_retry = FIRST_RETRY;
    state->location_due = monotonic_seconds() + LOCATION_INTERVAL;
}

/* SIGHUP (the settings changed) makes both rounds due now, as they are at start. */
static void rounds_reset(const settings_t *settings, state_t *state) {
    time_t now = monotonic_seconds();
    state->clock_due = settings->clock_automatic ? now : NEVER;
    state->location_due = settings->time_zone_automatic ? now : NEVER;
    state->clock_retry = state->location_retry = FIRST_RETRY;
    state->clock_failed = 0;
    state->time_zone[0] = '\0';     /* applied again: the user may have chosen another zone meanwhile */
}

static void rounds_run(const settings_t *settings, state_t *state) {
    time_t now = monotonic_seconds();
    if (state->clock_due != NEVER && state->clock_due <= now) clock_round(settings, state);
    if (state->location_due != NEVER && state->location_due <= now) location_round(settings, state);
    status_write(settings, state);
    fflush(stdout);
}

/* Seconds until the next round is due, or -1 when nothing is wanted until a signal. */
static long next_wait(const state_t *state) {
    time_t now = monotonic_seconds(), due = NEVER;
    if (state->clock_due != NEVER) due = state->clock_due;
    if (state->location_due != NEVER && (due == NEVER || state->location_due < due)) due = state->location_due;
    if (due == NEVER) return -1;
    return due > now ? (long)(due - now) : 0;
}

int main(void) {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGHUP);
    sigaddset(&signals, SIGTERM);
    sigprocmask(SIG_BLOCK, &signals, NULL);
    static settings_t settings;
    static state_t state;
    settings_read(&settings);
    rounds_reset(&settings, &state);
    for (;;) {
        rounds_run(&settings, &state);
        long wait = next_wait(&state);
        struct timespec timeout = { wait, 0 };
        int received = sigtimedwait(&signals, NULL, wait < 0 ? NULL : &timeout);
        if (received == SIGTERM) return 0;
        if (received == SIGHUP) {
            settings_read(&settings);
            rounds_reset(&settings, &state);
        }
    }
}
