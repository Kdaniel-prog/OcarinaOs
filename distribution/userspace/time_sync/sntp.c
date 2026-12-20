/* distribution/userspace/time_sync/sntp.c — one SNTP exchange: a client packet with a random transmit time, the server's
   reply checked as RFC 4330 section 5 asks, offset and delay from the four timestamps (docs/desktop/time-sync.md). */
#include "sntp.h"
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PACKET_SIZE              48
#define CLIENT_FIRST_BYTE        0x23        /* leap indicator 0, version 4, mode 3 (client) */
#define MODE_MASK                0x07
#define MODE_SERVER              4
#define VERSION_SHIFT            3
#define VERSION_MASK             0x07
#define LEAP_SHIFT               6
#define LEAP_UNSYNCHRONIZED      3
#define MAXIMUM_STRATUM          15
#define OFFSET_STRATUM           1
#define OFFSET_ORIGINATE         24
#define OFFSET_RECEIVE           32
#define OFFSET_TRANSMIT          40
#define TIMESTAMP_SIZE           8
#define ERA_BIT                  0x80000000u  /* clear: the seconds count wrapped in 2036 (RFC 4330 section 3) */
#define ERA_SECONDS              0x100000000LL
#define NTP_TO_UNIX_SECONDS      2208988800LL /* 1900-01-01 to 1970-01-01 */
#define NANOSECONDS_PER_SECOND   1000000000LL
#define FRACTION_SHIFT           32

static int64_t realtime_nanoseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

static uint32_t big_endian32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

static int64_t timestamp_nanoseconds(const uint8_t *timestamp) {
    int64_t seconds = big_endian32(timestamp);
    if (!(seconds & ERA_BIT)) seconds += ERA_SECONDS;
    uint64_t fraction = big_endian32(timestamp + 4);
    return (seconds - NTP_TO_UNIX_SECONDS) * NANOSECONDS_PER_SECOND + (int64_t)((fraction * NANOSECONDS_PER_SECOND) >> FRACTION_SHIFT);
}

static int reply_valid(const uint8_t *reply, const uint8_t *request) {
    uint8_t first = reply[0], version = (first >> VERSION_SHIFT) & VERSION_MASK, stratum = reply[OFFSET_STRATUM];
    return (first & MODE_MASK) == MODE_SERVER && (first >> LEAP_SHIFT) != LEAP_UNSYNCHRONIZED && version >= 3 && version <= 4 &&
           stratum >= 1 && stratum <= MAXIMUM_STRATUM && memcmp(reply + OFFSET_ORIGINATE, request + OFFSET_TRANSMIT, TIMESTAMP_SIZE) == 0 &&
           big_endian32(reply + OFFSET_TRANSMIT) != 0;
}

int sntp_query(const network_endpoint_t *server, sntp_result_t *result) {
    uint8_t request[PACKET_SIZE] = { CLIENT_FIRST_BYTE }, reply[PACKET_SIZE];
    if (getrandom(request + OFFSET_TRANSMIT, TIMESTAMP_SIZE, 0) != TIMESTAMP_SIZE) return -1;
    int descriptor = network_connect(server, SOCK_DGRAM);
    if (descriptor < 0) return -1;
    int64_t sent = realtime_nanoseconds();
    ssize_t received = send(descriptor, request, sizeof(request), 0) == (ssize_t)sizeof(request) ? recv(descriptor, reply, sizeof(reply), 0) : -1;
    int64_t arrived = realtime_nanoseconds();
    close(descriptor);
    if (received != (ssize_t)sizeof(reply) || !reply_valid(reply, request)) return -1;
    int64_t server_received = timestamp_nanoseconds(reply + OFFSET_RECEIVE), server_sent = timestamp_nanoseconds(reply + OFFSET_TRANSMIT);
    result->offset_nanoseconds = ((server_received - sent) + (server_sent - arrived)) / 2;
    result->delay_nanoseconds = (arrived - sent) - (server_sent - server_received);
    return 0;
}
