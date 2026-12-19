/* distribution/userspace/time_sync/network.c — name lookup and connect with time limits; every wait blocks in the kernel (docs/desktop/time-sync.md). */
#include "network.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MILLISECONDS_PER_SECOND 1000
#define MICROSECONDS_PER_MILLISECOND 1000

int network_endpoint_parse(const char *text, const char *default_port, network_endpoint_t *endpoint) {
    const char *host = text, *host_end, *port = default_port;
    if (*text == '[') {
        host = text + 1;
        host_end = strchr(host, ']');
        if (!host_end) return -1;
        if (host_end[1] == ':') port = host_end + 2;
        else if (host_end[1]) return -1;
    } else {
        host_end = strchr(text, ':');
        if (host_end) port = host_end + 1;
        else host_end = text + strlen(text);
    }
    size_t length = (size_t)(host_end - host);
    if (length == 0 || length >= sizeof(endpoint->host) || !*port || strlen(port) >= sizeof(endpoint->port)) return -1;
    memcpy(endpoint->host, host, length);
    endpoint->host[length] = '\0';
    snprintf(endpoint->port, sizeof(endpoint->port), "%s", port);
    return 0;
}

static void time_limits_set(int descriptor) {
    struct timeval limit = { NETWORK_TIMEOUT_MILLISECONDS / MILLISECONDS_PER_SECOND,
                             NETWORK_TIMEOUT_MILLISECONDS % MILLISECONDS_PER_SECOND * MICROSECONDS_PER_MILLISECOND };
    setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
}

/* A non-blocking connect and one poll, so an unreachable server costs the time limit and not minutes of SYN retries. */
static int connect_with_limit(int descriptor, const struct addrinfo *address) {
    int flags = fcntl(descriptor, F_GETFL);
    if (flags < 0 || fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    int result = connect(descriptor, address->ai_addr, address->ai_addrlen);
    if (result < 0 && errno == EINPROGRESS) {
        struct pollfd wait = { descriptor, POLLOUT, 0 };
        int error = 0;
        socklen_t length = sizeof(error);
        result = poll(&wait, 1, NETWORK_TIMEOUT_MILLISECONDS) == 1 && getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0 ? 0 : -1;
    }
    return result == 0 && fcntl(descriptor, F_SETFL, flags) == 0 ? 0 : -1;
}

int network_connect(const network_endpoint_t *endpoint, int type) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = type }, *addresses = NULL;
    if (getaddrinfo(endpoint->host, endpoint->port, &hints, &addresses) != 0) return -1;
    int descriptor = -1;
    for (const struct addrinfo *address = addresses; address && descriptor < 0; address = address->ai_next) {
        descriptor = socket(address->ai_family, address->ai_socktype | SOCK_CLOEXEC, address->ai_protocol);
        if (descriptor < 0) continue;
        time_limits_set(descriptor);
        if (connect_with_limit(descriptor, address) < 0) { close(descriptor); descriptor = -1; }
    }
    freeaddrinfo(addresses);
    return descriptor;
}
