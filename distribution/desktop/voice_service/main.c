/* distribution/desktop/voice_service/main.c — ocarina-voice: waits for requests and speaks the newest one (docs/desktop/voice.md). */
#include "voice_service.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SOCKET_NAME            "ocarina-voice"
#define SOCKET_PATH_CAPACITY   108
#define LOGGED_TEXT_LENGTH     40
#define UTF8_CONTINUATION_MASK 0xC0
#define UTF8_CONTINUATION      0x80
#define SAMPLE_CAPACITY        2048

static void request_log(const speech_request_t *request) {
    int length = (int)strlen(request->text);
    if (length > LOGGED_TEXT_LENGTH) length = LOGGED_TEXT_LENGTH;
    while (length > 0 && ((unsigned char)request->text[length] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) length--;
    fprintf(stderr, "[voice] speaking %s+%s: %.*s\n", request->language, request->variant, length, request->text);
}

/* Plays what the speaker sent; the sound device opens with the first samples, when the rate is known. Returns -1 at the end. */
static int samples_play(speaker_t *speaker, sound_output_t **output, int *opened) {
    static int16_t samples[SAMPLE_CAPACITY];
    int count = speaker_read(speaker, samples, SAMPLE_CAPACITY);
    if (count <= 0) return count;
    if (!*opened) { *opened = 1; *output = sound_open(speaker->sample_rate); }
    if (*output && sound_write(*output, samples, count) < 0) { sound_close(*output, 1); *output = NULL; }
    return 0;
}

/* Speaks until the text ends or a new request cuts in. */
static void speak(const speech_request_t *request) {
    request_log(request);
    speaker_t speaker;
    if (speaker_start(&speaker, request) < 0) { fprintf(stderr, "[voice] cannot start espeak-ng\n"); return; }
    sound_output_t *output = NULL;
    int opened = 0, interrupted = 0;
    for (;;) {
        int events = requests_wait(speaker.output);
        if (events & WAIT_REQUEST) { interrupted = 1; break; }
        if ((events & WAIT_SOUND) && samples_play(&speaker, &output, &opened) < 0) break;
    }
    speaker_stop(&speaker, interrupted);
    sound_close(output, interrupted);
}

int main(void) {
    static speech_request_t request;   /* a copy: the socket overwrites the pending one while this one is spoken */
    const char *directory = getenv("XDG_RUNTIME_DIR");
    char path[SOCKET_PATH_CAPACITY];
    signal(SIGPIPE, SIG_IGN);
    if (!directory || snprintf(path, sizeof(path), "%s/%s", directory, SOCKET_NAME) >= (int)sizeof(path) || requests_open(path) < 0) {
        fprintf(stderr, "[voice] cannot listen in $XDG_RUNTIME_DIR\n");
        return 1;
    }
    fprintf(stderr, "[voice] listening on %s\n", path);
    for (;;) {
        const speech_request_t *pending = requests_take();
        if (!pending) { requests_wait(-1); continue; }
        request = *pending;
        speak(&request);
    }
}
