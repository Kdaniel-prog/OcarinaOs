/* distribution/userspace/time_sync/network.h — connected sockets with time limits for the SNTP and location requests (docs/desktop/time-sync.md). */
#pragma once

#define NETWORK_TIMEOUT_MILLISECONDS 4000
#define NETWORK_HOST_CAPACITY        128
#define NETWORK_PORT_CAPACITY        8

typedef struct {
    char host[NETWORK_HOST_CAPACITY];
    char port[NETWORK_PORT_CAPACITY];
} network_endpoint_t;

/* "host", "host:port" or "[v6]:port"; the port defaults to default_port. Returns 0, or -1 for a malformed text. */
int network_endpoint_parse(const char *text, const char *default_port, network_endpoint_t *endpoint);
/* A socket (SOCK_DGRAM or SOCK_STREAM) connected to the first address that answers, with send and receive time limits; -1 if none. */
int network_connect(const network_endpoint_t *endpoint, int type);
