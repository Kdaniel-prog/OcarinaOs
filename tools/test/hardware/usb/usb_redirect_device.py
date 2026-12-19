#!/usr/bin/env python3
"""Synthetic USB devices on a QEMU usb-redir socket: a UAC2 headset, a UAC1 microphone and UVC cameras.

QEMU has no webcam, no UAC2 device and no USB microphone. This program speaks the usbredir protocol
(spice usbredir, docs/usb-redirection-protocol.md) as the "USB host" side, so the guest's xHCI driver, USB core,
audio and video class drivers see a real device on a real QEMU USB port. Usage:

    usb_redirect_device.py <unix socket path> <personality> <report file>

The socket is created here; QEMU connects to it with -chardev socket,path=<socket> and -device usb-redir.
Every check result is written to the report file as one "USB-REDIRECT-<NAME> ..." line. See docs/testing.md.
"""
import functools
import os
import select
import socket
import struct
import sys
import time

# usbredirproto.h message types and capabilities.
HELLO, DEVICE_CONNECT, DEVICE_DISCONNECT, RESET, INTERFACE_INFO, ENDPOINT_INFO = 0, 1, 2, 3, 4, 5
SET_CONFIGURATION, GET_CONFIGURATION, CONFIGURATION_STATUS = 6, 7, 8
SET_ALTERNATE_SETTING, GET_ALTERNATE_SETTING, ALTERNATE_SETTING_STATUS = 9, 10, 11
START_ISOCHRONOUS_STREAM, STOP_ISOCHRONOUS_STREAM, ISOCHRONOUS_STREAM_STATUS = 12, 13, 14
START_INTERRUPT_RECEIVING, STOP_INTERRUPT_RECEIVING, INTERRUPT_RECEIVING_STATUS = 15, 16, 17
CANCEL_DATA_PACKET = 21
CONTROL_PACKET, BULK_PACKET, ISOCHRONOUS_PACKET = 100, 101, 102
CAPABILITY_CONNECT_DEVICE_VERSION, CAPABILITY_ENDPOINT_INFO_MAX_PACKET_SIZE = 1, 4
CAPABILITY_64_BIT_IDENTIFIERS, CAPABILITY_32_BIT_BULK_LENGTH = 5, 6
STATUS_SUCCESS, STATUS_CANCELLED, STATUS_STALL = 0, 1, 4
SPEED_FULL, SPEED_HIGH = 1, 2
TYPE_CONTROL, TYPE_ISOCHRONOUS, TYPE_BULK, TYPE_INVALID = 0, 1, 2, 255
ENDPOINT_IN = 0x80

# USB 2.0 chapter 9.
REQUEST_GET_STATUS, REQUEST_CLEAR_FEATURE, REQUEST_SET_FEATURE, REQUEST_GET_DESCRIPTOR = 0, 1, 3, 6
DESCRIPTOR_DEVICE, DESCRIPTOR_CONFIGURATION, DESCRIPTOR_STRING, DESCRIPTOR_QUALIFIER = 1, 2, 3, 6
TYPE_MASK, TYPE_CLASS = 0x60, 0x20
RECIPIENT_MASK, RECIPIENT_INTERFACE, RECIPIENT_ENDPOINT = 0x1F, 1, 2
LANGUAGE_ENGLISH = 0x0409
MICROFRAMES_PER_SECOND, FRAMES_PER_SECOND = 8000, 1000
POLL_SECONDS = 0.002


def little(fmt, *values):
    return struct.pack("<" + fmt, *values)


def descriptor(kind, body):
    return bytes([len(body) + 2, kind]) + body


def class_specific(kind, subtype, body):
    return bytes([len(body) + 3, kind, subtype]) + body


def string_descriptor(text):
    return descriptor(DESCRIPTOR_STRING, text.encode("utf-16-le"))


def device_descriptor(device_class, vendor, product, version_bcd):
    subclass, protocol = (2, 1) if device_class == 0xEF else (0, 0)
    return descriptor(DESCRIPTOR_DEVICE, little("HBBBBHHHBBBB", 0x0200, device_class, subclass, protocol, 64,
                                                vendor, product, version_bcd, 1, 2, 3, 1))


def configuration(interfaces_count, body):
    total = 9 + len(body)
    return descriptor(DESCRIPTOR_CONFIGURATION, little("HBBBBB", total, interfaces_count, 1, 0, 0x80, 50)) + body


def interface(number, alternate, endpoints, interface_class, subclass, protocol=0):
    return descriptor(4, bytes([number, alternate, endpoints, interface_class, subclass, protocol, 0]))


def endpoint(address, attributes, max_packet_size, interval):
    return descriptor(5, little("BBHB", address, attributes, max_packet_size, interval))


def association(first, count, function_class, subclass, protocol):
    return descriptor(0x0B, bytes([first, count, function_class, subclass, protocol, 0]))


class Personality:
    """One synthetic device: descriptors, class requests and endpoint data."""
    speed = SPEED_HIGH

    def __init__(self, report):
        self.report = report
        self.alternate = {}

    def endpoints(self):
        """{endpoint address: (type, interval, interface, max packet size)} of the selected alternate settings."""
        return {}

    def class_request(self, request_type, request, value, index, data, length):
        return None

    def isochronous_out(self, address, data):
        pass

    def isochronous_in(self, address):
        return None

    def bulk_in(self, address, length):
        return None

    def finish(self):
        pass


# ── USB Audio Class ─────────────────────────────────────────────────────────

AUDIO_CURRENT, AUDIO_RANGE = 0x01, 0x02                 # UAC2 requests
UAC1_SET_CURRENT, UAC1_GET_CURRENT, UAC1_GET_MINIMUM, UAC1_GET_MAXIMUM, UAC1_GET_RESOLUTION = 0x01, 0x81, 0x82, 0x83, 0x84
MUTE_CONTROL, VOLUME_CONTROL, SAMPLING_FREQUENCY_CONTROL = 1, 2, 1
CS_INTERFACE, CS_ENDPOINT = 0x24, 0x25


class Ramp:
    """Checks a sample stream that counts up by one per frame, as the guest test plays it."""

    def __init__(self):
        self.last = None
        self.steps = 0
        self.breaks = 0

    def feed(self, value):
        if self.last is not None:
            if value == ((self.last + 1) & 0x7FFF):
                self.steps += 1
            elif value != 0 and self.last != 0:
                self.breaks += 1
        self.last = value


class AudioSink:
    """An OUT stream: counts frames per packet and checks the guest's ramp in the first channel."""

    def __init__(self, name, sample_bytes, channels):
        self.name, self.sample_bytes, self.channels = name, sample_bytes, channels
        self.packets = 0
        self.frames = 0
        self.ramp = Ramp()

    def feed(self, data):
        frame_bytes = self.sample_bytes * self.channels
        if len(data) % frame_bytes:
            self.report(f"USB-REDIRECT-{self.name}-FAIL packet of {len(data)} bytes is not whole frames")
        self.packets += 1
        self.frames += len(data) // frame_bytes
        for offset in range(0, len(data) - frame_bytes + 1, frame_bytes):
            sample = int.from_bytes(data[offset + self.sample_bytes - 2:offset + self.sample_bytes], "little")
            self.ramp.feed(sample & 0x7FFF)


class Uac2Headset(Personality):
    """High-speed UAC2 headset: clock source with three rates, async playback with a feedback endpoint, capture."""
    PLAYBACK, FEEDBACK, CAPTURE = 0x01, 0x81, 0x82
    CLOCK, PLAYBACK_FEATURE, CAPTURE_FEATURE = 10, 2, 5
    RATES = (44100, 48000, 96000)
    FEEDBACK_RATIO = 1.001          # the device's crystal runs 0.1% fast; the host must follow the feedback endpoint
    INTERVAL = 4                     # 2^(4-1) microframes: one packet per millisecond
    CHECKED_PACKETS = 1000

    def __init__(self, report):
        super().__init__(report)
        self.rate = 48000
        self.volume = {self.PLAYBACK_FEATURE: -0x0A00, self.CAPTURE_FEATURE: 0}
        self.mute = {self.PLAYBACK_FEATURE: 0, self.CAPTURE_FEATURE: 0}
        self.sinks = []
        self.capture_sample = 0
        self.capture_remainder = 0.0
        self.rates_set = set()

    def descriptors(self):
        clock = class_specific(CS_INTERFACE, 0x0A, bytes([self.CLOCK, 0x03, 0x07, 0, 0]))
        playback = (class_specific(CS_INTERFACE, 0x02, little("BHBBBIBHB", 1, 0x0101, 0, self.CLOCK, 2, 3, 0, 0, 0))
                    + class_specific(CS_INTERFACE, 0x06, bytes([self.PLAYBACK_FEATURE, 1]) + little("III", 0x0F, 0, 0) + b"\0")
                    + class_specific(CS_INTERFACE, 0x03, little("BHBBBHB", 3, 0x0302, 0, self.PLAYBACK_FEATURE, self.CLOCK, 0, 0)))
        capture = (class_specific(CS_INTERFACE, 0x02, little("BHBBBIBHB", 4, 0x0201, 0, self.CLOCK, 1, 4, 0, 0, 0))
                   + class_specific(CS_INTERFACE, 0x06, bytes([self.CAPTURE_FEATURE, 4]) + little("II", 0x0F, 0) + b"\0")
                   + class_specific(CS_INTERFACE, 0x03, little("BHBBBHB", 6, 0x0101, 0, self.CAPTURE_FEATURE, self.CLOCK, 0, 0)))
        units = clock + playback + capture
        header = class_specific(CS_INTERFACE, 0x01, little("HBHB", 0x0200, 0x04, 9 + len(units), 0))
        body = association(0, 3, 1, 0, 0x20) + interface(0, 0, 0, 1, 1, 0x20) + header + units
        body += self.streaming(1, self.PLAYBACK, 1, 2, ((2, 16), (3, 24)), feedback=True)
        body += self.streaming(2, self.CAPTURE, 6, 1, ((2, 16),), feedback=False)
        return configuration(3, body)

    def streaming(self, number, address, terminal, channels, formats, feedback):
        body = interface(number, 0, 0, 1, 2, 0x20)
        for alternate, (subslot, bits) in enumerate(formats, start=1):
            packet = (max(self.RATES) // FRAMES_PER_SECOND + 1) * subslot * channels
            body += interface(number, alternate, 2 if feedback else 1, 1, 2, 0x20)
            body += class_specific(CS_INTERFACE, 0x01, little("BBBIBIB", terminal, 0, 1, 1, channels, (1 << channels) - 1, 0))
            body += class_specific(CS_INTERFACE, 0x02, bytes([1, subslot, bits]))
            body += endpoint(address, 0x05, packet, self.INTERVAL) + descriptor(CS_ENDPOINT, bytes([1, 0, 0, 0, 0, 0]))
            if feedback:
                body += endpoint(self.FEEDBACK, 0x11, 4, self.INTERVAL)
        return body

    def endpoints(self):
        found = {}
        playback = self.alternate.get(1, 0)
        if playback:
            subslot = (2, 3)[playback - 1]
            found[self.PLAYBACK] = (TYPE_ISOCHRONOUS, self.INTERVAL, 1, 97 * subslot * 2)
            found[self.FEEDBACK] = (TYPE_ISOCHRONOUS, self.INTERVAL, 1, 4)
        if self.alternate.get(2, 0):
            found[self.CAPTURE] = (TYPE_ISOCHRONOUS, self.INTERVAL, 2, 97 * 2)
        return found

    def alternate_selected(self, number, alternate):
        if number == 1 and alternate:
            sink = AudioSink(f"UAC2-PLAYBACK-{(16, 24)[alternate - 1]}BIT", (2, 3)[alternate - 1], 2)
            sink.report = self.report
            self.sinks.append(sink)

    def class_request(self, request_type, request, value, index, data, length):
        selector, entity = value >> 8, index >> 8
        if entity == self.CLOCK and selector == SAMPLING_FREQUENCY_CONTROL:
            if request == AUDIO_RANGE:
                return little("H", len(self.RATES)) + b"".join(little("III", rate, rate, 0) for rate in self.RATES)
            if request == AUDIO_CURRENT and request_type & ENDPOINT_IN:
                return little("I", self.rate)
            if request == AUDIO_CURRENT and len(data) == 4:
                rate = struct.unpack("<I", data)[0]
                if rate not in self.RATES:
                    return None
                self.rate = rate
                self.rates_set.add(rate)
                return b""
            return None
        if entity == self.CLOCK and selector == 2 and request == AUDIO_CURRENT:
            return b"\x01"                                       # clock valid
        if entity not in self.volume or value & 0xFF:
            return None
        if selector == MUTE_CONTROL and request == AUDIO_CURRENT:
            if request_type & ENDPOINT_IN:
                return bytes([self.mute[entity]])
            self.mute[entity] = data[0] & 1
            return b""
        if selector == VOLUME_CONTROL and request == AUDIO_RANGE:
            return little("Hhhh", 1, -0x3C00, 0, 0x0080)          # -60 dB .. 0 dB in 0.5 dB steps
        if selector == VOLUME_CONTROL and request == AUDIO_CURRENT:
            if request_type & ENDPOINT_IN:
                return little("h", self.volume[entity])
            self.volume[entity] = struct.unpack("<h", data)[0]
            self.report(f"USB-REDIRECT-UAC2-VOLUME unit {entity} set to {self.volume[entity] / 256:.1f} dB")
            return b""
        return None

    def isochronous_out(self, address, data):
        if self.sinks:
            if not self.sinks[-1].packets:
                self.sinks[-1].rate = self.rate              # the host may set the clock before or after the alternate setting
            self.sinks[-1].feed(data)

    def isochronous_in(self, address):
        if address == self.FEEDBACK:
            frames_per_microframe = self.rate * self.FEEDBACK_RATIO / MICROFRAMES_PER_SECOND
            return little("I", int(frames_per_microframe * 65536))
        self.capture_remainder += self.rate / FRAMES_PER_SECOND
        frames = int(self.capture_remainder)
        self.capture_remainder -= frames
        samples = []
        for _ in range(frames):
            samples.append(self.capture_sample & 0x7FFF)
            self.capture_sample += 1
        return struct.pack(f"<{frames}h", *samples)

    def finish(self):
        for sink in self.sinks:
            if sink.packets < self.CHECKED_PACKETS:
                continue                                    # a short run (the unplug test) is dominated by the first packets before any feedback
            average = sink.frames / sink.packets
            expected = sink.rate * self.FEEDBACK_RATIO / FRAMES_PER_SECOND
            verdict = "OK" if abs(average - expected) < 0.02 and sink.ramp.steps > 1000 and sink.ramp.breaks == 0 else "FAIL"
            self.report(f"USB-REDIRECT-{sink.name}-{verdict} {sink.packets} packets at {sink.rate} Hz, {average:.3f} frames per "
                        f"packet (feedback asks {expected:.3f}), ramp {sink.ramp.steps} steps {sink.ramp.breaks} breaks")
        self.report(f"USB-REDIRECT-UAC2-RATES {' '.join(str(rate) for rate in sorted(self.rates_set))}")


class Uac1Microphone(Personality):
    """Full-speed UAC1 USB microphone: mono 16-bit at 16 or 48 kHz chosen by the endpoint's sampling frequency control."""
    speed = SPEED_FULL
    CAPTURE, FEATURE = 0x81, 2

    def __init__(self, report):
        super().__init__(report)
        self.rate = 48000
        self.volume = 0
        self.sample = 0
        self.remainder = 0.0
        self.rates_set = []

    def descriptors(self):
        units = (class_specific(CS_INTERFACE, 0x02, little("BHBBHBB", 1, 0x0201, 0, 1, 0, 0, 0))
                 + class_specific(CS_INTERFACE, 0x06, bytes([self.FEATURE, 1, 1, 0x03, 0, 0]))
                 + class_specific(CS_INTERFACE, 0x03, little("BHBBB", 3, 0x0101, 0, self.FEATURE, 0)))
        header = class_specific(CS_INTERFACE, 0x01, little("HHBB", 0x0100, 9 + len(units), 1, 1))
        body = interface(0, 0, 0, 1, 1) + header + units + interface(1, 0, 0, 1, 2) + interface(1, 1, 1, 1, 2)
        body += class_specific(CS_INTERFACE, 0x01, little("BBH", 3, 1, 0x0001))
        body += class_specific(CS_INTERFACE, 0x02, bytes([1, 1, 2, 16, 2]) + (16000).to_bytes(3, "little") + (48000).to_bytes(3, "little"))
        body += descriptor(5, little("BBHBBB", self.CAPTURE, 0x05, 98, 1, 0, 0)) + descriptor(CS_ENDPOINT, bytes([1, 0x01, 0, 0, 0]))
        return configuration(2, body)

    def endpoints(self):
        return {self.CAPTURE: (TYPE_ISOCHRONOUS, 1, 1, 98)} if self.alternate.get(1, 0) else {}

    def class_request(self, request_type, request, value, index, data, length):
        if request_type & RECIPIENT_MASK == RECIPIENT_ENDPOINT and value >> 8 == SAMPLING_FREQUENCY_CONTROL:
            if request == UAC1_SET_CURRENT and len(data) == 3:
                self.rate = int.from_bytes(data, "little")
                self.rates_set.append(self.rate)
                return b""
            return self.rate.to_bytes(3, "little") if request == UAC1_GET_CURRENT else None
        if index >> 8 != self.FEATURE or value & 0xFF:
            return None
        if value >> 8 == MUTE_CONTROL and request in (UAC1_GET_CURRENT, UAC1_SET_CURRENT):
            return b"\x00" if request == UAC1_GET_CURRENT else b""
        if value >> 8 != VOLUME_CONTROL:
            return None
        answers = {UAC1_GET_MINIMUM: -0x1800, UAC1_GET_MAXIMUM: 0x0600, UAC1_GET_RESOLUTION: 0x0100, UAC1_GET_CURRENT: self.volume}
        if request == UAC1_SET_CURRENT:
            self.volume = struct.unpack("<h", data)[0]
            self.report(f"USB-REDIRECT-UAC1-VOLUME set to {self.volume / 256:.1f} dB")
            return b""
        return little("h", answers[request]) if request in answers else None

    def isochronous_in(self, address):
        self.remainder += self.rate / FRAMES_PER_SECOND
        frames = int(self.remainder)
        self.remainder -= frames
        samples = [(self.sample + offset) & 0x7FFF for offset in range(frames)]
        self.sample += frames
        return struct.pack(f"<{frames}h", *samples)

    def finish(self):
        self.report(f"USB-REDIRECT-UAC1-RATES {' '.join(str(rate) for rate in self.rates_set)}")


# ── USB Video Class ─────────────────────────────────────────────────────────

UVC_SET_CURRENT, UVC_GET_CURRENT, UVC_GET_MINIMUM, UVC_GET_MAXIMUM = 0x01, 0x81, 0x82, 0x83
UVC_GET_RESOLUTION, UVC_GET_LENGTH, UVC_GET_INFO, UVC_GET_DEFAULT = 0x84, 0x85, 0x86, 0x87
VS_PROBE, VS_COMMIT = 1, 2
PROBE_LENGTH = 34                                        # UVC 1.1 video probe and commit control
HEADER_FRAME_IDENTIFIER, HEADER_END_OF_FRAME, HEADER_TIME, HEADER_CLOCK = 0x01, 0x02, 0x04, 0x08
HEADER_LENGTH = 12
YUY2_GUID = bytes.fromhex("5955593200001000800000aa00389b71")
FRAME_SIZES = ((160, 120), (320, 240))
INTERVALS = (333333, 666666)                             # 30 and 15 frames per second, 100 ns units
# processing unit controls: (bmControls bit, selector, minimum, maximum, resolution, default)
BULK_PAYLOAD = 16384                                     # bytes per bulk payload: a frame spans several
ISOCHRONOUS_PAYLOADS = (512, 3072)                       # per microframe: alternate 1, and 3 (high bandwidth)
PROCESSING_CONTROLS = ((0, 2, -64, 64, 1, 0), (1, 3, 0, 95, 1, 32), (3, 7, 0, 100, 1, 64), (9, 4, 0, 255, 1, 0))


@functools.lru_cache(maxsize=None)
def base_frame(width, height):
    """YUYV test frame 0: byte x of row y is (x + y) mod 256; frame n adds n to every byte (checked by tools/test/hardware/usb/v4l2_test.c)."""
    return b"".join(bytes((x + y) & 0xFF for x in range(width * 2)) for y in range(height))


class UvcCamera(Personality):
    """High-speed UVC 1.1 camera: YUYV and MJPEG, two frame sizes, isochronous (three bandwidths) or bulk."""
    STREAM = 0x81
    PROCESSING_UNIT = 2

    def __init__(self, report, bulk, invalid=False):
        super().__init__(report)
        self.bulk, self.invalid = bulk, invalid
        self.probe = self.default_probe()
        self.committed = None
        self.controls = {selector: default for _, selector, _, _, _, default in PROCESSING_CONTROLS}
        self.frame_number = 0
        self.frame = b""
        self.frame_offset = 0
        self.frame_due = 0.0
        self.identifier = 0
        self.frames_sent = 0
        self.formats_streamed = set()
        self.bulk_pending = b""                          # the rest of a bulk payload; None: a zero-length transfer ends it
        self.bulk_payload_length = 0
        self.name = "INVALID" if invalid else ("BULK" if bulk else "ISOCHRONOUS")
        self.product = f"UvcCamera {self.name.capitalize()}"

    def packet_sizes(self):
        return (512, 1024, 1024 | (2 << 11))

    def descriptors(self):
        units = (class_specific(CS_INTERFACE, 0x02, little("BHBBHHHB", 1, 0x0201, 0, 0, 0, 0, 0, 3) + b"\x00\x00\x00")
                 + class_specific(CS_INTERFACE, 0x05, little("BBHB", self.PROCESSING_UNIT, 1, 0, 2)
                                  + little("H", sum(1 << bit for bit, *_ in PROCESSING_CONTROLS)) + b"\x00\x00")
                 + class_specific(CS_INTERFACE, 0x03, little("BHBBB", 3, 0x0101, 0, self.PROCESSING_UNIT, 0)))
        header = class_specific(CS_INTERFACE, 0x01, little("HHIBB", 0x0110, 13 + len(units), 48000000, 1, 1))
        body = association(0, 2, 0x0E, 0x03, 0) + interface(0, 0, 0, 0x0E, 1) + header + units
        formats = self.format_descriptors()
        input_header = class_specific(CS_INTERFACE, 0x01, little("BHBBBBBBB", 2, 13 + 2 + len(formats), self.STREAM, 0, 3, 0, 0, 0, 1)
                                      + b"\x00\x00")
        body += interface(1, 0, 1 if self.bulk else 0, 0x0E, 2) + input_header + formats
        if self.bulk:
            body += endpoint(self.STREAM, 0x02, 512, 0)
        else:
            for alternate, size in enumerate(self.packet_sizes(), start=1):
                body += interface(1, alternate, 1, 0x0E, 2) + endpoint(self.STREAM, 0x05, size, 1)
        return configuration(2, body)

    def frame_descriptors(self, subtype):
        frames = b""
        for index, (width, height) in enumerate(FRAME_SIZES, start=1):
            if self.invalid and index == 2:
                width = 0                                      # rejected by the driver: a frame without a size
            size = width * height * 2
            frames += class_specific(CS_INTERFACE, subtype, little("BBHHIIIIB", index, 0, width, height, size * 8 * 15, size * 8 * 30,
                                                                     size, INTERVALS[0], len(INTERVALS)) + little("II", *INTERVALS))
        return frames

    def format_descriptors(self):
        uncompressed = class_specific(CS_INTERFACE, 0x04, bytes([1, 2]) + YUY2_GUID + bytes([16, 1, 0, 0, 0, 0]))
        mjpeg = class_specific(CS_INTERFACE, 0x06, bytes([2, 2, 1, 1, 0, 0, 0, 0]))
        color = class_specific(CS_INTERFACE, 0x0D, bytes([1, 1, 4]))
        return uncompressed + self.frame_descriptors(0x05) + mjpeg + self.frame_descriptors(0x07) + color

    def default_probe(self):
        return {"format": 1, "frame": 1, "interval": INTERVALS[0]}

    def probe_bytes(self, probe):
        width, height = FRAME_SIZES[probe["frame"] - 1]
        frame_size = width * height * 2
        payload = BULK_PAYLOAD if self.bulk else ISOCHRONOUS_PAYLOADS[probe["frame"] - 1]
        return little("HBBIHHHHHIIIBBBB", 1, probe["format"], probe["frame"], probe["interval"], 0, 0, 0, 0, 0,
                      frame_size, payload, 48000000, 0x03, 1, 1, 1)

    def endpoints(self):
        if self.bulk:
            return {self.STREAM: (TYPE_BULK, 0, 1, 512)}
        alternate = self.alternate.get(1, 0)
        if not alternate:
            return {}
        return {self.STREAM: (TYPE_ISOCHRONOUS, 1, 1, self.packet_sizes()[alternate - 1] & 0x7FF)}

    def control_value(self, request, selector):
        for _, wanted, minimum, maximum, resolution, default in PROCESSING_CONTROLS:
            if wanted == selector:
                answers = {UVC_GET_MINIMUM: minimum, UVC_GET_MAXIMUM: maximum, UVC_GET_RESOLUTION: resolution,
                           UVC_GET_DEFAULT: default, UVC_GET_CURRENT: self.controls[selector]}
                return answers.get(request)
        return None

    def class_request(self, request_type, request, value, index, data, length):
        selector, entity, number = value >> 8, index >> 8, index & 0xFF
        if number == 1 and selector in (VS_PROBE, VS_COMMIT):
            return self.streaming_request(request, selector, data)
        if entity != self.PROCESSING_UNIT:
            return None
        if request == UVC_GET_INFO:
            return b"\x03"
        if request == UVC_SET_CURRENT:
            self.controls[selector] = struct.unpack("<h", data[:2])[0] if len(data) >= 2 else data[0]
            self.report(f"USB-REDIRECT-UVC-{self.name}-CONTROL selector {selector} set to {self.controls[selector]}")
            return b""
        answer = self.control_value(request, selector)
        if answer is None:
            return None
        return little("h", answer)[:length]

    def streaming_request(self, request, selector, data):
        if request == UVC_GET_INFO:
            return b"\x03"
        if request == UVC_GET_LENGTH:
            return little("H", PROBE_LENGTH)
        if request == UVC_SET_CURRENT:
            format_index, frame_index, interval = struct.unpack_from("<BBI", data, 2)
            if not 1 <= format_index <= 2 or not 1 <= frame_index <= len(FRAME_SIZES):
                return None
            self.probe = {"format": format_index, "frame": frame_index,
                          "interval": interval if interval in INTERVALS else INTERVALS[0]}
            if selector == VS_COMMIT:
                self.committed = dict(self.probe)
                self.frame_due = time.monotonic()
                self.report(f"USB-REDIRECT-UVC-{self.name}-COMMIT format {format_index} frame {frame_index} interval {interval}")
            return b""
        if request in (UVC_GET_CURRENT, UVC_GET_MINIMUM, UVC_GET_MAXIMUM, UVC_GET_DEFAULT):
            probe = self.probe if request == UVC_GET_CURRENT else self.default_probe()
            return self.probe_bytes(probe)
        return None

    def next_frame(self):
        format_index = self.committed["format"]
        width, height = FRAME_SIZES[self.committed["frame"] - 1]
        if format_index == 1:
            shift = self.frame_number & 0xFF
            self.frame = base_frame(width, height).translate(bytes((value + shift) & 0xFF for value in range(256)))
        else:
            body = little("I", self.frame_number) * (64 + self.frame_number % 32)
            self.frame = b"\xff\xd8" + body + b"\xff\xd9"
        self.frame_offset = 0
        self.frame_number += 1
        self.formats_streamed.add(format_index)

    def payload(self, capacity):
        """The next payload: a 12-byte header and as much of the current frame as fits, or a header alone between frames."""
        now = time.monotonic()
        if self.frame_offset >= len(self.frame):
            if self.committed is None or now < self.frame_due:
                return None
            self.frame_due = max(self.frame_due + self.committed["interval"] / 1e7, now - 0.1)
            self.next_frame()
            self.identifier ^= HEADER_FRAME_IDENTIFIER
        chunk = self.frame[self.frame_offset:self.frame_offset + capacity - HEADER_LENGTH]
        self.frame_offset += len(chunk)
        flags = self.identifier | HEADER_TIME | HEADER_CLOCK
        if self.frame_offset >= len(self.frame):
            flags |= HEADER_END_OF_FRAME
            self.frames_sent += 1
        microseconds = int(now * 1e6) & 0xFFFFFFFF
        return bytes([HEADER_LENGTH, flags | 0x80]) + little("IIH", microseconds, microseconds, 0) + chunk

    def isochronous_in(self, address):
        alternate = self.alternate.get(1, 0)
        size = self.packet_sizes()[alternate - 1]
        capacity = (size & 0x7FF) * (((size >> 11) & 3) + 1)
        payload = self.payload(capacity)
        if payload is None:
            identifier = self.identifier | HEADER_TIME | HEADER_CLOCK | 0x80
            return bytes([HEADER_LENGTH, identifier]) + bytes(10)
        return payload

    def bulk_in(self, address, length):
        """Like a real camera, one payload spans transfers until a short one (a zero-length one if need be) or BULK_PAYLOAD bytes."""
        if self.bulk_pending is None:
            self.bulk_pending = b""
            return b""
        if not self.bulk_pending:
            self.bulk_pending = self.payload(BULK_PAYLOAD) or b""
            self.bulk_payload_length = len(self.bulk_pending)
        if not self.bulk_pending:
            return None
        data, self.bulk_pending = self.bulk_pending[:length], self.bulk_pending[length:]
        if not self.bulk_pending and len(data) == length and self.bulk_payload_length < BULK_PAYLOAD:
            self.bulk_pending = None
        return data

    def finish(self):
        formats = " ".join({1: "YUYV", 2: "MJPEG"}[index] for index in sorted(self.formats_streamed))
        self.report(f"USB-REDIRECT-UVC-{self.name}-FRAMES {self.frames_sent} frames sent ({formats})")


# ── usbredir transport ──────────────────────────────────────────────────────

def endpoint_index(address):
    return ((address & 0x80) >> 3) | (address & 0x0F)


def index_address(index):
    return ((index & 0x10) << 3) | (index & 0x0F)


class Redirector:
    """The usbredir "host" side for one personality on one QEMU connection."""

    def __init__(self, connection, personality, device_class, vendor, product):
        self.connection = connection
        self.personality = personality
        self.device = device_descriptor(device_class, vendor, product, 0x0100)
        self.configuration = personality.descriptors()
        self.strings = {1: "OcarinaOs tests", 2: getattr(personality, "product", type(personality).__name__), 3: "0001"}
        self.wide_identifiers = False
        self.buffer = b""
        self.streams = {}                 # isochronous IN endpoints QEMU started: address -> next due time
        self.bulk_requests = []           # (identifier, endpoint, length) waiting for data
        self.configured = 0

    def send(self, kind, identifier, header=b"", data=b""):
        id_format = "Q" if self.wide_identifiers else "I"
        self.connection.sendall(little("II" + id_format, kind, len(header) + len(data), identifier) + header + data)

    def hello(self):
        capabilities = ((1 << CAPABILITY_CONNECT_DEVICE_VERSION) | (1 << CAPABILITY_ENDPOINT_INFO_MAX_PACKET_SIZE)
                        | (1 << CAPABILITY_64_BIT_IDENTIFIERS) | (1 << CAPABILITY_32_BIT_BULK_LENGTH))
        self.send(HELLO, 0, b"ocarina-usb-redirect-device".ljust(64, b"\0") + little("I", capabilities))

    def send_interface_and_endpoint_info(self):
        numbers, classes = [], {}
        offset = 0
        while offset < len(self.configuration):
            length, kind = self.configuration[offset], self.configuration[offset + 1]
            if kind == 4 and self.configuration[offset + 3] == 0:
                number = self.configuration[offset + 2]
                numbers.append(number)
                classes[number] = self.configuration[offset + 5:offset + 8]
            offset += length
        fields = [bytearray(32) for _ in range(4)]
        for slot, number in enumerate(numbers):
            fields[0][slot] = number
            fields[1][slot], fields[2][slot], fields[3][slot] = classes[number]
        self.send(INTERFACE_INFO, 0, little("I", len(numbers)) + b"".join(bytes(field) for field in fields))
        types, intervals, interfaces, sizes = [TYPE_INVALID] * 32, [0] * 32, [0] * 32, [0] * 32
        types[0] = types[16] = TYPE_CONTROL
        sizes[0] = sizes[16] = 64
        for address, (kind, interval, number, size) in self.personality.endpoints().items():
            slot = endpoint_index(address)
            types[slot], intervals[slot], interfaces[slot], sizes[slot] = kind, interval, number, size
        self.send(ENDPOINT_INFO, 0, bytes(types) + bytes(intervals) + bytes(interfaces) + struct.pack("<32H", *sizes))

    def connect(self):
        header = self.read_message()
        if header is None or header[0] != HELLO:
            raise ConnectionError("QEMU sent no hello")
        self.hello()
        self.wide_identifiers = True
        self.send_interface_and_endpoint_info()
        speed = self.personality.speed
        self.send(DEVICE_CONNECT, 0, little("BBBBHHH", speed, self.device[4], self.device[5], self.device[6],
                                             *struct.unpack_from("<HHH", self.device, 8)))

    def read_message(self):
        header_length = 16 if self.wide_identifiers else 12
        while len(self.buffer) < header_length or len(self.buffer) < header_length + struct.unpack_from("<I", self.buffer, 4)[0]:
            chunk = self.connection.recv(65536)
            if not chunk:
                return None
            self.buffer += chunk
        kind, length = struct.unpack_from("<II", self.buffer)
        identifier = struct.unpack_from("<Q" if self.wide_identifiers else "<I", self.buffer, 8)[0]
        body = self.buffer[header_length:header_length + length]
        self.buffer = self.buffer[header_length + length:]
        return kind, identifier, body

    def pending(self):
        header_length = 16
        return len(self.buffer) >= header_length and len(self.buffer) >= header_length + struct.unpack_from("<I", self.buffer, 4)[0]

    def standard_request(self, request_type, request, value, index, length):
        kind, number = value >> 8, value & 0xFF
        if request == REQUEST_GET_STATUS:
            return b"\0\0"
        if request in (REQUEST_CLEAR_FEATURE, REQUEST_SET_FEATURE):
            return b""
        if request != REQUEST_GET_DESCRIPTOR:
            return None
        if kind == DESCRIPTOR_DEVICE:
            return self.device
        if kind == DESCRIPTOR_CONFIGURATION:
            return self.configuration
        if kind == DESCRIPTOR_STRING:
            return string_descriptor(self.strings[number]) if number in self.strings else descriptor(DESCRIPTOR_STRING, little("H", LANGUAGE_ENGLISH))
        return None

    def control(self, identifier, body):
        address, request, request_type, _, value, index, length = struct.unpack_from("<BBBBHHH", body)
        data = body[10:]
        if request_type & TYPE_MASK == TYPE_CLASS:
            answer = self.personality.class_request(request_type, request, value, index, data, length)
        else:
            answer = self.standard_request(request_type, request, value, index, length)
        status = STATUS_STALL if answer is None else STATUS_SUCCESS
        answer = (answer or b"")[:length] if request_type & ENDPOINT_IN else b""
        transferred = len(answer) if request_type & ENDPOINT_IN else (length if status == STATUS_SUCCESS else 0)
        self.send(CONTROL_PACKET, identifier, little("BBBBHHH", address, request, request_type, status, value, index, transferred), answer)

    def alternate(self, identifier, body):
        number, alternate = body[0], body[1]
        self.personality.alternate[number] = alternate
        if hasattr(self.personality, "alternate_selected"):
            self.personality.alternate_selected(number, alternate)
        for address in [address for address in self.streams if self.personality.endpoints().get(address) is None]:
            del self.streams[address]
        self.send_interface_and_endpoint_info()
        self.send(ALTERNATE_SETTING_STATUS, identifier, bytes([STATUS_SUCCESS, number, alternate]))

    def bulk(self, identifier, body):
        address, _, length, _, length_high = struct.unpack_from("<BBHIH", body)
        if address & ENDPOINT_IN:
            self.bulk_requests.append((identifier, address, length | length_high << 16))
        else:
            self.send(BULK_PACKET, identifier, little("BBHIH", address, STATUS_SUCCESS, len(body) - 10, 0, 0))

    def cancel(self, identifier):
        for request in list(self.bulk_requests):
            if request[0] == identifier:
                self.bulk_requests.remove(request)
                self.send(BULK_PACKET, identifier, little("BBHIH", request[1], STATUS_CANCELLED, 0, 0, 0))

    def handle(self, kind, identifier, body):
        if kind == CONTROL_PACKET:
            self.control(identifier, body)
        elif kind == SET_CONFIGURATION:
            self.configured = body[0]
            self.personality.alternate.clear()
            self.send_interface_and_endpoint_info()
            self.send(CONFIGURATION_STATUS, identifier, bytes([STATUS_SUCCESS, self.configured]))
        elif kind == GET_CONFIGURATION:
            self.send(CONFIGURATION_STATUS, identifier, bytes([STATUS_SUCCESS, self.configured]))
        elif kind == SET_ALTERNATE_SETTING:
            self.alternate(identifier, body)
        elif kind == GET_ALTERNATE_SETTING:
            self.send(ALTERNATE_SETTING_STATUS, identifier, bytes([STATUS_SUCCESS, body[0], self.personality.alternate.get(body[0], 0)]))
        elif kind == START_ISOCHRONOUS_STREAM:
            if body[0] & ENDPOINT_IN:
                self.streams[body[0]] = time.monotonic()
            self.send(ISOCHRONOUS_STREAM_STATUS, 0, bytes([STATUS_SUCCESS, body[0]]))
        elif kind == STOP_ISOCHRONOUS_STREAM:
            self.streams.pop(body[0], None)
        elif kind == ISOCHRONOUS_PACKET:
            self.personality.isochronous_out(body[0], body[4:])
        elif kind == BULK_PACKET:
            self.bulk(identifier, body)
        elif kind == CANCEL_DATA_PACKET:
            self.cancel(identifier)
        elif kind == RESET:
            self.personality.alternate.clear()

    def packets_per_second(self, address):
        interval = self.personality.endpoints().get(address, (0, 1))[1]
        per_second = MICROFRAMES_PER_SECOND if self.personality.speed == SPEED_HIGH else FRAMES_PER_SECOND
        return per_second / (1 << (interval - 1))

    def produce(self):
        """Isochronous IN packets that are due by now, and waiting bulk requests that have data."""
        now = time.monotonic()
        output = []
        for address, due in list(self.streams.items()):
            period = 1 / self.packets_per_second(address)
            due = max(due, now - 0.05)                    # after a stall, catch up at most 50 ms
            while due <= now:
                data = self.personality.isochronous_in(address)
                output.append((ISOCHRONOUS_PACKET, little("BBH", address, STATUS_SUCCESS, len(data)), data))
                due += period
            self.streams[address] = due
        for request in list(self.bulk_requests):
            identifier, address, length = request
            data = self.personality.bulk_in(address, length)
            if data is None:
                break
            self.bulk_requests.remove(request)
            header = little("BBHIH", address, STATUS_SUCCESS, len(data) & 0xFFFF, 0, len(data) >> 16)
            self.send(BULK_PACKET, identifier, header, data)
        if output:
            id_format = "<IIQ"
            self.connection.sendall(b"".join(struct.pack(id_format, kind, len(header) + len(data), 0) + header + data
                                             for kind, header, data in output))

    def run(self):
        self.connect()
        while True:
            readable, _, _ = select.select([self.connection], [], [], POLL_SECONDS)
            if readable:
                chunk = self.connection.recv(1 << 20)
                if not chunk:
                    return
                self.buffer += chunk
                while self.pending():
                    self.handle(*self.read_message())
            self.produce()


PERSONALITIES = {
    "uac2-headset": (lambda report: Uac2Headset(report), 0xEF, 0x1209, 0x0001),
    "uac1-microphone": (lambda report: Uac1Microphone(report), 0x00, 0x1209, 0x0002),
    "uvc-camera-isochronous": (lambda report: UvcCamera(report, bulk=False), 0xEF, 0x1209, 0x0003),
    "uvc-camera-bulk": (lambda report: UvcCamera(report, bulk=True), 0xEF, 0x1209, 0x0004),
    "uvc-camera-invalid": (lambda report: UvcCamera(report, bulk=False, invalid=True), 0xEF, 0x1209, 0x0005),
}


def main():
    socket_path, name, report_path = sys.argv[1:4]
    report_file = open(report_path, "a", buffering=1)
    report = lambda line: report_file.write(line + "\n")
    create, device_class, vendor, product = PERSONALITIES[name]
    personality = create(report)
    if os.path.exists(socket_path):
        os.unlink(socket_path)
    server = socket.socket(socket.AF_UNIX)
    server.bind(socket_path)
    server.listen(1)
    connection, _ = server.accept()
    redirector = Redirector(connection, personality, device_class, vendor, product)
    try:
        redirector.run()
    except (ConnectionError, OSError) as error:
        report(f"USB-REDIRECT-CONNECTION closed: {error}")
    finally:
        personality.finish()
        report(f"USB-REDIRECT-{name.upper()}-DONE")
        os.unlink(socket_path)


if __name__ == "__main__":
    main()
