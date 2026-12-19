/* distribution/desktop/toolkit/speech.c — read aloud: one request line per text to the voice service (docs/desktop/voice.md). */
#include "toolkit_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define VOICE_SOCKET_NAME   "ocarina-voice"
#define WORDS_PER_MINUTE    175.0f
#define REQUEST_CAPACITY    2048
#define FIRST_PRINTABLE     0x20

static int voice_connect(void) {
    const char *directory = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (!directory || snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s", directory, VOICE_SOCKET_NAME) >= (int)sizeof(address.sun_path))
        return -1;
    int descriptor = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (descriptor < 0) return -1;
    if (connect(descriptor, (struct sockaddr *)&address, sizeof(address)) < 0) { close(descriptor); return -1; }
    return descriptor;
}

/* Tabs and line breaks separate the request's fields, so control characters in the text become spaces. */
static void text_append(char *request, size_t capacity, const char *text) {
    size_t length = strlen(request);
    for (; *text && length + 2 < capacity; text++) request[length++] = (unsigned char)*text < FIRST_PRINTABLE ? ' ' : *text;
    request[length++] = '\n';
    request[length] = 0;
}

static int request_send(toolkit_speech_client_t *client, const char *request, size_t length) {
    if (client->socket < 0) client->socket = voice_connect();
    if (client->socket < 0) return -1;
    if (send(client->socket, request, length, MSG_NOSIGNAL) == (ssize_t)length) return 0;
    close(client->socket);
    client->socket = -1;
    return -1;
}

void toolkit_speak(toolkit_window_t *window, const toolkit_speech_t *speech) {
    toolkit_speech_client_t *client = &window->speech;
    char request[REQUEST_CAPACITY];
    int header = snprintf(request, sizeof(request), "speak\t%s\t%s\t%d\t", speech->language ? speech->language : client->language,
                          speech->variant ? speech->variant : client->variant, (int)(client->speed * WORDS_PER_MINUTE + 0.5f));
    if (header < 0 || header >= (int)sizeof(request)) return;
    text_append(request, sizeof(request), speech->text);
    size_t length = strlen(request);
    if (request_send(client, request, length) < 0) request_send(client, request, length);   /* the service may have restarted */
}

void toolkit_window_set_voice(toolkit_window_t *window, const toolkit_voice_t *voice) {
    toolkit_speech_client_t *client = &window->speech;
    snprintf(client->language, sizeof(client->language), "%s", voice->language);
    snprintf(client->variant, sizeof(client->variant), "%s", voice->variant);
    client->speed = voice->speed;
    client->read_focus = voice->read_focus;
}

void toolkit_speak_focus_name(toolkit_window_t *window, const char *text) {
    if (window->speech.read_focus) toolkit_speak(window, &(toolkit_speech_t){ text, NULL, NULL });
}

void toolkit_speech_focus_send(toolkit_window_t *window) {
    char *name = window->interaction.spoken_name;
    if (name[0] && window->speech.read_focus) toolkit_speak(window, &(toolkit_speech_t){ name, NULL, NULL });
    name[0] = 0;
}
