# Audio: ALSA `/dev/snd`, Intel HDA, virtio-snd, USB audio

Phase H8. Code: `kernel/drivers/audio/`. Status matrix: [../hardware.md](../hardware.md).

| File (in `kernel/drivers/audio/`) | Role |
|------|------|
| `alsa/alsa_uapi.h` | Linux `<sound/asound.h>` structures and ioctl numbers for x86_64, with `_Static_assert` sizes; shared with `distribution/userspace/alsa_test` |
| `alsa/sound_card.c/h` | card registry, `/dev/snd` directory, the driver interface (`sound_card_operations_t`), hot-unplug, the service hook |
| `alsa/sound_format.c` | the sample formats (S16_LE, S24_3LE, S32_LE) and the 13 rates of Linux `SNDRV_PCM_RATE_*` |
| `alsa/sound_pcm.c` | `/dev/snd/pcmC<n>D0p` and `pcmC<n>D0c`: the PCM ioctl ABI, mmap, poll, hardware pointer |
| `alsa/sound_control.c` | `/dev/snd/controlC<n>`: card info, mixer elements, dB TLV |
| `alsa/sound_timer.c` | `/dev/snd/timer`: the ALSA timer interface (system timer and PCM period timers) |
| `hda/hda.c`, `hda_route.c` | Intel High Definition Audio: every controller and codec, one card per codec |
| `virtio/virtio_sound.c` | virtio-snd (virtio 1.2 section 5.14) |
| `usb/usb_audio*.c` | USB Audio Class 1 and 2: one card per Audio Control interface (below) |

`sound_initialize()` (from `kmain`) probes HDA, then virtio-snd. Each card that registers logs, for example,
`[ALSA] card 0: HDA Intel, playback, capture, 4 mixer controls`. Up to 8 cards (`SOUND_CARD_MAXIMUM`) register; an unplugged card's slot is reused.

## Driver interface (`sound_card.h`)
A driver fills a `sound_card_t` (names, `capabilities[direction]` with its rates, formats and channel range, `can_pause`,
`has_direction[]`, mixer controls) and calls
`sound_card_register()`. The PCM core calls the driver back:

- `stream_supported(direction, setup)` (USB audio): `HW_PARAMS` asks whether one rate, format and channel count exists
  together; the capabilities are only their union.
- `stream_prepare(direction, setup)`: rate, format, channels, frame size, buffer address, buffer and period size in
  bytes. HDA and virtio-snd offer only S16_LE stereo.
- `stream_start`, `stream_stop` (with `can_pause`, a later start resumes at the same position), `stream_close`.
- `stream_position`: bytes into the buffer that the hardware has played or filled.
- `stream_application_moved` (virtio-snd): the application pointer moved, so new data can be queued.
- `service` (virtio-snd): thread-context work after an interrupt.
- `control_apply`: a mixer element changed.
- `card_free`: the last reference to an unplugged card is gone (below).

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
sleeps sees a stream that claims to be running. Lock order: card lock, then the HDA controller lock, the USB control lock or the xHCI lock ([usb.md](usb.md#locking)).
The card table has its own spinlock: `sound_card_get` returns a card with a reference taken under it, and a
registration lock orders the creation and removal of `/dev/snd` nodes. A PCM waiter counts the wake-ups it may miss
while it drops the card lock (`wake_sequence`) and sleeps with `linux_wait_queue_sleep_unless`, so no wake-up from
another CPU is lost. Every PCM, control and timer path therefore runs correctly without the kernel lock, and every
`/dev/snd` open installs `lock_free` file operations (`sound_file_attach`): read, poll and ioctl reach the node without
it (KLOCK-1 stage 7, [../kernel/scheduler.md](../kernel/scheduler.md#files-without-the-kernel-lock)). `mmap` of a PCM ring
takes no card lock, because the mmap caller holds the address-space lock and a card-lock holder may fault on user
memory: `HW_PARAMS` publishes the ring's physical address before its virtual one (release order) and the mapping
reads them, `disconnected` and the state with atomic loads. The global PCM timer keeps its fields under its own
`timer_lock` spinlock and copies to user memory only after releasing it. `make test` step 31 checks capture while
three threads call `STATUS`, poll and the volume controls on the same card (`UAC1-RACE`).

**Hot-unplug** (`sound_card_disconnect`, from the driver's thread): under the card lock the card becomes
`disconnected`, so no driver operation runs afterwards, and every open stream goes to `SNDRV_PCM_STATE_DISCONNECTED`.
Ioctls then return `-ENODEV`, `WRITEI`/`READI`/`DRAIN` waiters wake with `-ENODEV`, poll reports `POLLERR | POLLHUP`, a
PCM timer selected on the card stops, and the `/dev/snd` nodes and class devices go. Each node and the driver hold a
card reference; the last one (after the last open file and mapping) frees the PCM buffers and calls `card_free`. So a
mapped ring stays valid for a program that has not closed it yet, as on Linux.
Ioctl buffers are on the stack or, for the 1224-byte `snd_ctl_elem_value`, on the heap; none is static.

## PCM (`sound_pcm.c`)
Ioctls (Linux ABI, protocol 2.0.15): `PVERSION`, `INFO`, `USER_PVERSION`, `TSTAMP`, `TTSTAMP`, `HW_REFINE`,
`HW_PARAMS`, `HW_FREE`, `SW_PARAMS`, `STATUS`, `STATUS_EXT`, `DELAY`, `HWSYNC`, `SYNC_PTR`, `CHANNEL_INFO`, `PREPARE`,
`RESET`, `START`, `DROP`, `DRAIN`, `PAUSE`, `RESUME` (returns `-ENOSYS` like a card without suspend), `XRUN`,
`REWIND`, `FORWARD`, `WRITEI_FRAMES`, `READI_FRAMES`. Unknown ioctls return `-ENOTTY`.

- **Constraints** (`HW_REFINE`): access `MMAP_INTERLEAVED` or `RW_INTERLEAVED`, the direction's formats, channel range and
  rates; sample bits, frame bits, bytes, frames and times refine each other (Linux `snd_pcm_hw_rule_*`), periods of 64 frames or more in steps of 32 (128 bytes, the HDA BDL alignment), 2 to
  32 periods, at most 128 KiB per buffer. Ranges are refined to a fixed point like Linux `snd_pcm_hw_refine`.
- **`HW_PARAMS`** chooses like `snd_pcm_hw_params_choose`: first access and format, fewest channels, smallest rate
  and period, then the largest buffer; the driver's `stream_supported` must accept the combination. The 128 KiB DMA buffer is allocated once per stream and never freed, because userspace may have mapped it.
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

## USB audio (`usb/`, ticket H05)
`usb_audio_driver` binds every Audio Control interface (class 1, subclass 1) through the usb bus and registers one
ALSA card per interface, named like Linux `snd-usb-audio`: the product string (or `USB Device 0xVVVV:0xPPPP`), the long
name `<manufacturer> <product> at usb-<bus path>, <speed> speed`, `/sys/class/sound/cardN` below the USB interface.

- **Descriptors** (`usb_audio_descriptors.c`, untrusted input, bounds-checked against each subtype's minimum length
  from the UAC 1.0 and 2.0 specifications): the protocol of the AC interface picks the version (0x00 UAC1, 0x20 UAC2).
  Terminals, mixer, selector, feature, processing, effect and extension units and the UAC2 clock source, selector and
  multiplier become entities indexed by identifier (a 256-entry table, O(1) lookup). Every alternate setting of an Audio
  Streaming interface that carries Type I PCM (`AS_GENERAL` + `FORMAT_TYPE`) and links to a terminal of the right kind
  becomes a stream choice: direction (an OUT data endpoint plays), format (2, 3 and 4-byte subslots are S16_LE,
  S24_3LE and S32_LE), channels, rates and the asynchronous feedback endpoint.
- **Rates:** UAC1 lists them in the format descriptor (discrete or a continuous range); UAC2 asks the clock source
  behind the terminal (through selectors and multipliers) for its `RANGE` at probe. Both map to the Linux rate bits.
- **Mixer** (`usb_audio_mixer.c`, Linux `parse_audio_unit`): from each output terminal back to its input terminal,
  each feature unit's volume and mute (the master channel, or all logical channels together) become
  `<terminal> Playback|Capture Volume|Switch` elements (`PCM`, `Mic`, `Speaker`, `Headphone`, `Line`). Volume ranges
  come from `GET_MIN/MAX/RES` (UAC1) or `RANGE` (UAC2) in 1/256 dB and give the dB TLV.
- **Streams** (`usb_audio_stream.c`): `HW_PARAMS` checks with `stream_supported` that one alternate setting has the
  rate, format and channels together; `PREPARE` opens a `usb_stream_t` on that alternate setting, sets the rate
  (UAC1 `SET_CUR` on the endpoint when it has the control, UAC2 on a programmable clock source) and queues about one
  period of packets, interrupting twice per queue. Playback packets carry the frames per interval in 16.16 fixed
  point (Linux `freqn`), so 44.1 kHz alternates 44 and 45 frames; capture copies each packet into the ring.
- **Feedback** (asynchronous OUT): the feedback endpoint's value replaces the nominal rate after its format is found
  (10.14 or 16.16, Linux `snd_usb_handle_sync_urb`), and values far from the nominal rate are ignored.
- **Position** advances when a packet completes (playback: its frames; capture: the frames received), which drives the
  period interrupts of the PCM core. Frames past the application pointer go out as silence and lead to the XRUN.
- **Locking:** the transfer callbacks run under the xHCI lock; they read `running` and write the position with
  atomics, and only the card lock's holders open, close, start and stop streams. Class requests use the card's own
  DMA page under the card lock.
- **Hot-unplug:** the USB core disables the slot first, so every queued packet completes as cancelled and no DMA
  reaches the ring any more; then `usb_audio_disconnect` calls `sound_card_disconnect`, closes the streams (their DMA
  memory is kept if the controller never confirmed the stop) and drops its reference.

Missing: UAC3 and BADD devices, implicit feedback (devices that clock playback from their capture endpoint), mixer and
selector unit controls, switching a clock selector, jack detection through interrupt endpoints, quirk tables, MIDI, and
more than one PCM device per card (a card takes the first playback and capture terminal pair).

## Proof (`make test` steps 11, 17 and 30)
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

Step 30 (`tools/test/hardware/usb/usb_audio.sh`, [../testing.md](../testing.md)) boots twice with the guest program
`usb_audio_test.c`, which uses only Linux ALSA ioctls and runs unchanged on Linux. The first boot has QEMU's
`usb-audio` (UAC1, `multi=on`): card naming, mixer and dB scale, 2, 6 and 8 channel playback (alternate settings 1 to
3), a 1 kHz tone the host finds again in QEMU's WAV output, and an unplug during playback (`-ENODEV`, `POLLERR`, the
nodes go, the card is freed after close). The second boot uses `usb_redirect_device.py`, a host program that speaks
the usbredir protocol to two `usb-redir` ports: a high-speed UAC2 headset (clock source with 44.1, 48 and 96 kHz, 16
and 24-bit playback with asynchronous feedback at 1.001 times the rate, mono capture, playback and capture feature
units) and a full-speed UAC1 microphone (16 and 48 kHz with the endpoint rate control). The device side checks that
the frames per packet follow its feedback and that the sample ramp arrives unbroken; both devices are unplugged while
they stream. QEMU 11.1 from source has no usb-redir, so the script uses the distribution's QEMU for that boot and
reports SKIP without one.

## Remaining gap
- `/proc/asound` (cards, devices, pcm info, COMPAT-1). alsa-lib works without it through `/dev/snd`, but `aplay -l`
  and some PipeWire paths read it. `/sys/class/sound` exists: `cardN` below the controller's PCI (or virtio) device
  with `controlCN`, `pcmCNDMp/c` and the global `timer` as class devices with Linux's static minors (see
  [driver-model.md](driver-model.md#objects)).
- Per-open state: one opener per PCM stream and per timer, and control events are never delivered (needed by
  mixers that follow volume changes).
- `O_NONBLOCK` on PCM (`WRITEI`/`READI` always block), non-interleaved access (`WRITEN`/`READN`), `LINK`/`UNLINK`.
- Float formats and big-endian samples, more than one PCM device per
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
