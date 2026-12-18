# Audio: ALSA `/dev/snd`, Intel HDA, virtio-snd

Phase H8. Code: `kernel/drivers/audio/`. Status matrix: [../hardware.md](../hardware.md).

| File | Role |
|------|------|
| `alsa_uapi.h` | Linux `<sound/asound.h>` structures and ioctl numbers for x86_64, with `_Static_assert` sizes; shared with `distribution/userspace/alsa_test` |
| `sound_card.c/h` | card registry, `/dev/snd` directory, the driver interface (`sound_card_operations_t`), the service hook |
| `sound_pcm.c` | `/dev/snd/pcmC<n>D0p` and `pcmC<n>D0c`: the PCM ioctl ABI, mmap, poll, hardware pointer |
| `sound_control.c` | `/dev/snd/controlC<n>`: card info, mixer elements, dB TLV |
| `sound_timer.c` | `/dev/snd/timer`: the ALSA timer interface (system timer and PCM period timers) |
| `hda.c` | Intel High Definition Audio: every controller and codec, one card per codec |
| `virtio_sound.c` | virtio-snd (virtio 1.2 section 5.14) |

`sound_initialize()` (from `kmain`) probes HDA, then virtio-snd. Each card that registers logs, for example,
`[ALSA] card 0: HDA Intel, playback, capture, 4 mixer controls`. Up to 4 cards (`SOUND_CARD_MAXIMUM`) register.

## Driver interface (`sound_card.h`)
A driver fills a `sound_card_t` (names, rates, `can_pause`, `has_direction[]`, mixer controls) and calls
`sound_card_register()`. The PCM core calls the driver back:

- `stream_prepare(direction, setup)`: rate, buffer physical address, buffer and period size in bytes. The format is
  always S16_LE stereo.
- `stream_start`, `stream_stop` (with `can_pause`, a later start resumes at the same position), `stream_close`.
- `stream_position`: bytes into the buffer that the hardware has played or filled.
- `stream_application_moved` (virtio-snd): the application pointer moved, so new data can be queued.
- `service` (virtio-snd): thread-context work after an interrupt.
- `control_apply`: a mixer element changed.

The interrupt handler calls `sound_period_elapsed(card, direction)` per finished period (an atomic increment) and then
`sound_card_interrupt()`, which asks the kernel services thread ([platform.md](platform.md)) to run
`sound_service()`. That runs the driver service hooks, updates each running stream's hardware pointer and handles
XRUN and the end of DRAIN, then wakes poll and `read` waiters. **Only period interrupts drive the streams.** No timer
polls the position.

**Card lock.** Driver calls may sleep (HDA verbs wait for the RIRB interrupt, virtio-snd control requests wait for the
device), and the kernel lock is dropped while a thread sleeps. So every card has a `sleep_lock_t lock`. Each PCM ioctl,
poll, open and close, each control ioctl and each `sound_service` pass on that card holds it. `WRITEI`/`READI` and
`DRAIN` drop it while they wait for a period (the services thread needs it to move the pointer) and check the state
again afterwards. Stop and pause set the new state before they call the driver, so nothing that runs while the driver
sleeps sees a stream that claims to be running. Lock order: kernel lock, card lock, then the HDA controller lock.
Ioctl buffers are on the stack or, for the 1224-byte `snd_ctl_elem_value`, on the heap; none is static.

## PCM (`sound_pcm.c`)
Ioctls (Linux ABI, protocol 2.0.15): `PVERSION`, `INFO`, `USER_PVERSION`, `TSTAMP`, `TTSTAMP`, `HW_REFINE`,
`HW_PARAMS`, `HW_FREE`, `SW_PARAMS`, `STATUS`, `STATUS_EXT`, `DELAY`, `HWSYNC`, `SYNC_PTR`, `CHANNEL_INFO`, `PREPARE`,
`RESET`, `START`, `DROP`, `DRAIN`, `PAUSE`, `RESUME` (returns `-ENOSYS` like a card without suspend), `XRUN`,
`REWIND`, `FORWARD`, `WRITEI_FRAMES`, `READI_FRAMES`. Unknown ioctls return `-ENOTTY`.

- **Constraints** (`HW_REFINE`): access `MMAP_INTERLEAVED` or `RW_INTERLEAVED`, format S16_LE, 2 channels, 44100 or
  48000 Hz (as the card offers), periods of 64 frames or more in steps of 32 (128 bytes, the HDA BDL alignment), 2 to
  32 periods, at most 128 KiB per buffer. Ranges are refined to a fixed point like Linux `snd_pcm_hw_refine`.
- **`HW_PARAMS`** chooses like `snd_pcm_hw_params_choose`: first access, smallest rate and period, then the largest
  buffer. The 128 KiB DMA buffer is allocated once per stream and never freed, because userspace may have mapped it.
- **mmap**: the status page (`SNDRV_PCM_MMAP_OFFSET_STATUS`), the control page (refused for virtio-snd so
  alsa-lib falls back to `SYNC_PTR`, which lets the driver see every application pointer move) and the data buffer.
- **Hardware pointer**: on each update the driver position is combined with the number of period interrupts seen, so
  a pointer that wrapped between two updates is still counted correctly. Crossing `stop_threshold` gives XRUN.
- **poll** follows `snd_pcm_poll`: `POLLOUT`/`POLLIN` once `avail >= avail_min` (always while draining), plus
  `POLLERR` in every other state (XRUN, SETUP, OPEN).
- **`WRITEI`/`READI`** copy through the ring and sleep until space or data arrives, with a 10 s limit (`-EIO`,
  as in Linux). They always block: device vnodes have no per-open flags, so `O_NONBLOCK` is not seen.
- Each stream allows one open at a time (`-EBUSY`); `subdevices_avail` reports it.
- When a stream stops, the log shows its period count: `[ALSA] pcmC0D0p: stopped after 24 period interrupts, hw_ptr 24601`.

## Control (`sound_control.c`)
`PVERSION`, `CARD_INFO`, `ELEM_LIST`, `ELEM_INFO`, `ELEM_READ`, `ELEM_WRITE`, `TLV_READ` (a `DB_SCALE` per volume),
`SUBSCRIBE_EVENTS`, `PCM_NEXT_DEVICE`, `PCM_INFO`, `PCM_PREFER_SUBDEVICE`, `HWDEP_NEXT_DEVICE` and
`RAWMIDI_NEXT_DEVICE` (none: -1), `POWER_STATE` (D0). Elements are `INTEGER` volumes (with a dB scale) and `BOOLEAN`
switches, all in the `MIXER` interface. Subscribing is accepted but no events are delivered: `read` returns `-EAGAIN`
and poll never reports input.

## Timer (`sound_timer.c`)
`PVERSION`, `NEXT_DEVICE`, `SELECT`, `INFO`, `PARAMS`, `STATUS`, `START`, `STOP`, `CONTINUE`, `PAUSE`, `TREAD_OLD`,
`TREAD64`, plus `read` and poll.

- Devices: the global system timer (class `GLOBAL`, 10 ms resolution) and one PCM timer per card stream (class
  `PCM`, one tick per period interrupt).
- The system timer runs on a kernel thread that is started on first use and sleeps until the next tick deadline.
- `read` returns `snd_timer_read` records, or `snd_timer_tread` records after `TREAD`, filtered by the
  `PARAMS` event filter and merged like Linux when the queue is full.
- One client at a time (`-EBUSY`).

## Intel HDA (`hda.c`)
State lives in two structures, both allocated at probe: `hda_controller_t` (registers, CORB/RIRB, the verb wait queue,
a sleep lock, its codecs) and `hda_codec_t` (address, widgets, paths, two streams and the `sound_card_t` built on them).
1. Every PCI class 04/03 device (up to 4 controllers): map BAR0, enable memory space and bus mastering, reset the
   controller (`GCTL.CRST`) and wait for codecs in `STATESTS`. Every codec bit is probed (up to 15 per controller).
2. CORB and RIRB share one DMA page per controller. The interrupt comes from `pci_attach_interrupt` (MSI on QEMU's
   `intel-hda`, INTx through ACPI `_PRT` when MSI is off). `INTCTL` gets `GIE` and `CIE`, and `RIRBCTL` raises an
   interrupt per response, so `hda_command` sleeps on the controller's wait queue until the response arrives. Without
   an interrupt it falls back to `POLL_UNTIL`. The controller lock serializes verbs and `INTCTL` updates of all its codecs.
3. Widget graph walk per codec: the audio function group (a codec without one, such as a modem, is dropped), every
   widget's capabilities, pin configuration, amplifier capabilities and connection list. A depth-first search (at most
   6 nodes) finds the paths from output pins to a DAC and from an ADC to input pins. A path is digital when its pin is
   HDMI or DisplayPort capable or a digital (S/PDIF) widget. Each direction uses its first analog path, else its first
   digital one: power D0, connection selects, pin control, EAPD.
4. Cards: one per codec with paths. All controllers and codecs are probed first, then the codecs with an analog output
   register, then the codecs whose outputs are all digital (`HDA Intel HDMI`). So on a PC with a discrete GPU, whose
   HDMI codec sits on its own HDA controller, card 0 is still the analog jack.
5. Streams: codec slot k of a controller takes input stream descriptor k for capture (tag 2 + 2k) and output
   descriptor k for playback (tag 1 + 2k); a codec past the descriptor count gets no stream in that direction.
   `stream_prepare` builds one BDL entry per period, each with interrupt-on-completion, and sets the stream's `SIE`
   bit in `INTCTL`. The format is 16-bit stereo at 48 kHz (`0x0011`) or 44.1 kHz (base-rate bit 14). It goes to
   `SDnFMT` and to the converter. The interrupt handler acknowledges `RIRBSTS` and the `SDnSTS` of every codec's
   streams on that controller, and every buffer-completion bit counts as one period.
6. Mixer controls: `Master Playback Volume`/`Switch` and `Capture Volume`/`Switch`. A volume is the gain on the
   amplifier closest to the converter, in amplifier steps. Its dB scale comes from the amplifier capabilities (offset,
   step count, step size in 0.25 dB). Every other amplifier on the path sits at 0 dB, unmuted.
7. Boot self-test: each direction of each card runs on silence until `LPIB` advances (`[HDA] playback DMA running, position=N`,
   then the same for `capture DMA`).

## virtio-snd (`virtio_sound.c`)
Device 1AF4:1059 on the shared modern transport (`kernel/hal/bus/virtio.c`), with MSI-X or INTx. It uses the control queue
(0), the transmit queue (2) and the receive queue (3). The event queue (1, jack and period notifications) is not used.

- `PCM_INFO` picks the first output and the first input stream that support S16 stereo at 44.1 or 48 kHz.
- `stream_prepare` sends `SET_PARAMS` (buffer and period bytes, S16, the rate) and `PREPARE`. `stream_start` and
  `stream_stop` send `START` and `STOP`, and `stream_close` sends `RELEASE`, which returns every queued buffer.
  Control requests sleep on a wait queue until the device answers.
- Data moves as messages of three descriptors: the `virtio_snd_pcm_xfer` header, the data in the PCM buffer, and an
  8-byte status. A message ends at a period or buffer boundary. Playback queues messages up to the application
  pointer (`stream_application_moved`); capture keeps buffers queued up to one buffer ahead.
- The device interrupt only wakes the services thread. The `service` hook then collects used messages, advances the
  position and counts one period per completed period-sized message.
- Sleep: `suspend` takes the card lock (no PCM call meets the reset device), drops the messages in flight (their bytes
  are queued again from the last completed position) and resets the device; `resume` restores the transport and its
  three queues, sends `SET_PARAMS` and `PREPARE` for a prepared stream and `START` for a running one, then releases the
  lock. HDA does the same with its controller ([sleep.md](sleep.md#driver-resume)).

## Proof (`make test` steps 11 and 17)
`distribution/userspace/alsa_test` (module `alsa_test`, started after `drm_test`) uses raw ioctls only. For every card
(`controlC0`, `controlC1`, ... until one is missing) it logs `[alsa-test] card N: mixer and playback`, then:

- control: lists the elements, then writes `Master Playback Volume` and reads it back, and reads its dB TLV;
- playback: refines and sets parameters, writes 24576 frames with `WRITEI`, drains, and checks `hw_ptr` (a card
  without a playback stream is skipped).

Then the timer: it selects the system timer, starts it and reads a tick event after poll. It ends with
`[alsa-test] all checks passed`. The kernel log shows the period interrupts behind each card
(`pcmC1D0p: stopped after 24 period interrupts`). Step 11 runs it on HDA and, when QEMU has `virtio-sound-pci`, on
virtio-snd. Step 17 runs it on two HDA controllers, the second one (`ich9-intel-hda`, MSI off) on an INTx line from
ACPI `_PRT` ([../testing.md](../testing.md)). Two codecs on one controller (`hda-duplex` at address 0 and `hda-output`
at 1) were checked by hand and give two cards that both play.

## Remaining gap
- `/proc/asound` (cards, devices, pcm info, COMPAT-1). alsa-lib works without it through `/dev/snd`, but `aplay -l`
  and some PipeWire paths read it. `/sys/class/sound` exists: `cardN` below the controller's PCI (or virtio) device
  with `controlCN`, `pcmCNDMp/c` and the global `timer` as class devices with Linux's static minors (see
  [driver-model.md](driver-model.md#objects)).
- Per-open state: one opener per PCM stream and per timer, and control events are never delivered (needed by
  mixers that follow volume changes).
- `O_NONBLOCK` on PCM (`WRITEI`/`READI` always block), non-interleaved access (`WRITEN`/`READN`), `LINK`/`UNLINK`.
- More formats (S24, S32, float), more than 2 channels, rates other than 44.1/48 kHz, more than one PCM device per
  card.
- HDA: physical jack switching validation, HDMI/DisplayPort audio setup (ELD, infoframes, channel mapping: the
  HDMI card registers and its stream runs, but monitors may stay silent), codec-specific fixups (Linux
  `patch_realtek.c` and friends). The analog-first card order has not been checked on a real PC with a discrete GPU yet
  (QEMU has no HDMI codec).
- virtio-snd: the event queue, channel maps, jacks.

## Analog jack routing

The HDA driver reads initial pin presence, receives unsolicited events and updates the
active routes and mixer jack controls. QEMU checks mixer access and PCM playback.
After `make iso`, run `bash tools/test/hardware/hardware_routes.sh` for pin-sense injection and QEMU playback.
Verify insertion, removal, speaker mute and capture gain using a real headset and codec.
