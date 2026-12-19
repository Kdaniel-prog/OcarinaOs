/* kernel/drivers/audio/usb/usb_audio_stream.c — USB audio PCM streams: rate setup, isochronous packets, feedback, position (see docs/drivers/audio.md). */
#include "usb_audio.h"

#define FRACTION_BITS                16
#define FRACTION_MASK                ((1u << FRACTION_BITS) - 1)
#define FRAMES_PER_SECOND            1000      /* full-speed bus intervals */
#define MICROFRAMES_PER_SECOND       8000      /* high-speed and SuperSpeed bus intervals */
#define INTERVAL_EXPONENT_MAXIMUM    16
#define FEEDBACK_PACKETS             8
#define FEEDBACK_MINIMUM_BYTES       3         /* full speed: 10.14 in three bytes; high speed: 16.16 in four */
#define FEEDBACK_HIGH_SPEED_BYTES    4
#define FEEDBACK_VALUE_MASK          0x0FFFFFFFu
#define FEEDBACK_SHIFT_LIMIT         8         /* 10.14 and 16.16 differ by 2; anything beyond 8 is a broken device */
#define SAMPLING_FREQUENCY_SELECTOR  0x01      /* UAC1 endpoint and UAC2 clock source control */
#define UAC1_RATE_BYTES              3
#define UAC2_RATE_BYTES              4
#define UAC2_CONTROL_PROGRAMMABLE    0x3
#define UAC2_CLOCK_CONTROLS_OFFSET   5
#define MINIMUM_PACKETS              2
#define BITS_PER_BYTE                8

static usb_audio_t *audio_of(sound_card_t *card) { return (usb_audio_t *)card; }

static uint32_t rate_bit(uint32_t rate) {
    for (uint32_t index = 0; index < SOUND_RATE_COUNT; index++)
        if (sound_rate_values[index] == rate) return 1u << index;
    return 0;
}

static const usb_audio_alternate_t *alternate_find(const usb_audio_t *audio, int direction, const sound_stream_setup_t *setup) {
    const usb_audio_topology_t *topology = &audio->topology;
    for (uint32_t index = 0; index < topology->alternate_count; index++) {
        const usb_audio_alternate_t *alternate = &topology->alternates[index];
        if (alternate->direction == direction && alternate->format == setup->format && alternate->channels == setup->channels
            && (alternate->rates & rate_bit(setup->rate))) return alternate;
    }
    return NULL;
}

int usb_audio_stream_supported(sound_card_t *card, int direction, const sound_stream_setup_t *setup) {
    return alternate_find(audio_of(card), direction, setup) != NULL;
}

/* ── Position ─────────────────────────────────────────────────────────── */

static void position_advance(usb_audio_stream_state_t *state, uint32_t frames) {
    __atomic_store_n(&state->position_frames, state->position_frames + frames, __ATOMIC_RELEASE);
    state->period_progress += frames;
    int elapsed = 0;
    while (state->period_frames && state->period_progress >= state->period_frames) {
        state->period_progress -= state->period_frames;
        sound_period_elapsed(state->card, state->direction);
        elapsed = 1;
    }
    if (elapsed) sound_card_interrupt();
}

/* The services thread reads what the transfer callbacks advance. */
uint32_t usb_audio_stream_position(sound_card_t *card, int direction) {
    const usb_audio_stream_state_t *state = &audio_of(card)->streams[direction];
    uint64_t position = __atomic_load_n(&state->position_frames, __ATOMIC_ACQUIRE);
    return state->buffer_frames ? (uint32_t)(position % state->buffer_frames) * state->frame_bytes : 0;
}

/* Copies frames between the ring at frame position and data, in up to two pieces around the ring's end. */
static void ring_copy(const usb_audio_stream_state_t *state, uint64_t position, uint8_t *data, uint32_t frames) {
    uint32_t offset = (uint32_t)(position % state->buffer_frames);
    uint32_t first = frames < state->buffer_frames - offset ? frames : state->buffer_frames - offset;
    uint8_t *ring = state->ring + (uint64_t)offset * state->frame_bytes;
    int playback = state->direction == SOUND_DIRECTION_PLAYBACK;
    if (playback) sound_bytes_copy(data, ring, (uint64_t)first * state->frame_bytes);
    else sound_bytes_copy(ring, data, (uint64_t)first * state->frame_bytes);
    if (first == frames) return;
    uint8_t *rest = data + (uint64_t)first * state->frame_bytes;
    uint64_t rest_bytes = (uint64_t)(frames - first) * state->frame_bytes;
    if (playback) sound_bytes_copy(rest, state->ring, rest_bytes);
    else sound_bytes_copy(state->ring, rest, rest_bytes);
}

/* ── Playback ─────────────────────────────────────────────────────────── */

/* Frames for the next packet: the device's feedback rate (or the nominal one) plus the carried fraction. */
static uint32_t packet_frames(usb_audio_stream_state_t *state, uint32_t capacity) {
    uint32_t rate = state->feedback_frames ? state->feedback_frames : state->nominal_frames;
    uint64_t total = state->accumulator + (uint64_t)rate * state->intervals_per_packet;
    state->accumulator = (uint32_t)(total & FRACTION_MASK);
    uint64_t frames = total >> FRACTION_BITS, maximum = capacity / state->frame_bytes;
    return (uint32_t)(frames < maximum ? frames : maximum);
}

/* Frames past the application pointer are silence: the PCM core reports the underrun once they complete. */
static int playback_fill(void *context, uint8_t *data, uint32_t capacity) {
    usb_audio_stream_state_t *state = context;
    if (!__atomic_load_n(&state->running, __ATOMIC_ACQUIRE) || state->pending_count == USB_STREAM_MAXIMUM_PACKETS) return USB_STREAM_NO_DATA;
    uint32_t frames = packet_frames(state, capacity);
    uint64_t application = sound_pcm_application_pointer(state->card, state->direction);
    uint64_t ready = application > state->queued_frames ? application - state->queued_frames : 0;
    if (ready > state->buffer_frames) ready = state->buffer_frames;
    uint32_t copied = ready < frames ? (uint32_t)ready : frames;
    ring_copy(state, state->queued_frames, data, copied);
    sound_bytes_zero(data + (uint64_t)copied * state->frame_bytes, (uint64_t)(frames - copied) * state->frame_bytes);
    state->queued_frames += frames;
    state->pending_frames[(state->pending_head + state->pending_count++) % USB_STREAM_MAXIMUM_PACKETS] = (uint16_t)frames;
    return (int)(frames * state->frame_bytes);
}

/* A packet that went out (or missed its interval) has played; a cancelled one never will. */
static void playback_complete(void *context, const usb_stream_packet_t *packet) {
    usb_audio_stream_state_t *state = context;
    if (packet->status == USB_STREAM_RING_EMPTY || !state->pending_count) return;
    uint16_t frames = state->pending_frames[state->pending_head];
    state->pending_head = (uint16_t)((state->pending_head + 1) % USB_STREAM_MAXIMUM_PACKETS);
    state->pending_count--;
    if (packet->status != USB_STREAM_PACKET_CANCELLED) position_advance(state, frames);
}

/* Linux snd_usb_handle_sync_urb: the first report fixes the shift to 16.16, later ones must stay near the nominal rate. */
static void feedback_complete(void *context, const usb_stream_packet_t *packet) {
    usb_audio_stream_state_t *state = context;
    if ((packet->status != USB_STREAM_PACKET_COMPLETE && packet->status != USB_STREAM_PACKET_SHORT)
        || packet->length < FEEDBACK_MINIMUM_BYTES) return;
    const uint8_t *data = packet->data;
    uint32_t value = (uint32_t)(data[0] | data[1] << 8 | data[2] << 16);
    if (packet->length >= FEEDBACK_HIGH_SPEED_BYTES) value = (value | (uint32_t)data[3] << 24) & FEEDBACK_VALUE_MASK;
    uint32_t nominal = state->nominal_frames;
    if (!value) return;
    if (!state->feedback_shift_known) {
        int8_t shift = 0;
        while (value < nominal - nominal / 4 && shift < FEEDBACK_SHIFT_LIMIT) { value <<= 1; shift++; }
        while (value > nominal + nominal / 2 && shift > -FEEDBACK_SHIFT_LIMIT) { value >>= 1; shift--; }
        state->feedback_shift = shift;
        state->feedback_shift_known = 1;
    } else {
        value = state->feedback_shift >= 0 ? value << state->feedback_shift : value >> -state->feedback_shift;
    }
    if (value >= nominal - nominal / 8 && value <= nominal + nominal / 2) state->feedback_frames = value;
    else state->feedback_shift_known = 0;   /* out of range: maybe the shift was wrong, find it again */
}

/* ── Capture ──────────────────────────────────────────────────────────── */

static void capture_complete(void *context, const usb_stream_packet_t *packet) {
    usb_audio_stream_state_t *state = context;
    if (!__atomic_load_n(&state->running, __ATOMIC_ACQUIRE) || (packet->status != USB_STREAM_PACKET_COMPLETE && packet->status != USB_STREAM_PACKET_SHORT))
        return;
    uint32_t frames = packet->length / state->frame_bytes;
    if (frames > state->buffer_frames) frames = state->buffer_frames;
    if (!frames) return;
    ring_copy(state, state->position_frames, packet->data, frames);
    position_advance(state, frames);
}

/* ── Setup ────────────────────────────────────────────────────────────── */

const usb_audio_entity_t *usb_audio_clock_source(const usb_audio_topology_t *topology, const usb_audio_alternate_t *alternate) {
    const usb_audio_entity_t *terminal = usb_audio_entity(topology, alternate->terminal_link);
    const usb_audio_entity_t *entity = terminal ? usb_audio_entity(topology, terminal->clock) : NULL;
    for (uint32_t step = 0; entity && step < USB_AUDIO_ENTITY_MAXIMUM; step++) {
        if (entity->subtype == UAC2_CLOCK_SOURCE) return entity;
        if (entity->subtype != UAC2_CLOCK_SELECTOR && entity->subtype != UAC2_CLOCK_MULTIPLIER) return NULL;
        entity = usb_audio_entity(topology, entity->source);
    }
    return NULL;
}

static void rate_store(uint8_t *bytes, uint32_t rate, uint16_t length) {
    for (uint16_t index = 0; index < length; index++) bytes[index] = (uint8_t)(rate >> (index * BITS_PER_BYTE));
}

/* UAC1 sets the rate on the endpoint (when it has the control), UAC2 on a programmable clock source. */
static int rate_set(usb_audio_t *audio, const usb_audio_alternate_t *alternate, uint32_t rate) {
    usb_control_request_t request;
    if (audio->topology.version == 1) {
        if (!alternate->sampling_frequency_control) return 0;
        request = (usb_control_request_t){ UAC_REQUEST_TYPE_ENDPOINT, UAC_SET_CUR, SAMPLING_FREQUENCY_SELECTOR << 8,
                                           alternate->endpoint.descriptor.endpoint_address, UAC1_RATE_BYTES };
    } else {
        const usb_audio_entity_t *clock = usb_audio_clock_source(&audio->topology, alternate);
        if (!clock || (clock->descriptor[UAC2_CLOCK_CONTROLS_OFFSET] & UAC2_CONTROL_PROGRAMMABLE) != UAC2_CONTROL_PROGRAMMABLE) return 0;
        request = (usb_control_request_t){ UAC_REQUEST_TYPE_INTERFACE, UAC_SET_CUR, SAMPLING_FREQUENCY_SELECTOR << 8,
                                           (uint16_t)(clock->identifier << 8 | audio->topology.control_interface), UAC2_RATE_BYTES };
    }
    rate_store(audio->request, rate, request.length);
    return usb_audio_request(audio, &request) < 0 ? -1 : 0;
}

/* USB 2.0 section 9.6.6: one packet every 2^(bInterval-1) bus intervals. */
static uint16_t intervals_per_packet(const usb_endpoint_t *endpoint) {
    uint8_t interval = endpoint->descriptor.interval;
    if (interval < 1) interval = 1;
    if (interval > INTERVAL_EXPONENT_MAXIMUM) interval = INTERVAL_EXPONENT_MAXIMUM;
    return (uint16_t)(1u << (interval - 1));
}

static uint32_t intervals_per_second(const usb_audio_t *audio) {
    return audio->device->location.speed >= XHCI_SPEED_HIGH ? MICROFRAMES_PER_SECOND : FRAMES_PER_SECOND;
}

static void streams_close(usb_audio_stream_state_t *state) {
    if (state->feedback) usb_stream_close(state->feedback);
    if (state->data) usb_stream_close(state->data);
    state->feedback = state->data = NULL;
    state->alternate = NULL;
    state->pending_count = 0;
}

/* Interrupts twice per queue, so the ring is refilled before it drains. */
static int streams_open(usb_audio_t *audio, usb_audio_stream_state_t *state, const usb_audio_alternate_t *alternate, uint16_t packet_count) {
    int playback = alternate->direction == SOUND_DIRECTION_PLAYBACK;
    usb_stream_endpoint_t endpoint = { alternate->interface_number, alternate->alternate_setting, alternate->endpoint };
    usb_stream_configuration_t configuration = { playback ? playback_fill : NULL, playback ? playback_complete : capture_complete, state,
                                                 packet_count, (uint16_t)(packet_count / MINIMUM_PACKETS) };
    state->data = usb_stream_open(audio->device, &endpoint, &configuration);
    if (!state->data) return -1;
    state->alternate = alternate;
    state->packet_count = packet_count;
    if (!alternate->has_feedback) return 0;
    usb_stream_endpoint_t feedback = { alternate->interface_number, alternate->alternate_setting, alternate->feedback_endpoint };
    usb_stream_configuration_t feedback_configuration = { NULL, feedback_complete, state, FEEDBACK_PACKETS, FEEDBACK_PACKETS };
    state->feedback = usb_stream_open(audio->device, &feedback, &feedback_configuration);
    if (state->feedback) return 0;
    streams_close(state);
    return -1;
}

/* About one period of packets in flight, like Linux's URB queue: more would play stale ring data ahead of the application. */
static uint16_t queue_packets(const usb_audio_stream_state_t *state) {
    uint64_t per_packet = (uint64_t)state->nominal_frames * state->intervals_per_packet;
    uint64_t packets = per_packet ? ((uint64_t)state->period_frames << FRACTION_BITS) / per_packet : MINIMUM_PACKETS;
    if (packets < MINIMUM_PACKETS) packets = MINIMUM_PACKETS;
    return (uint16_t)(packets > USB_STREAM_MAXIMUM_PACKETS ? USB_STREAM_MAXIMUM_PACKETS : packets);
}

static void runtime_reset(usb_audio_stream_state_t *state, const sound_stream_setup_t *setup) {
    state->ring = setup->buffer;
    state->frame_bytes = setup->frame_bytes;
    state->buffer_frames = setup->buffer_bytes / setup->frame_bytes;
    state->period_frames = setup->period_bytes / setup->frame_bytes;
    state->rate = setup->rate;
    state->running = 0;
    state->feedback_frames = 0;
    state->accumulator = 0;
    state->queued_frames = state->position_frames = 0;
    state->period_progress = 0;
    state->pending_head = state->pending_count = 0;
}

int usb_audio_stream_prepare(sound_card_t *card, int direction, const sound_stream_setup_t *setup) {
    usb_audio_t *audio = audio_of(card);
    usb_audio_stream_state_t *state = &audio->streams[direction];
    const usb_audio_alternate_t *alternate = alternate_find(audio, direction, setup);
    if (!alternate || !setup->frame_bytes) return -1;
    uint32_t old_rate = state->data ? state->rate : 0;
    runtime_reset(state, setup);
    state->intervals_per_packet = intervals_per_packet(&alternate->endpoint);
    state->nominal_frames = (uint32_t)(((uint64_t)setup->rate << FRACTION_BITS) / intervals_per_second(audio));
    uint16_t packet_count = queue_packets(state);
    if (state->data && (state->alternate != alternate || state->packet_count != packet_count)) streams_close(state);
    int opened = !state->data;
    if (opened && streams_open(audio, state, alternate, packet_count) != 0) return -1;
    if ((opened || old_rate != setup->rate) && rate_set(audio, alternate, setup->rate) != 0) {
        streams_close(state);
        return -1;
    }
    return 0;
}

void usb_audio_stream_start(sound_card_t *card, int direction) {
    usb_audio_stream_state_t *state = &audio_of(card)->streams[direction];
    __atomic_store_n(&state->running, 1, __ATOMIC_RELEASE);
    if (state->feedback) usb_stream_start(state->feedback);
    usb_stream_start(state->data);
}

void usb_audio_stream_stop(sound_card_t *card, int direction) {
    usb_audio_stream_state_t *state = &audio_of(card)->streams[direction];
    __atomic_store_n(&state->running, 0, __ATOMIC_RELEASE);
    usb_stream_stop(state->data);
    if (state->feedback) usb_stream_stop(state->feedback);
}

void usb_audio_stream_close(sound_card_t *card, int direction) {
    streams_close(&audio_of(card)->streams[direction]);
}
