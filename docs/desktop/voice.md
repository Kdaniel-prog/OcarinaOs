# Voice service

`ocarina-voice` (`distribution/desktop/voice_service/`, built by `distribution/voice.mk`) reads text aloud for every
toolkit client: the setup wizard's read-aloud button and Ctrl+Alt+R, and later the desktop's read-aloud feature (UI-4).
It is the one place that speaks, so a new request always cuts off the one before, whichever window sent it.

## How it works
- Init starts it from `/etc/ocarina/services/voice` (`restart=on-failure`); it listens on the AF_UNIX stream socket
  `$XDG_RUNTIME_DIR/ocarina-voice` (`/tmp/ocarina-voice` in the live session) and logs `[voice] listening on <path>`.
- A request is one line: `speak\t<language>\t<variant>\t<words per minute>\t<text>`, or `stop`. Only the newest request
  counts: the service sleeps in `poll` on the clients and the speaker, never polls on a timer.
- Each utterance runs the unmodified `espeak-ng` program (`espeak-ng -b 1 -v <language>+<variant> -s <wpm> --stdout -- <text>`) and reads
  its WAV stream from a pipe. The first samples give the rate; then the first ALSA playback device
  (`/dev/snd/pcmC<N>D0p`, raw `ioctl`s, 48 kHz or 44.1 kHz stereo, 4 periods of 1024 frames) is opened and the mono
  samples are written to both channels. At the end the buffer drains; an interrupted utterance drops it.
- No sound card: the service keeps running and logs `[voice] no sound card` once, so clients need no special case.

## Clients
The toolkit side is `distribution/desktop/toolkit/speech.c`:
- `toolkit_window_set_voice(window, &(toolkit_voice_t){ language, variant, speed, read_focus })` sets the voice later
  requests use (speed 1.0 = 175 words per minute); with `read_focus` set, Tab and the arrow keys read the name of the
  control that gets the focus.
- `toolkit_speak(window, &(toolkit_speech_t){ text, language, variant })` sends one request; NULL fields use the window's
  voice. It connects on first use, sends again once after a service restart and does nothing while the service is not
  running.

The setup wizard sets the voice from its Text size and voice page ([setup-wizard.md](setup-wizard.md#answers)):
`/etc/ocarina/accessibility.conf` keeps `read_aloud`, `voice` (the variant) and `speech_speed` for the desktop.

## Voices and languages
| Name in the UI | eSpeak NG variant | Description |
|----------------|-------------------|-------------|
| Anna | `f1` | female, calm (the default) |
| Berta | `f5` | female, bright |
| Imre | `m4` | male, deep |

The ISO carries the dictionaries and language files of the wizard's languages only (`VOICE_DICTIONARIES` and
`VOICE_LANGUAGE_FILES` in `voice.mk`), compiled at build time. The language of a request is the locale prefix
(`hu`, `de`), except `en-us` and `pt-br`. Program, data and licences ship as the `archive:voice` boot module, unpacked
into the ramfs at boot ([filesystems.md](../kernel/filesystems.md#boot-archives)).

## Licence
eSpeak NG is GPL-3.0-or-later and the OcarinaOs code is GPL-2.0-only, so they never link: `ocarina-voice` runs the
`espeak-ng` program as a separate process. Its licence ships in `/usr/share/licenses/espeak-ng/`; the program is built
unmodified from the upstream release tarball (checked by SHA-256 in `tools/fetch_release.sh`), which is the
corresponding source to offer beside every ISO release ([CREDITS.md](../../CREDITS.md)).
