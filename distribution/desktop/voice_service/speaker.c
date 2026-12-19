/* distribution/desktop/voice_service/speaker.c — runs the unmodified espeak-ng program per utterance and reads its WAV stream (docs/desktop/voice.md). */
#include "voice_service.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define ESPEAK_PATH          "/usr/bin/espeak-ng"
#define WAV_HEADER_LENGTH    44
#define WAV_RATE_OFFSET      24
#define ARGUMENT_LIMIT       12
#define RATE_TEXT_CAPACITY   12
#define VOICE_TEXT_LENGTH    (2 * VOICE_NAME_CAPACITY + 2)
#define READ_CAPACITY        4096

/* The child: stdout into the pipe, then espeak-ng with the text as its last argument (no shell). */
static void child_run(int pipe_write, const speech_request_t *request) {
    char voice[VOICE_TEXT_LENGTH], rate[RATE_TEXT_CAPACITY];
    snprintf(voice, sizeof(voice), "%s+%s", request->language, request->variant);
    snprintf(rate, sizeof(rate), "%d", request->words_per_minute);
    char *arguments[ARGUMENT_LIMIT] = { "espeak-ng", "-b", "1", "-v", voice, "-s", rate, "--stdout", "--", (char *)request->text, NULL };
    char *environment[] = { NULL };
    if (dup2(pipe_write, STDOUT_FILENO) < 0) _exit(1);
    execve(ESPEAK_PATH, arguments, environment);
    _exit(1);
}

int speaker_start(speaker_t *speaker, const speech_request_t *request) {
    int pipe_ends[2];
    *speaker = (speaker_t){ .process = -1, .output = -1, .header_left = WAV_HEADER_LENGTH, .odd_byte = -1 };
    if (pipe2(pipe_ends, O_CLOEXEC) < 0) return -1;
    pid_t process = fork();
    if (process == 0) child_run(pipe_ends[1], request);
    close(pipe_ends[1]);
    if (process < 0) { close(pipe_ends[0]); return -1; }
    speaker->process = process;
    speaker->output = pipe_ends[0];
    return 0;
}

static int header_take(speaker_t *speaker, const uint8_t *bytes, int length) {
    int taken = length < speaker->header_left ? length : speaker->header_left;
    memcpy(speaker->header + WAV_HEADER_LENGTH - speaker->header_left, bytes, (size_t)taken);
    speaker->header_left -= taken;
    if (speaker->header_left == 0) memcpy(&speaker->sample_rate, speaker->header + WAV_RATE_OFFSET, sizeof(speaker->sample_rate));
    return taken;
}

/* Little-endian 16-bit samples; a sample split between two reads waits in odd_byte. */
int speaker_read(speaker_t *speaker, int16_t *samples, int capacity) {
    uint8_t bytes[READ_CAPACITY];
    int limit = 2 * capacity < READ_CAPACITY ? 2 * capacity : READ_CAPACITY;
    ssize_t length = read(speaker->output, bytes, (size_t)limit);
    if (length < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (length <= 0) return -1;
    int position = speaker->header_left ? header_take(speaker, bytes, (int)length) : 0, count = 0;
    for (; position < length; position++) {
        if (speaker->odd_byte < 0) { speaker->odd_byte = bytes[position]; continue; }
        samples[count++] = (int16_t)(speaker->odd_byte | (bytes[position] << 8));
        speaker->odd_byte = -1;
    }
    return count;
}

void speaker_stop(speaker_t *speaker, int interrupted) {
    if (speaker->output >= 0) close(speaker->output);
    speaker->output = -1;
    if (speaker->process <= 0) return;
    if (interrupted) kill(speaker->process, SIGKILL);
    while (waitpid(speaker->process, NULL, 0) < 0 && errno == EINTR) {}
    speaker->process = -1;
}
