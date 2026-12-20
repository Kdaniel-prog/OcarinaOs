/* distribution/userspace/time_sync/sntp.h — one SNTP exchange with a server (RFC 4330, the client side of RFC 5905). */
#pragma once
#include "network.h"
#include <stdint.h>

#define NTP_PORT "123"

typedef struct {
    int64_t offset_nanoseconds;     /* add this to CLOCK_REALTIME */
    int64_t delay_nanoseconds;      /* round trip minus the server's processing time */
} sntp_result_t;

/* Asks the server once; 0 with the result, or -1 when it did not answer or the answer was not valid. */
int sntp_query(const network_endpoint_t *server, sntp_result_t *result);
