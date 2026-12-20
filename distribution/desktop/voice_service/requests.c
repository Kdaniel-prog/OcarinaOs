/* distribution/desktop/voice_service/requests.c — the voice socket: one line per request, "speak\t<language>\t<variant>\t<wpm>\t<text>" or "stop" (docs/desktop/voice.md). */
#include "voice_service.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CLIENT_LIMIT       8            /* the shell, setup and a few apps: a short array scan */
#define LINE_CAPACITY      (VOICE_TEXT_CAPACITY + 64)
#define LISTEN_BACKLOG     4
#define FIELD_COUNT        5
#define RATE_MINIMUM       80           /* eSpeak NG's limits in words per minute */
#define RATE_MAXIMUM       450

typedef struct {
    int    descriptor;
    char   line[LINE_CAPACITY];
    size_t length;
} client_t;

static struct {
    int              listener;
    client_t         clients[CLIENT_LIMIT];
    int              client_count;
    speech_request_t request;
    int              pending;
} service = { .listener = -1 };

int requests_open(const char *path) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (snprintf(address.sun_path, sizeof(address.sun_path), "%s", path) >= (int)sizeof(address.sun_path)) return -1;
    unlink(path);
    service.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (service.listener < 0) return -1;
    if (bind(service.listener, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(service.listener, LISTEN_BACKLOG) < 0) return -1;
    return 0;
}

/* Language and variant names become file names inside espeak-ng-data, so only [a-z0-9-] is accepted. */
static int name_valid(const char *name) {
    if (!name[0] || strlen(name) >= VOICE_NAME_CAPACITY) return 0;
    for (; *name; name++)
        if (!((*name >= 'a' && *name <= 'z') || (*name >= '0' && *name <= '9') || *name == '-')) return 0;
    return 1;
}

static void speak_parse(char **fields) {
    int rate = atoi(fields[3]);
    if (!name_valid(fields[1]) || !name_valid(fields[2]) || rate < RATE_MINIMUM || rate > RATE_MAXIMUM) return;
    speech_request_t *request = &service.request;
    snprintf(request->language, sizeof(request->language), "%s", fields[1]);
    snprintf(request->variant, sizeof(request->variant), "%s", fields[2]);
    request->words_per_minute = rate;
    snprintf(request->text, sizeof(request->text), "%s", fields[4]);
    service.pending = 1;
}

/* Returns 1 when the line was a request. */
static int line_handle(char *line) {
    if (strcmp(line, "stop") == 0) { service.pending = 0; return 1; }
    char *fields[FIELD_COUNT], *cursor = line;
    for (int index = 0; index < FIELD_COUNT; index++) fields[index] = index < FIELD_COUNT - 1 ? strsep(&cursor, "\t") : cursor;
    if (!fields[FIELD_COUNT - 1] || strcmp(fields[0], "speak") != 0) return 0;
    speak_parse(fields);
    return 1;
}

static void client_remove(int index) {
    close(service.clients[index].descriptor);
    service.clients[index] = service.clients[--service.client_count];
}

/* Reads what the client sent; complete lines are handled, a line longer than the buffer is dropped. Returns 1 for a request. */
static int client_read(int index) {
    client_t *client = &service.clients[index];
    ssize_t received = read(client->descriptor, client->line + client->length, sizeof(client->line) - 1 - client->length);
    if (received <= 0) { if (received == 0 || errno != EAGAIN) client_remove(index); return 0; }
    client->length += (size_t)received;
    client->line[client->length] = 0;
    int requested = 0;
    char *end;
    while ((end = memchr(client->line, '\n', client->length))) {
        *end = 0;
        requested |= line_handle(client->line);
        client->length -= (size_t)(end + 1 - client->line);
        memmove(client->line, end + 1, client->length);
    }
    if (client->length == sizeof(client->line) - 1) client->length = 0;
    return requested;
}

static void client_accept(void) {
    int descriptor = accept4(service.listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (descriptor < 0) return;
    if (service.client_count == CLIENT_LIMIT) { close(descriptor); return; }
    service.clients[service.client_count++] = (client_t){ descriptor, { 0 }, 0 };
}

int requests_wait(int speaker_output) {
    struct pollfd waits[CLIENT_LIMIT + 2] = { { service.listener, POLLIN, 0 }, { speaker_output, POLLIN, 0 } };
    int count = service.client_count;
    for (int index = 0; index < count; index++) waits[index + 2] = (struct pollfd){ service.clients[index].descriptor, POLLIN, 0 };
    if (poll(waits, (nfds_t)count + 2, -1) <= 0) return 0;
    int events = (waits[1].revents & (POLLIN | POLLHUP | POLLERR)) ? WAIT_SOUND : 0;
    for (int index = count - 1; index >= 0; index--)   /* backwards: client_remove moves the last client into the gap */
        if (waits[index + 2].revents && client_read(index)) events |= WAIT_REQUEST;
    if (waits[0].revents & POLLIN) client_accept();
    return events;
}

const speech_request_t *requests_take(void) {
    if (!service.pending) return NULL;
    service.pending = 0;
    return &service.request;
}
