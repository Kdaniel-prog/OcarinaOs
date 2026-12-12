# Audio driver: Intel High Definition Audio

Phase H3. Code: `hal/audio/hda.c` (controller, codec, streams), `hal/audio/sound.c` (kernel `sound_*` API).
Status matrix: [../hardware.md](../hardware.md). Polling and DMA memory work as described in
[storage.md](storage.md#polling-instead-of-interrupts).

## Controller
1. Finds the first PCI class 04/03 device, maps BAR0, enables memory space and bus mastering.
2. Stops the CORB/RIRB engines, enters reset (`GCTL.CRST = 0`), leaves it, waits 1 ms for codecs to wake and then
   for a bit in `STATESTS`. `INTCTL` stays 0: no interrupts.
3. CORB and RIRB share one DMA page (CORB at 0, RIRB at 1024) with the largest supported ring size.
   `RINTCNT = 1` and `RIRBCTL.RINTCTL` are set, and the driver clears `RIRBSTS` after every response.
   Some controllers (QEMU's included) stop the CORB engine when the response count is reached until that status
   bit is cleared.

## Verbs
`hda_command` writes one verb into the CORB, bumps `CORBWP` and polls `RIRBWP` for the response. The first codec in
`STATESTS` is used. Its vendor/device ID is logged (`[HDA] codec 0 vendor=0x1af40022` for QEMU's `hda-duplex`).

## Widget graph walk
The driver finds the audio function group under the root node and reads every widget: capabilities, pin
capabilities, configuration default, amplifier capabilities (widget override or function group default) and the
connection list (first 16 entries; range entries count as plain entries so connection indexes stay valid).

Paths are found by a depth-first search along connection lists through mixers and selectors, at most 6 nodes deep:

- output: from every output-capable pin whose connectivity is not "none" to the first DAC reachable;
- input: from an ADC to every input-capable pin.

Each path stores its nodes and the connection index taken at each node. `hda_path_enable` powers the nodes (D0),
sets connection selects (not on mixers, which sum their inputs), the pin control (OUT, plus HP for headphones, or
IN) and EAPD where supported. `hda_path_set_volume` puts the volume and mute on the amplifier closest to the
converter (DAC output amp, ADC input amp) and every other amplifier on the path at 0 dB, unmuted.

## Streams and DMA
One stream descriptor per direction: the first input stream for capture (tag 2) and the first output stream for
playback (tag 1). Each owns a 64 KiB buffer, allocated on first use, described by a two-entry cyclic BDL.
Format: 48 kHz, 16-bit, stereo (`0x0011`), written both to `SDnFMT` and to the converter, and the converter is bound
to the stream tag with `SET_CHANNEL_STREAMID`.

Boot self-test (`hda_stream_self_test`): play silence on the default output and record on the default input; the
driver prints `[HDA] playback DMA running, position=N` once `SDnLPIB` advances, then stops the stream.

## `sound_*` API (`hal/audio/sound.h`)
- `sound_initialize` runs the steps above, enables the first output and input path and runs the self-test.
- `sound_enumerate_outputs` / `sound_enumerate_inputs` list paths as devices named after the pin's default device
  ("Speaker", "Headphones", "Line Out", "Microphone", "Line In") with ids `pin<node>`.
- `sound_set_output` / `sound_set_input` switch the active pin; `sound_set_volume`, `sound_set_mute`,
  `sound_set_microphone_volume` program the amplifiers.
- `sound_test_tone` fills the playback buffer with a 250 ms, 1 kHz sine (integer Bhaskara approximation, because
  the kernel has no floating point), runs the stream until `LPIB` passes the tone and stops it.

## Not yet
Interrupt-driven streaming (needs MSI from phase H1), a ring buffer API and `/dev/snd` (ALSA-compatible, needed by
PipeWire in phase U3), more than one codec, jack detection (unsolicited responses), HDMI audio, sample rates
other than 48 kHz, virtio-snd.
