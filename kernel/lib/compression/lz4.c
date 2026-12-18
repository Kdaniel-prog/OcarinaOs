/* kernel/lib/compression/lz4.c — LZ4 block format: greedy single-pass compressor and a bounds-checked decompressor. */
#include "lz4.h"

#define MINIMUM_MATCH        4
#define LAST_LITERALS        5      /* the last 5 bytes of a block are always literals */
#define MATCH_FIND_LIMIT     12     /* the last match starts at least 12 bytes before the end */
#define LENGTH_FIELD_MAXIMUM 15
#define OFFSET_MAXIMUM       65535U
#define HASH_SHIFT           20     /* 32 - log2(LZ4_HASH_ENTRIES) */
#define HASH_MULTIPLIER      2654435761U

typedef struct {
    uint8_t *output;
    uint32_t written, capacity;
} writer_t;

typedef struct {
    uint32_t literal_start, literal_length;
    uint32_t offset, match_length;        /* match_length 0: the closing literal run */
} sequence_t;

static uint32_t read32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint32_t hash32(uint32_t value) { return (value * HASH_MULTIPLIER) >> HASH_SHIFT; }

/* The 255-byte continuation of a length field that reached 15. */
static void length_extension_write(writer_t *writer, uint32_t remainder) {
    for (; remainder >= 255; remainder -= 255) writer->output[writer->written++] = 255;
    writer->output[writer->written++] = (uint8_t)remainder;
}

static uint32_t sequence_bytes(const sequence_t *sequence) {
    uint32_t bytes = 1 + sequence->literal_length + sequence->literal_length / 255 + 1;
    return sequence->match_length ? bytes + 2 + (sequence->match_length - MINIMUM_MATCH) / 255 + 1 : bytes;
}

static int sequence_write(writer_t *writer, const uint8_t *input, const sequence_t *sequence) {
    if (sequence_bytes(sequence) > writer->capacity - writer->written) return 0;
    uint32_t literals = sequence->literal_length;
    uint32_t match_code = sequence->match_length ? sequence->match_length - MINIMUM_MATCH : 0;
    uint8_t literal_field = literals < LENGTH_FIELD_MAXIMUM ? (uint8_t)literals : LENGTH_FIELD_MAXIMUM;
    uint8_t match_field = match_code < LENGTH_FIELD_MAXIMUM ? (uint8_t)match_code : LENGTH_FIELD_MAXIMUM;
    writer->output[writer->written++] = (uint8_t)(literal_field << 4 | match_field);
    if (literal_field == LENGTH_FIELD_MAXIMUM) length_extension_write(writer, literals - LENGTH_FIELD_MAXIMUM);
    for (uint32_t index = 0; index < literals; index++)
        writer->output[writer->written++] = input[sequence->literal_start + index];
    if (!sequence->match_length) return 1;
    writer->output[writer->written++] = (uint8_t)sequence->offset;
    writer->output[writer->written++] = (uint8_t)(sequence->offset >> 8);
    if (match_field == LENGTH_FIELD_MAXIMUM) length_extension_write(writer, match_code - LENGTH_FIELD_MAXIMUM);
    return 1;
}

uint32_t lz4_compress(const lz4_stream_t *stream, uint16_t *table) {
    const uint8_t *input = stream->source;
    uint32_t length = stream->source_length;
    writer_t writer = { .output = stream->destination, .written = 0, .capacity = stream->destination_capacity };
    if (length > LZ4_INPUT_MAXIMUM) return 0;
    for (uint32_t index = 0; index < LZ4_HASH_ENTRIES; index++) table[index] = 0;
    uint32_t anchor = 0, position = 1;
    while (length > MATCH_FIND_LIMIT && position < length - MATCH_FIND_LIMIT) {
        uint32_t value = read32(input + position);
        uint32_t hash = hash32(value);
        uint32_t candidate = table[hash];
        table[hash] = (uint16_t)position;
        if (position - candidate > OFFSET_MAXIMUM || read32(input + candidate) != value) {
            position++;
            continue;
        }
        uint32_t match_length = MINIMUM_MATCH;
        while (position + match_length < length - LAST_LITERALS && input[candidate + match_length] == input[position + match_length])
            match_length++;
        sequence_t sequence = { anchor, position - anchor, position - candidate, match_length };
        if (!sequence_write(&writer, input, &sequence)) return 0;
        position += match_length;
        anchor = position;
    }
    sequence_t closing = { anchor, length - anchor, 0, 0 };
    return sequence_write(&writer, input, &closing) ? writer.written : 0;
}

/* Reads the continuation of a length field; -1 when the input ends inside it. */
static int length_extension_read(const lz4_stream_t *stream, uint32_t *position, uint32_t *length) {
    uint8_t byte;
    do {
        if (*position >= stream->source_length) return -1;
        byte = stream->source[(*position)++];
        *length += byte;
    } while (byte == 255);
    return 0;
}

int32_t lz4_decompress(const lz4_stream_t *stream) {
    const uint8_t *input = stream->source;
    uint8_t *output = stream->destination;
    uint32_t input_length = stream->source_length, capacity = stream->destination_capacity;
    uint32_t in = 0, out = 0;
    while (in < input_length) {
        uint8_t token = input[in++];
        uint32_t literals = token >> 4;
        if (literals == LENGTH_FIELD_MAXIMUM && length_extension_read(stream, &in, &literals) < 0) return -1;
        if (literals > input_length - in || literals > capacity - out) return -1;
        for (uint32_t index = 0; index < literals; index++) output[out++] = input[in++];
        if (in == input_length) break;
        if (input_length - in < 2) return -1;
        uint32_t offset = (uint32_t)input[in] | (uint32_t)input[in + 1] << 8;
        in += 2;
        uint32_t match_length = token & LENGTH_FIELD_MAXIMUM;
        if (match_length == LENGTH_FIELD_MAXIMUM && length_extension_read(stream, &in, &match_length) < 0) return -1;
        match_length += MINIMUM_MATCH;
        if (!offset || offset > out || match_length > capacity - out) return -1;
        for (uint32_t index = 0; index < match_length; index++, out++) output[out] = output[out - offset];
    }
    return (int32_t)out;
}
