/* distribution/userspace/time_sync/location.c — one HTTP/1.0 GET for the time zone name (docs/desktop/time-sync.md). */
#include "location.h"
#include "network.h"
#include "system_clock.h"
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define HTTP_PREFIX       "http://"
#define HTTP_PORT         "80"
#define REQUEST_CAPACITY  512
#define RESPONSE_CAPACITY 4096
#define STATUS_OK_PREFIX  "HTTP/1."
#define STATUS_OK_CODE    " 200"
#define STATUS_CODE_AT    8                 /* "HTTP/1.1" is 8 characters, the code follows */
#define BODY_SEPARATOR    "\r\n\r\n"
#define JSON_KEY          "\"time_zone\""

/* "http://host[:port]/path": the endpoint and the path ("/" when the URL has none); 0 or -1. */
static int url_parse(const char *url, network_endpoint_t *endpoint, const char **path) {
    if (strncmp(url, HTTP_PREFIX, strlen(HTTP_PREFIX)) != 0) return -1;
    const char *authority = url + strlen(HTTP_PREFIX), *slash = strchr(authority, '/');
    char text[NETWORK_HOST_CAPACITY + NETWORK_PORT_CAPACITY];
    size_t length = slash ? (size_t)(slash - authority) : strlen(authority);
    if (length == 0 || length >= sizeof(text)) return -1;
    memcpy(text, authority, length);
    text[length] = '\0';
    *path = slash ? slash : "/";
    return network_endpoint_parse(text, HTTP_PORT, endpoint);
}

/* Reads until the server closes the connection or the buffer is full; returns the length. */
static size_t receive_all(int descriptor, char *buffer, size_t capacity) {
    size_t length = 0;
    while (length + 1 < capacity) {
        ssize_t received = recv(descriptor, buffer + length, capacity - 1 - length, 0);
        if (received <= 0) break;
        length += (size_t)received;
    }
    buffer[length] = '\0';
    return length;
}

static int body_zone(const char *response, char *zone, size_t capacity) {
    if (strncmp(response, STATUS_OK_PREFIX, strlen(STATUS_OK_PREFIX)) != 0 || strncmp(response + STATUS_CODE_AT, STATUS_OK_CODE, strlen(STATUS_OK_CODE)) != 0)
        return -1;
    const char *body = strstr(response, BODY_SEPARATOR);
    if (!body) return -1;
    body += strlen(BODY_SEPARATOR);
    if (*body == '{') {
        const char *key = strstr(body, JSON_KEY);
        body = key ? strchr(key + strlen(JSON_KEY), '"') : NULL;
        if (!body) return -1;
        body++;
    }
    size_t length = strcspn(body, " \t\r\n\"");
    if (length == 0 || length >= capacity) return -1;
    memcpy(zone, body, length);
    zone[length] = '\0';
    return time_zone_valid(zone) ? 0 : -1;
}

int location_time_zone(const char *url, char *zone, size_t capacity) {
    network_endpoint_t endpoint;
    const char *path;
    char request[REQUEST_CAPACITY], response[RESPONSE_CAPACITY];
    if (url_parse(url, &endpoint, &path) < 0) return -1;
    int length = snprintf(request, sizeof(request), "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: ocarina-time-sync\r\nAccept: text/plain\r\n\r\n", path, endpoint.host);
    if (length < 0 || length >= (int)sizeof(request)) return -1;
    int descriptor = network_connect(&endpoint, SOCK_STREAM);
    if (descriptor < 0) return -1;
    int sent = send(descriptor, request, (size_t)length, MSG_NOSIGNAL) == length;
    size_t received = sent ? receive_all(descriptor, response, sizeof(response)) : 0;
    close(descriptor);
    return received ? body_zone(response, zone, capacity) : -1;
}
