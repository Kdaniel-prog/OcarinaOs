/* distribution/desktop/voice_service/voice_service.h — ocarina-voice: speaks text from local clients with eSpeak NG through ALSA (docs/desktop/voice.md). */
#pragma once
#include <stdint.h>
#include <sys/types.h>

#define VOICE_NAME_CAPACITY 16          /* "pt-br", "f1" */
#define VOICE_TEXT_CAPACITY 2048

/* One "speak" request: the newest one cuts off whatever is still being read. */
typedef struct {
    char language[VOICE_NAME_CAPACITY];
    char variant[VOICE_NAME_CAPACITY];
    int  words_per_minute;
    char text[VOICE_TEXT_CAPACITY];
} speech_request_t;

enum {
    WAIT_REQUEST = 1u << 0,             /* a new request or "stop" came in */
    WAIT_SOUND   = 1u << 1,             /* the speaker's output can be read */
};

/* requests.c: the listening socket and its clients. */
int  requests_open(const char *path);
/* Sleeps until a client or the speaker's output (-1: none) has something, reads the clients; returns WAIT_* bits. */
int  requests_wait(int speaker_output);
/* The newest request, or NULL when the last one was "stop" or was already taken. */
const speech_request_t *requests_take(void);

/* speaker.c: one espeak-ng process per utterance, its WAV output read from a pipe. */
typedef struct {
    pid_t   process;
    int     output;                     /* read end of the pipe, -1 when closed */
    int     header_left;                /* bytes of the WAV header still to skip */
    int     sample_rate;                /* from the header */
    uint8_t header[44];
    int     odd_byte;                   /* -1, or the first byte of a sample split between two reads */
} speaker_t;

int  speaker_start(speaker_t *speaker, const speech_request_t *request);
/* Reads the samples that arrived and returns their count; -1 at the end of the speech or on an error. */
int  speaker_read(speaker_t *speaker, int16_t *samples, int capacity);
/* Waits for the process to end; interrupted kills it first. */
void speaker_stop(speaker_t *speaker, int interrupted);

/* sound.c: the first ALSA playback device, opened for one utterance at a time. */
typedef struct sound_output sound_output_t;
sound_output_t *sound_open(int source_rate);
/* Plays mono samples at the source rate; blocks while the device buffer is full. Returns -1 when the device failed. */
int  sound_write(sound_output_t *output, const int16_t *samples, int count);
/* Lets the buffered sound finish (drain) or drops it (interrupted), then closes the device. */
void sound_close(sound_output_t *output, int interrupted);
