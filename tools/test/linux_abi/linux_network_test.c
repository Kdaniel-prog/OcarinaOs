/* Network smoke test (glibc -static, run inside OcarinaOs by make test step 6); see docs/testing.md. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/netlink.h>
#include <net/if_arp.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/icmp6.h>
#include <netinet/ip_icmp.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "common/host_load.h"
#include "tcp_timeouts.h"

#define DHCP_WAIT_SECONDS      20
#define RESOLVER_PATH          "/etc/resolv.conf"
#define FILE_TEXT_LIMIT        1024
#define PING_IDENTIFIER        0x4f43
#define PING_TIMEOUT_MS        3000
#define DATAGRAM_SIZE          512
#define DATAGRAM_BATCH         3
#define DNS_PORT               53
#define DNS_ANSWER_ADDRESS     "192.0.2.53"
#define DNS_PACKET_LIMIT       512
#define LOOPBACK_TRANSFER      (4 * 1024 * 1024)
#define LOSSY_TRANSFER         (1024 * 1024)
#define HOST_TRANSFER          (64 * 1024 * 1024)
#define HOST_ECHO_ADDRESS      "10.0.2.100"
#define HOST_ECHO_PORT         7
#define DROP_PERCENT_PATH      "/proc/sys/net/ipv4/tcp_ocarina_debug_drop_percent"
#define CHUNK_SIZE             16384
#define THROUGHPUT_TRANSFER    (256u * 1024 * 1024)
#define THROUGHPUT_CHUNK       65536
#define THROUGHPUT_FLOOR       10.0     /* MiB/s over loopback: about a third of QEMU without KVM, which runs two boots at once */
#define LOSS_SLOWDOWN_LIMIT    2.0
#define LOSS_TIMEOUT_LIMIT     4        /* RACK-TLP repairs 1% loss without the RTO; a lost probe or a lost repeat may still wait for it */
#define DEFAULT_TCP_BUFFER     131072
#define LOOPBACK_WINDOW_SHIFT  7        /* Linux: ilog2(tcp_rmem[2] = 6 MiB) - 15 */
#define REFUSED_PORT           9
#define NETLINK_BUFFER         8192
#define NETLINK_WAIT_MS        15000
#define NETLINK_PAYLOAD        128
#define ETH0_INDEX             2
#define ETH0_PREFIX_LENGTH     24
#define DHCP_ROUTE_METRIC      100
#define TEST_NETWORK           "192.0.2.0"   /* RFC 5737 TEST-NET-1 */
#define TEST_NETWORK6          "2001:db8::"  /* RFC 3849 documentation prefix */
#define DISCIPLINE_PPM         500
#define DISCIPLINE_WAIT_NS     500000000L
#define DISCIPLINE_GAIN_MINIMUM_PERCENT 60     /* of 500 ppm of the time that really passed, which a busy host stretches */
#define DISCIPLINE_GAIN_MAXIMUM_PERCENT 140
#define PLL_OFFSET_US          1000

static void report(const char *area, int passed, const char *detail) {
    printf("OCARINA-NET-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static void report_skip(const char *area, const char *detail) {
    printf("OCARINA-NET-%s-SKIP: %s\n", area, detail);
    fflush(stdout);
}

static struct sockaddr_in address_of(const char *text, int port) {
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port) };
    inet_pton(AF_INET, text, &address.sin_addr);
    return address;
}

static int bound_port(int socket_descriptor) {
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    if (getsockname(socket_descriptor, (struct sockaddr *)&address, &length) != 0) return -1;
    return ntohs(address.sin_port);
}

static int read_text(const char *path, char *text, size_t capacity) {
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) return -1;
    ssize_t length = read(descriptor, text, capacity - 1);
    close(descriptor);
    text[length > 0 ? length : 0] = 0;
    return (int)length;
}

static int write_text(const char *path, const char *text) {
    int descriptor = open(path, O_WRONLY | O_TRUNC);
    if (descriptor < 0) return -1;
    ssize_t written = write(descriptor, text, strlen(text));
    close(descriptor);
    return written == (ssize_t)strlen(text) ? 0 : -1;
}

/* ── DHCP lease: resolver configuration and interface address ─────────── */

static int lease_configured(void) {
    char text[FILE_TEXT_LIMIT];
    if (read_text(RESOLVER_PATH, text, sizeof(text)) <= 0) return 0;
    return strstr(text, "nameserver 10.0.2.3") && strstr(text, "search ocarina.test");
}

static int default_route_present(void) {
    char text[FILE_TEXT_LIMIT * 4];
    if (read_text("/proc/net/route", text, sizeof(text)) <= 0) return 0;
    return strstr(text, "eth0\t00000000\t0202000A\t0003\t0\t0\t100\t00000000") != NULL;
}

static void test_dhcp(void) {
    for (int second = 0; second < DHCP_WAIT_SECONDS && !lease_configured(); second++) sleep(1);
    if (!lease_configured()) report("DHCP", 0, RESOLVER_PATH " lacks the DHCP name server or search domain");
    else report("DHCP", default_route_present(), "/proc/net/route lacks the DHCP default route through 10.0.2.2");
}

static int interface_ioctl(int socket_descriptor, unsigned long request, const char *name, struct ifreq *request_data) {
    memset(request_data, 0, sizeof(*request_data));
    strncpy(request_data->ifr_name, name, IFNAMSIZ - 1);
    return ioctl(socket_descriptor, request, request_data);
}

static const char *interface_ioctl_failure(int socket_descriptor) {
    struct ifreq request;
    if (interface_ioctl(socket_descriptor, SIOCGIFINDEX, "lo", &request) != 0 || request.ifr_ifindex != 1) return "lo is not index 1";
    if (interface_ioctl(socket_descriptor, SIOCGIFADDR, "eth0", &request) != 0) return "SIOCGIFADDR eth0";
    struct sockaddr_in *address = (struct sockaddr_in *)&request.ifr_addr;
    if (address->sin_addr.s_addr != inet_addr("10.0.2.15")) return "eth0 address is not 10.0.2.15";
    if (interface_ioctl(socket_descriptor, SIOCGIFNETMASK, "eth0", &request) != 0 ||
        address->sin_addr.s_addr != inet_addr("255.255.255.0")) return "eth0 netmask";
    if (interface_ioctl(socket_descriptor, SIOCGIFFLAGS, "eth0", &request) != 0 ||
        (request.ifr_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) return "eth0 flags";
    if (interface_ioctl(socket_descriptor, SIOCGIFHWADDR, "eth0", &request) != 0 ||
        (unsigned char)request.ifr_hwaddr.sa_data[0] != 0x52) return "eth0 hardware address";
    if (interface_ioctl(socket_descriptor, SIOCGIFADDR, "nosuch0", &request) == 0 || errno != ENODEV) return "unknown interface";
    struct ifreq entries[8];
    struct ifconf list = { .ifc_len = sizeof(entries), .ifc_req = entries };
    if (ioctl(socket_descriptor, SIOCGIFCONF, &list) != 0 || list.ifc_len != 2 * (int)sizeof(struct ifreq)) return "SIOCGIFCONF";
    if (if_nametoindex("eth0") != 2) return "if_nametoindex(eth0)";
    return NULL;
}

static void test_interface_ioctls(void) {
    int socket_descriptor = socket(AF_INET, SOCK_DGRAM, 0);
    const char *failure = interface_ioctl_failure(socket_descriptor);
    close(socket_descriptor);
    report("IOCTL", failure == NULL, failure);
}

/* ── ICMP echo over a raw socket ──────────────────────────────────────── */

static uint16_t internet_checksum(const void *data, size_t length) {
    const uint8_t *bytes = data;
    uint32_t sum = 0;
    for (size_t index = 0; index + 1 < length; index += 2) sum += (uint32_t)(bytes[index] << 8 | bytes[index + 1]);
    if (length & 1) sum += (uint32_t)bytes[length - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return htons((uint16_t)~sum);
}

static int ping(const char *destination_text, int sequence) {
    int socket_descriptor = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (socket_descriptor < 0) return 0;
    struct icmphdr request = { .type = ICMP_ECHO };
    request.un.echo.id = htons(PING_IDENTIFIER);
    request.un.echo.sequence = htons(sequence);
    request.checksum = internet_checksum(&request, sizeof(request));
    struct sockaddr_in destination = address_of(destination_text, 0);
    int replied = 0;
    if (sendto(socket_descriptor, &request, sizeof(request), 0, (struct sockaddr *)&destination, sizeof(destination)) > 0) {
        struct pollfd waiter = { .fd = socket_descriptor, .events = POLLIN };
        uint8_t packet[DATAGRAM_SIZE];
        while (!replied && poll(&waiter, 1, PING_TIMEOUT_MS) == 1) {
            ssize_t length = recv(socket_descriptor, packet, sizeof(packet), 0);
            struct ip *header = (struct ip *)packet;
            if (length < (ssize_t)sizeof(struct ip) || length < header->ip_hl * 4 + (ssize_t)sizeof(struct icmphdr)) break;
            struct icmphdr *reply = (struct icmphdr *)(packet + header->ip_hl * 4);
            replied = reply->type == ICMP_ECHOREPLY && reply->un.echo.id == htons(PING_IDENTIFIER) &&
                      reply->un.echo.sequence == htons(sequence);
        }
    }
    close(socket_descriptor);
    return replied;
}

static void test_icmp(void) {
    int datagram_ping = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    int unprivileged_denied = datagram_ping < 0 && errno == EACCES;
    if (datagram_ping >= 0) close(datagram_ping);
    if (!ping("127.0.0.1", 1)) report("ICMP", 0, "no echo reply from 127.0.0.1");
    else if (!ping("10.0.2.2", 2)) report("ICMP", 0, "no echo reply from the gateway 10.0.2.2");
    else report("ICMP", unprivileged_denied, "SOCK_DGRAM ICMP is not EACCES under the default ping_group_range");
}

/* ── UDP datagrams on the loopback interface ──────────────────────────── */

static int udp_socket_on_loopback(void) {
    int socket_descriptor = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in address = address_of("127.0.0.1", 0);
    if (bind(socket_descriptor, (struct sockaddr *)&address, sizeof(address)) != 0) return -1;
    return socket_descriptor;
}

static const char *udp_exchange_failure(int sender, int receiver) {
    struct sockaddr_in destination = address_of("127.0.0.1", bound_port(receiver));
    char message[] = "ocarina-datagram", buffer[DATAGRAM_SIZE];
    if (recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) != -1 || errno != EAGAIN) return "MSG_DONTWAIT on an empty socket";
    if (sendto(sender, message, sizeof(message), 0, (struct sockaddr *)&destination, sizeof(destination)) != sizeof(message)) return "sendto";
    int pending = 0;
    if (ioctl(receiver, FIONREAD, &pending) != 0 || pending != sizeof(message)) return "FIONREAD";
    if (recv(receiver, buffer, sizeof(buffer), MSG_PEEK) != sizeof(message)) return "MSG_PEEK";
    if (recv(receiver, buffer, 4, MSG_TRUNC) != sizeof(message)) return "MSG_TRUNC length";
    struct sockaddr_in source;
    socklen_t source_length = sizeof(source);
    sendto(sender, message, sizeof(message), 0, (struct sockaddr *)&destination, sizeof(destination));
    ssize_t received = recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr *)&source, &source_length);
    if (received != sizeof(message) || memcmp(buffer, message, sizeof(message)) != 0) return "datagram content";
    if (source_length != sizeof(source) || ntohs(source.sin_port) != bound_port(sender)) return "source address";
    return NULL;
}

static const char *udp_batch_failure(int sender, int receiver) {
    struct sockaddr_in destination = address_of("127.0.0.1", bound_port(receiver));
    char payloads[DATAGRAM_BATCH][DATAGRAM_SIZE];
    struct iovec vectors[DATAGRAM_BATCH];
    struct mmsghdr messages[DATAGRAM_BATCH];
    memset(messages, 0, sizeof(messages));
    for (int index = 0; index < DATAGRAM_BATCH; index++) {
        snprintf(payloads[index], DATAGRAM_SIZE, "batch-%d", index);
        vectors[index] = (struct iovec){ payloads[index], strlen(payloads[index]) + 1 };
        messages[index].msg_hdr = (struct msghdr){ .msg_name = &destination, .msg_namelen = sizeof(destination),
                                                   .msg_iov = &vectors[index], .msg_iovlen = 1 };
    }
    if (sendmmsg(sender, messages, DATAGRAM_BATCH, 0) != DATAGRAM_BATCH) return "sendmmsg";
    memset(payloads, 0, sizeof(payloads));
    for (int index = 0; index < DATAGRAM_BATCH; index++) {
        vectors[index].iov_len = DATAGRAM_SIZE;
        messages[index].msg_hdr = (struct msghdr){ .msg_iov = &vectors[index], .msg_iovlen = 1 };
    }
    if (recvmmsg(receiver, messages, DATAGRAM_BATCH, MSG_WAITFORONE, NULL) != DATAGRAM_BATCH) return "recvmmsg";
    if (strcmp(payloads[2], "batch-2") != 0 || messages[2].msg_len != sizeof("batch-2")) return "recvmmsg content";
    return NULL;
}

static const char *udp_refused_failure(void) {
    int socket_descriptor = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in closed = address_of("127.0.0.1", REFUSED_PORT);
    char byte = 1;
    const char *failure = NULL;
    if (connect(socket_descriptor, (struct sockaddr *)&closed, sizeof(closed)) != 0) failure = "connect";
    else if (send(socket_descriptor, &byte, 1, 0) != 1) failure = "send to a closed port";
    else {
        struct pollfd waiter = { .fd = socket_descriptor, .events = POLLIN };
        poll(&waiter, 1, PING_TIMEOUT_MS);
        if (recv(socket_descriptor, &byte, 1, MSG_DONTWAIT) != -1 || errno != ECONNREFUSED) failure = "no ECONNREFUSED from ICMP port unreachable";
    }
    close(socket_descriptor);
    return failure;
}

static void test_udp(void) {
    int sender = udp_socket_on_loopback(), receiver = udp_socket_on_loopback();
    const char *failure = sender < 0 || receiver < 0 ? "bind 127.0.0.1" : udp_exchange_failure(sender, receiver);
    if (!failure) failure = udp_batch_failure(sender, receiver);
    if (!failure) failure = udp_refused_failure();
    close(sender);
    close(receiver);
    report("UDP", failure == NULL, failure);
}

/* ── DNS: glibc's resolver asks a responder on 127.0.0.1:53 ───────────── */

static void answer_one_query(int server) {
    uint8_t packet[DNS_PACKET_LIMIT];
    struct sockaddr_in client;
    socklen_t client_length = sizeof(client);
    ssize_t length = recvfrom(server, packet, sizeof(packet) - 16, 0, (struct sockaddr *)&client, &client_length);
    ssize_t question_end = 12;
    while (question_end < length && packet[question_end] != 0) question_end += packet[question_end] + 1;
    question_end += 5;
    if (length < 12 || question_end > length) return;
    int answers = packet[question_end - 4] == 0 && packet[question_end - 3] == 1;
    memset(packet + 6, 0, 6);
    packet[2] = 0x81;
    packet[3] = 0x80;
    packet[7] = (uint8_t)answers;
    uint8_t answer[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };
    inet_pton(AF_INET, DNS_ANSWER_ADDRESS, answer + 12);
    memcpy(packet + question_end, answer, sizeof(answer));
    sendto(server, packet, question_end + (answers ? sizeof(answer) : 0), 0, (struct sockaddr *)&client, client_length);
}

static void test_dns(void) {
    char saved[FILE_TEXT_LIMIT];
    read_text(RESOLVER_PATH, saved, sizeof(saved));
    int server = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in address = address_of("127.0.0.1", DNS_PORT);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) != 0) { report("DNS", 0, "bind 127.0.0.1:53"); return; }
    pid_t responder = fork();
    if (responder == 0) { for (;;) answer_one_query(server); }
    write_text(RESOLVER_PATH, "nameserver 127.0.0.1\noptions attempts:1 timeout:2\n");
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *result = NULL;
    int status = getaddrinfo("test.invalid", "80", &hints, &result);
    int resolved = status == 0 && ((struct sockaddr_in *)result->ai_addr)->sin_addr.s_addr == inet_addr(DNS_ANSWER_ADDRESS);
    if (result) freeaddrinfo(result);
    kill(responder, SIGKILL);
    waitpid(responder, NULL, 0);
    close(server);
    write_text(RESOLVER_PATH, saved);
    report("DNS", resolved, gai_strerror(status));
}

/* ── TCP: loopback transfers, loss recovery, half-close, refusal, host echo ── */

typedef struct {
    int socket_descriptor;
    size_t length;
    uint64_t hash;
} transfer_t;

static uint64_t hash_bytes(uint64_t hash, const uint8_t *bytes, size_t length) {
    for (size_t index = 0; index < length; index++) hash = (hash ^ bytes[index]) * 0x100000001B3ULL;
    return hash;
}

static void pattern_chunk(uint8_t *chunk, size_t offset, size_t length) {
    for (size_t index = 0; index < length; index++) chunk[index] = (uint8_t)((offset + index) * 2654435761U >> 13);
}

static void *send_pattern(void *argument) {
    transfer_t *transfer = argument;
    uint8_t chunk[CHUNK_SIZE];
    transfer->hash = 0xCBF29CE484222325ULL;
    for (size_t offset = 0; offset < transfer->length;) {
        size_t length = transfer->length - offset < CHUNK_SIZE ? transfer->length - offset : CHUNK_SIZE;
        pattern_chunk(chunk, offset, length);
        ssize_t written = send(transfer->socket_descriptor, chunk, length, MSG_NOSIGNAL);
        if (written <= 0) return NULL;
        transfer->hash = hash_bytes(transfer->hash, chunk, (size_t)written);
        offset += (size_t)written;
    }
    shutdown(transfer->socket_descriptor, SHUT_WR);
    return NULL;
}

static size_t receive_all(int socket_descriptor, uint64_t *hash) {
    uint8_t chunk[CHUNK_SIZE];
    size_t total = 0;
    ssize_t length;
    *hash = 0xCBF29CE484222325ULL;
    while ((length = recv(socket_descriptor, chunk, sizeof(chunk), 0)) > 0) {
        *hash = hash_bytes(*hash, chunk, (size_t)length);
        total += (size_t)length;
    }
    return length == 0 ? total : 0;
}

static int connected_pair(int *client, int *server) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in address = address_of("127.0.0.1", 0);
    socklen_t length = sizeof(address);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(listener, 4) != 0) return -1;
    getsockname(listener, (struct sockaddr *)&address, &length);
    *client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(*client, (struct sockaddr *)&address, sizeof(address)) != 0) return -1;
    *server = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    close(listener);
    return *server >= 0 ? 0 : -1;
}

static int transfer_matches(int sender, int receiver, size_t length) {
    transfer_t transfer = { sender, length, 0 };
    pthread_t thread;
    pthread_create(&thread, NULL, send_pattern, &transfer);
    uint64_t received_hash;
    size_t received = receive_all(receiver, &received_hash);
    pthread_join(thread, NULL);
    return received == length && received_hash == transfer.hash;
}

static const char *loopback_transfer_failure(size_t length) {
    int client, server;
    if (connected_pair(&client, &server) != 0) return "loopback connect/accept";
    const char *failure = transfer_matches(client, server, length) ? NULL : "client to server transfer";
    if (!failure && !transfer_matches(server, client, length)) failure = "half-closed server to client transfer";
    close(client);
    close(server);
    return failure;
}

static const char *refused_connect_failure(void) {
    int socket_descriptor = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in closed = address_of("127.0.0.1", REFUSED_PORT);
    const char *failure = NULL;
    if (connect(socket_descriptor, (struct sockaddr *)&closed, sizeof(closed)) == 0 || errno != EINPROGRESS) failure = "nonblocking connect is not EINPROGRESS";
    else {
        struct pollfd waiter = { .fd = socket_descriptor, .events = POLLOUT };
        int error = 0;
        socklen_t length = sizeof(error);
        if (poll(&waiter, 1, PING_TIMEOUT_MS) != 1) failure = "poll after a refused connect";
        else if (getsockopt(socket_descriptor, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != ECONNREFUSED) failure = "SO_ERROR is not ECONNREFUSED";
    }
    close(socket_descriptor);
    return failure;
}

static const char *host_echo_failure(void) {
    int socket_descriptor = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in echo = address_of(HOST_ECHO_ADDRESS, HOST_ECHO_PORT);
    if (connect(socket_descriptor, (struct sockaddr *)&echo, sizeof(echo)) != 0) { close(socket_descriptor); return "connect to the host echo service"; }
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int matches = transfer_matches(socket_descriptor, socket_descriptor, HOST_TRANSFER);
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
    printf("[tcp] 64 MiB echoed through the host (slirp): %.1f MiB/s each way\n", seconds > 0 ? 64.0 / seconds : 0.0);
    close(socket_descriptor);
    return matches ? NULL : "64 MiB echo through the host differs";
}

static const char *tcp_info_failure(void) {
    int client, server;
    if (connected_pair(&client, &server) != 0) return "loopback connect for TCP_INFO";
    struct tcp_info info;
    socklen_t length = sizeof(info);
    char byte = 'x';
    const char *failure = NULL;
    if (send(client, &byte, 1, 0) != 1 || recv(server, &byte, 1, 0) != 1) failure = "one byte before TCP_INFO";
    else if (getsockopt(client, IPPROTO_TCP, TCP_INFO, &info, &length) != 0 || length != sizeof(info)) failure = "getsockopt TCP_INFO";
    else if (info.tcpi_state != TCP_ESTABLISHED) failure = "TCP_INFO state is not ESTABLISHED";
    else if ((info.tcpi_options & (TCPI_OPT_TIMESTAMPS | TCPI_OPT_SACK | TCPI_OPT_WSCALE)) != (TCPI_OPT_TIMESTAMPS | TCPI_OPT_SACK | TCPI_OPT_WSCALE))
        failure = "timestamps, SACK and window scaling not negotiated";
    else if (info.tcpi_snd_wscale != LOOPBACK_WINDOW_SHIFT || info.tcpi_rcv_wscale != LOOPBACK_WINDOW_SHIFT) failure = "window scale is not 7";
    else if (!info.tcpi_snd_mss || info.tcpi_snd_cwnd < 2 || !info.tcpi_rtt || !info.tcpi_rto) failure = "TCP_INFO MSS, cwnd or RTT empty";
    close(client);
    close(server);
    return failure;
}

typedef struct { int socket_descriptor; size_t length; } stream_t;

static void *send_stream(void *argument) {
    static uint8_t chunk[THROUGHPUT_CHUNK];
    stream_t *stream = argument;
    size_t sent = 0;
    while (sent < stream->length) {
        size_t piece = stream->length - sent < sizeof(chunk) ? stream->length - sent : sizeof(chunk);
        ssize_t written = send(stream->socket_descriptor, chunk, piece, MSG_NOSIGNAL);
        if (written <= 0) break;
        sent += (size_t)written;
    }
    shutdown(stream->socket_descriptor, SHUT_WR);
    return NULL;
}

typedef struct {
    double   speed;            /* MiB/s, 0 on failure */
    int      receive_buffer;   /* the receiver's SO_RCVBUF at the end */
    unsigned timeouts;         /* the sender's retransmission timeouts */
} transfer_result_t;

static transfer_result_t timed_transfer(size_t length) {
    static uint8_t buffer[THROUGHPUT_CHUNK];
    transfer_result_t result = { 0 };
    int client, server;
    if (connected_pair(&client, &server) != 0) return result;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    stream_t stream = { client, length };
    pthread_t thread;
    pthread_create(&thread, NULL, send_stream, &stream);
    size_t received = 0;
    ssize_t piece;
    while ((piece = recv(server, buffer, sizeof(buffer), 0)) > 0) received += (size_t)piece;
    pthread_join(thread, NULL);
    clock_gettime(CLOCK_MONOTONIC, &end);
    socklen_t option_length = sizeof(result.receive_buffer);
    getsockopt(server, SOL_SOCKET, SO_RCVBUF, &result.receive_buffer, &option_length);
    result.timeouts = tcp_total_timeouts(client);
    close(client);
    close(server);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
    if (received == length && seconds > 0) result.speed = (double)length / 1048576.0 / seconds;
    return result;
}

/* timing is set when the failure is a speed limit, which a busy host can cause, not a broken transfer. */
static const char *throughput_failure(int *timing) {
    *timing = 0;
    transfer_result_t clean = timed_transfer(THROUGHPUT_TRANSFER);
    write_text(DROP_PERCENT_PATH, "1");
    transfer_result_t lossy = timed_transfer(THROUGHPUT_TRANSFER);
    write_text(DROP_PERCENT_PATH, "0");
    printf("[tcp] 256 MiB over loopback: %.1f MiB/s, %.1f MiB/s with 1%% loss and %u retransmission timeouts, receive buffer grew to %d\n",
           clean.speed, lossy.speed, lossy.timeouts, clean.receive_buffer);
    if (clean.speed == 0) return "256 MiB loopback transfer";
    if (clean.speed < THROUGHPUT_FLOOR) { *timing = 1; return "loopback throughput below the floor"; }
    if (clean.receive_buffer <= DEFAULT_TCP_BUFFER) { *timing = 1; return "receive buffer was not auto-tuned"; }   /* growth follows the measured RTT */
    if (lossy.speed == 0) return "256 MiB transfer with 1% loss";
    if (lossy.timeouts > LOSS_TIMEOUT_LIMIT) { *timing = 1; return "1% loss needed retransmission timeouts: RACK-TLP missed losses"; }   /* a stalled vCPU can fire the RTO */
    if (lossy.speed * LOSS_SLOWDOWN_LIMIT < clean.speed) { *timing = 1; return "1% loss slows the transfer more than 2 times"; }
    return NULL;
}

/* A speed miss is SKIP when a CPU probe shows the host took its time (no retry: each try moves 512 MiB); on a free vCPU it is measured twice. */
static void test_tcp_throughput(void) {
    int timing;
    const char *failure = throughput_failure(&timing);
    long slowdown = failure && timing ? host_slowdown_percent() : 0;
    if (failure && timing && slowdown < HOST_BUSY_PERCENT) {
        failure = throughput_failure(&timing);
        slowdown = failure && timing ? host_slowdown_percent() : 0;
    }
    if (failure && timing && slowdown >= HOST_BUSY_PERCENT) {
        char detail[160];
        snprintf(detail, sizeof(detail), "%s while the host slowed the vCPU to %ld%% (a CPU probe)", failure, slowdown);
        report_skip("TCP-THROUGHPUT", detail);
        return;
    }
    report("TCP-THROUGHPUT", failure == NULL, failure);
}

static void test_tcp(void) {
    const char *failure = loopback_transfer_failure(LOOPBACK_TRANSFER);
    if (!failure) {
        write_text(DROP_PERCENT_PATH, "5");
        failure = loopback_transfer_failure(LOSSY_TRANSFER);
        write_text(DROP_PERCENT_PATH, "0");
        if (failure) failure = "transfer with 5% segment loss";
    }
    if (!failure) failure = tcp_info_failure();
    if (!failure) failure = refused_connect_failure();
    if (!failure) failure = host_echo_failure();
    report("TCP", failure == NULL, failure);
}

/* ── Clock setting for NTP clients: clock_settime, settimeofday, adjtimex, clock_adjtime ── */

#define CLOCK_STEP_SECONDS 1000

static const char *clock_step_failure(void) {
    struct timespec before, stepped, after;
    clock_gettime(CLOCK_REALTIME, &before);
    struct timespec target = { before.tv_sec + CLOCK_STEP_SECONDS, before.tv_nsec };
    if (clock_settime(CLOCK_REALTIME, &target) != 0) return "clock_settime";
    clock_gettime(CLOCK_REALTIME, &stepped);
    target.tv_sec -= CLOCK_STEP_SECONDS;
    clock_settime(CLOCK_REALTIME, &target);
    clock_gettime(CLOCK_REALTIME, &after);
    if (stepped.tv_sec - before.tv_sec < CLOCK_STEP_SECONDS || stepped.tv_sec - before.tv_sec > CLOCK_STEP_SECONDS + 1) return "clock_settime did not step";
    if (after.tv_sec - before.tv_sec > 1 || after.tv_sec < before.tv_sec) return "clock_settime did not step back";
    if (clock_settime(CLOCK_MONOTONIC, &target) != -1 || errno != EINVAL) return "clock_settime(CLOCK_MONOTONIC) is not EINVAL";
    struct timeval invalid = { before.tv_sec, 1000000 };
    if (settimeofday(&invalid, NULL) != -1 || errno != EINVAL) return "settimeofday with tv_usec 1000000 is not EINVAL";
    return NULL;
}

static const char *clock_adjust_failure(void) {
    struct timex state = { .modes = 0 };
    if (adjtimex(&state) != TIME_ERROR || !(state.status & STA_UNSYNC)) return "adjtimex: an unsynchronized clock is not TIME_ERROR";
    struct timespec before, after;
    clock_gettime(CLOCK_REALTIME, &before);
    struct timex step = { .modes = ADJ_SETOFFSET | ADJ_NANO, .time = { 5, 0 } };
    if (adjtimex(&step) < 0) return "ADJ_SETOFFSET";
    clock_gettime(CLOCK_REALTIME, &after);
    struct timex back = { .modes = ADJ_SETOFFSET | ADJ_NANO, .time = { -5, 0 } };
    adjtimex(&back);
    if (after.tv_sec - before.tv_sec < 5 || after.tv_sec - before.tv_sec > 6) return "ADJ_SETOFFSET did not step 5 s";
    struct timex slew = { .modes = ADJ_OFFSET_SINGLESHOT, .offset = 2000 }, read_back = { .modes = ADJ_OFFSET_SS_READ };
    if (adjtimex(&slew) < 0 || adjtimex(&read_back) < 0 || read_back.offset <= 0 || read_back.offset > 2000) return "adjtime slew";
    struct timex cancel = { .modes = ADJ_OFFSET_SINGLESHOT, .offset = 0 };
    adjtimex(&cancel);
    struct timex bad_tick = { .modes = ADJ_TICK, .tick = 20000 };
    if (adjtimex(&bad_tick) != -1 || errno != EINVAL) return "ADJ_TICK out of range is not EINVAL";
    if (clock_adjtime(CLOCK_MONOTONIC, &state) != -1 || errno != EOPNOTSUPP) return "clock_adjtime(CLOCK_MONOTONIC) is not EOPNOTSUPP";
    return NULL;
}

static long long clock_read_nanoseconds(clockid_t clock) {
    struct timespec value;
    clock_gettime(clock, &value);
    return value.tv_sec * 1000000000LL + value.tv_nsec;
}

/* Bracket the realtime read and use the shortest sample to avoid measuring a preemption between clock reads. */
static long long realtime_lead(long long *sample_time) {
    long long best_span = -1, lead = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        long long start = clock_read_nanoseconds(CLOCK_MONOTONIC);
        long long real = clock_read_nanoseconds(CLOCK_REALTIME);
        long long span = clock_read_nanoseconds(CLOCK_MONOTONIC) - start;
        if (best_span >= 0 && span >= best_span) continue;
        best_span = span;
        *sample_time = start + span / 2;
        lead = real - *sample_time;
    }
    return lead;
}

/* A 1000 us offset under STA_PLL is slewed off as phase >> (SHIFT_PLL + constant) per second, so it shrinks but stays. */
static const char *clock_phase_lock_failure(void) {
    struct timex lock = { .modes = ADJ_STATUS | ADJ_OFFSET, .status = STA_PLL, .offset = PLL_OFFSET_US }, read_back = { .modes = 0 };
    if (adjtimex(&lock) < 0) return "ADJ_STATUS STA_PLL with ADJ_OFFSET";
    sleep(1);
    adjtimex(&read_back);
    struct timex clear = { .modes = ADJ_OFFSET, .offset = 0 }, unlock = { .modes = ADJ_STATUS | ADJ_FREQUENCY, .status = 0, .freq = 0 };
    adjtimex(&clear);
    adjtimex(&unlock);
    if (!(read_back.status & STA_PLL)) return "STA_PLL does not read back";
    return read_back.offset > 0 && read_back.offset < PLL_OFFSET_US ? NULL : "the STA_PLL offset did not decay after 1 s";
}

/* ADJ_FREQUENCY makes CLOCK_REALTIME run faster than CLOCK_MONOTONIC by that many parts per million. */
static const char *clock_discipline_failure(void) {
    struct timex fast = { .modes = ADJ_FREQUENCY, .freq = DISCIPLINE_PPM << 16 }, normal = { .modes = ADJ_FREQUENCY, .freq = 0 };
    if (adjtimex(&fast) < 0) return "ADJ_FREQUENCY";
    long long started, ended;
    long long before = realtime_lead(&started);
    struct timespec wait = { 0, DISCIPLINE_WAIT_NS };
    nanosleep(&wait, NULL);
    long long gained = realtime_lead(&ended) - before;
    adjtimex(&normal);
    long long expected = (ended - started) * DISCIPLINE_PPM / 1000000;
    if (fast.freq != DISCIPLINE_PPM << 16) return "ADJ_FREQUENCY does not read back";
    if (gained * 100 < expected * DISCIPLINE_GAIN_MINIMUM_PERCENT || gained * 100 > expected * DISCIPLINE_GAIN_MAXIMUM_PERCENT)
        return "500 ppm did not gain 500 ppm of the elapsed time";
    return clock_phase_lock_failure();
}

static void test_clock(void) {
    const char *failure = clock_step_failure();
    if (!failure) failure = clock_adjust_failure();
    if (!failure) failure = clock_discipline_failure();
    report("CLOCK", failure == NULL, failure);
}

static int address_listed(struct ifaddrs *list, const char *name, const char *address) {
    for (struct ifaddrs *entry = list; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET || strcmp(entry->ifa_name, name) != 0) continue;
        char text[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &((struct sockaddr_in *)entry->ifa_addr)->sin_addr, text, sizeof(text));
        if (strcmp(text, address) == 0) return 1;
    }
    return 0;
}

/* glibc getifaddrs and if_nameindex both read RTM_GETLINK and RTM_GETADDR dumps. */
static const char *netlink_dump_failure(void) {
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0) return "getifaddrs failed";
    int listed = address_listed(list, "lo", "127.0.0.1") && address_listed(list, "eth0", "10.0.2.15");
    freeifaddrs(list);
    if (!listed) return "getifaddrs lacks lo 127.0.0.1 or eth0 10.0.2.15";
    struct if_nameindex *names = if_nameindex();
    if (!names) return "if_nameindex failed";
    int indexed = names[0].if_index == 1 && strcmp(names[0].if_name, "lo") == 0 && names[1].if_name && names[1].if_index == 2;
    if_freenameindex(names);
    return indexed ? NULL : "if_nameindex does not list lo as 1 and eth0 as 2";
}

static int set_interface_up(int socket_descriptor, const char *name, int up) {
    struct ifreq request;
    if (interface_ioctl(socket_descriptor, SIOCGIFFLAGS, name, &request) != 0) return -1;
    request.ifr_flags = up ? (request.ifr_flags | IFF_UP) : (request.ifr_flags & ~IFF_UP);
    return ioctl(socket_descriptor, SIOCSIFFLAGS, &request);
}

/* ── rtnetlink requests: RTM_NEWADDR/DELADDR, RTM_NEWROUTE/DELROUTE, RTM_NEWLINK ── */

typedef struct {
    struct nlmsghdr header;
    char            payload[NETLINK_PAYLOAD];
} netlink_request_t;

static void *request_begin(netlink_request_t *request, uint16_t type, uint16_t flags, size_t body_length) {
    memset(request, 0, sizeof(*request));
    request->header.nlmsg_len = NLMSG_LENGTH(body_length);
    request->header.nlmsg_type = type;
    request->header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
    return NLMSG_DATA(&request->header);
}

static void attribute_add(netlink_request_t *request, uint16_t type, const void *data, size_t length) {
    struct rtattr *attribute = (struct rtattr *)((char *)&request->header + NLMSG_ALIGN(request->header.nlmsg_len));
    attribute->rta_type = type;
    attribute->rta_len = RTA_LENGTH(length);
    memcpy(RTA_DATA(attribute), data, length);
    request->header.nlmsg_len = NLMSG_ALIGN(request->header.nlmsg_len) + RTA_ALIGN(attribute->rta_len);
}

/* Sends the request and returns the error of its NLMSG_ERROR acknowledgement: 0 or a negative errno. */
static int netlink_acknowledged(int netlink, netlink_request_t *request) {
    static char buffer[NETLINK_BUFFER];
    static uint32_t sequence;
    request->header.nlmsg_seq = ++sequence;
    if (send(netlink, request, request->header.nlmsg_len, 0) < 0) return -errno;
    for (;;) {
        ssize_t length = recv(netlink, buffer, sizeof(buffer), 0);
        if (length <= 0) return -EIO;
        for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; NLMSG_OK(header, length); header = NLMSG_NEXT(header, length))
            if (header->nlmsg_type == NLMSG_ERROR && header->nlmsg_seq == sequence) return ((struct nlmsgerr *)NLMSG_DATA(header))->error;
    }
}

static int address_request(int netlink, uint16_t type, uint16_t flags, const char *address_text) {
    netlink_request_t request;
    struct ifaddrmsg *message = request_begin(&request, type, flags, sizeof(*message));
    *message = (struct ifaddrmsg){ .ifa_family = AF_INET, .ifa_prefixlen = ETH0_PREFIX_LENGTH, .ifa_index = ETH0_INDEX };
    struct in_addr address = { inet_addr(address_text) };
    attribute_add(&request, IFA_LOCAL, &address, sizeof(address));
    attribute_add(&request, IFA_ADDRESS, &address, sizeof(address));
    return netlink_acknowledged(netlink, &request);
}

typedef struct {
    uint16_t    type;
    uint16_t    flags;
    const char *destination;
    uint8_t     prefix_length;
} route_change_t;

/* A route on eth0 through the QEMU gateway with the DHCP metric. */
static int route_request(int netlink, const route_change_t *change) {
    netlink_request_t request;
    struct rtmsg *message = request_begin(&request, change->type, change->flags, sizeof(*message));
    *message = (struct rtmsg){ .rtm_family = AF_INET, .rtm_dst_len = change->prefix_length, .rtm_table = RT_TABLE_MAIN,
                               .rtm_protocol = RTPROT_BOOT, .rtm_scope = RT_SCOPE_UNIVERSE, .rtm_type = RTN_UNICAST };
    struct in_addr destination = { inet_addr(change->destination) }, gateway = { inet_addr("10.0.2.2") };
    uint32_t interface_index = ETH0_INDEX, metric = DHCP_ROUTE_METRIC;
    if (change->prefix_length) attribute_add(&request, RTA_DST, &destination, sizeof(destination));
    attribute_add(&request, RTA_GATEWAY, &gateway, sizeof(gateway));
    attribute_add(&request, RTA_OIF, &interface_index, sizeof(interface_index));
    attribute_add(&request, RTA_PRIORITY, &metric, sizeof(metric));
    return netlink_acknowledged(netlink, &request);
}

static int link_request(int netlink, int up) {
    netlink_request_t request;
    struct ifinfomsg *message = request_begin(&request, RTM_NEWLINK, 0, sizeof(*message));
    *message = (struct ifinfomsg){ .ifi_family = AF_UNSPEC, .ifi_index = ETH0_INDEX, .ifi_flags = up ? IFF_UP : 0, .ifi_change = IFF_UP };
    return netlink_acknowledged(netlink, &request);
}

/* Removing eth0's address drops its routes as in Linux, so the default route is put back by RTM_NEWROUTE. */
static const char *netlink_address_failure(int netlink) {
    if (address_request(netlink, RTM_DELADDR, 0, "10.0.2.15") != 0) return "RTM_DELADDR eth0 10.0.2.15";
    if (address_request(netlink, RTM_DELADDR, 0, "10.0.2.15") != -EADDRNOTAVAIL) return "a second RTM_DELADDR is not EADDRNOTAVAIL";
    if (address_request(netlink, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "10.0.2.15") != 0) return "RTM_NEWADDR eth0 10.0.2.15";
    if (address_request(netlink, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "10.0.2.15") != -EEXIST) return "a second RTM_NEWADDR is not EEXIST";
    if (address_request(netlink, RTM_NEWADDR, NLM_F_CREATE, "10.0.2.99") != -EBUSY) return "a second IPv4 address is not EBUSY";
    route_change_t default_route = { RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE, "0.0.0.0", 0 };
    if (route_request(netlink, &default_route) != 0 || !default_route_present()) return "RTM_NEWROUTE default via 10.0.2.2";
    default_route.flags = NLM_F_CREATE | NLM_F_EXCL;
    return route_request(netlink, &default_route) == -EEXIST ? NULL : "an existing route with NLM_F_EXCL is not EEXIST";
}

static const char *netlink_route_failure(int netlink) {
    route_change_t test_route = { RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, TEST_NETWORK, 24 };
    if (route_request(netlink, &test_route) != 0) return "RTM_NEWROUTE 192.0.2.0/24";
    char text[FILE_TEXT_LIMIT * 4];
    int listed = read_text("/proc/net/route", text, sizeof(text)) > 0 && strstr(text, "eth0\t000200C0\t0202000A") != NULL;
    test_route.type = RTM_DELROUTE;
    test_route.flags = 0;
    if (route_request(netlink, &test_route) != 0) return "RTM_DELROUTE 192.0.2.0/24";
    if (!listed) return "/proc/net/route lacks the RTM_NEWROUTE route";
    return route_request(netlink, &test_route) == -ESRCH ? NULL : "a second RTM_DELROUTE is not ESRCH";
}

static const char *netlink_request_failure(void) {
    int netlink = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (netlink < 0) return "AF_NETLINK socket";
    const char *failure = netlink_address_failure(netlink);
    if (!failure) failure = netlink_route_failure(netlink);
    close(netlink);
    return failure;
}

/* Reads notifications until an RTM_NEWADDR for the interface index arrives or the wait ends. */
static int address_notification_seen(int netlink, int index) {
    static char buffer[NETLINK_BUFFER];
    struct pollfd wait = { netlink, POLLIN, 0 };
    while (poll(&wait, 1, NETLINK_WAIT_MS) == 1) {
        ssize_t length = recv(netlink, buffer, sizeof(buffer), 0);
        if (length <= 0) return 0;
        for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; NLMSG_OK(header, length); header = NLMSG_NEXT(header, length)) {
            struct ifaddrmsg *address = NLMSG_DATA(header);
            if (header->nlmsg_type == RTM_NEWADDR && (int)address->ifa_index == index) return 1;
        }
    }
    return 0;
}

static int interface_is_up(int socket_descriptor, const char *name) {
    struct ifreq request;
    return interface_ioctl(socket_descriptor, SIOCGIFFLAGS, name, &request) == 0 && (request.ifr_flags & IFF_UP);
}

/* Taking eth0 down (RTM_NEWLINK) and up (SIOCSIFFLAGS) restarts DHCP, which announces the address on RTMGRP_IPV4_IFADDR. */
static const char *netlink_notification_failure(void) {
    int netlink = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    struct sockaddr_nl local = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR };
    if (netlink < 0 || bind(netlink, (struct sockaddr *)&local, sizeof(local)) != 0) return "AF_NETLINK socket or bind";
    int control = socket(AF_INET, SOCK_DGRAM, 0);
    int down = link_request(netlink, 0) == 0 && !interface_is_up(control, "eth0");
    int up = down && set_interface_up(control, "eth0", 1) == 0;
    int seen = up && address_notification_seen(netlink, ETH0_INDEX);
    close(control);
    close(netlink);
    if (!down) return "RTM_NEWLINK did not take eth0 down";
    if (!up) return "SIOCSIFFLAGS up on eth0";
    return seen ? NULL : "no RTM_NEWADDR for eth0 after it came back up";
}

/* ── IPv6: ICMPv6, UDP and TCP over ::1, dual stack, SLAAC, rtnetlink ── */

static struct sockaddr_in6 address6_of(const char *text, int port) {
    struct sockaddr_in6 address = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
    inet_pton(AF_INET6, text, &address.sin6_addr);
    return address;
}

/* A raw ICMPv6 socket: the kernel fills the checksum (RFC 3542 3.1) and also hands back our own echo request on ::1. */
static int ping6(const char *destination_text, int sequence) {
    int socket_descriptor = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (socket_descriptor < 0) return 0;
    struct icmp6_hdr request = { .icmp6_type = ICMP6_ECHO_REQUEST };
    request.icmp6_id = htons(PING_IDENTIFIER);
    request.icmp6_seq = htons(sequence);
    struct sockaddr_in6 destination = address6_of(destination_text, 0);
    int replied = 0;
    if (sendto(socket_descriptor, &request, sizeof(request), 0, (struct sockaddr *)&destination, sizeof(destination)) > 0) {
        struct pollfd waiter = { .fd = socket_descriptor, .events = POLLIN };
        struct icmp6_hdr reply;
        while (!replied && poll(&waiter, 1, PING_TIMEOUT_MS) == 1) {
            if (recv(socket_descriptor, &reply, sizeof(reply), 0) < (ssize_t)sizeof(reply)) break;
            replied = reply.icmp6_type == ICMP6_ECHO_REPLY && reply.icmp6_id == htons(PING_IDENTIFIER) && reply.icmp6_seq == htons(sequence);
        }
    }
    close(socket_descriptor);
    return replied;
}

static const char *udp6_failure(void) {
    int receiver = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0), sender = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in6 address = address6_of("::1", 0), source;
    socklen_t length = sizeof(address);
    if (bind(receiver, (struct sockaddr *)&address, sizeof(address)) != 0) return "UDP bind [::1]:0";
    getsockname(receiver, (struct sockaddr *)&address, &length);
    const char message[] = "ocarina ipv6";
    char received[sizeof(message)] = { 0 };
    length = sizeof(source);
    int sent = sendto(sender, message, sizeof(message), 0, (struct sockaddr *)&address, sizeof(address)) == sizeof(message);
    int echoed = sent && recvfrom(receiver, received, sizeof(received), 0, (struct sockaddr *)&source, &length) == sizeof(message);
    close(receiver);
    close(sender);
    if (!echoed || memcmp(received, message, sizeof(message)) != 0) return "UDP datagram over ::1 lost or changed";
    return source.sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&source.sin6_addr) ? NULL : "UDP source is not [::1]";
}

static const char *tcp6_failure(void) {
    int listener = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0), client = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in6 address = address6_of("::", 0), peer;
    socklen_t length = sizeof(address);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(listener, 1) != 0) return "TCP listen on [::]";
    getsockname(listener, (struct sockaddr *)&address, &length);
    address.sin6_addr = in6addr_loopback;
    if (connect(client, (struct sockaddr *)&address, sizeof(address)) != 0) return "TCP connect [::1]";
    length = sizeof(peer);
    int server = accept4(listener, (struct sockaddr *)&peer, &length, SOCK_CLOEXEC);
    char received[4] = { 0 };
    int echoed = server >= 0 && send(client, "ping", 4, 0) == 4 && recv(server, received, 4, MSG_WAITALL) == 4;
    close(server);
    close(client);
    close(listener);
    if (!echoed || memcmp(received, "ping", 4) != 0) return "TCP stream over ::1 lost or changed";
    return peer.sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr) ? NULL : "accepted peer is not [::1]";
}

/* An IPv6 socket on [::] takes IPv4 as ::ffff:a.b.c.d and holds the IPv4 port; IPV6_V6ONLY leaves the port to IPv4. */
static const char *dual_stack_failure(void) {
    int dual = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0), sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in6 address = address6_of("::", 0), source;
    socklen_t length = sizeof(address);
    if (bind(dual, (struct sockaddr *)&address, sizeof(address)) != 0) return "UDP bind [::]:0";
    getsockname(dual, (struct sockaddr *)&address, &length);
    struct sockaddr_in target = address_of("127.0.0.1", ntohs(address.sin6_port));
    char byte = 0;
    length = sizeof(source);
    int received = sendto(sender, "x", 1, 0, (struct sockaddr *)&target, sizeof(target)) == 1 &&
                   recvfrom(dual, &byte, 1, 0, (struct sockaddr *)&source, &length) == 1;
    struct in6_addr mapped;
    inet_pton(AF_INET6, "::ffff:127.0.0.1", &mapped);
    close(sender);
    sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int conflict = bind(sender, (struct sockaddr *)&target, sizeof(target)) != 0 && errno == EADDRINUSE;
    close(sender);
    close(dual);
    if (!received || memcmp(&source.sin6_addr, &mapped, sizeof(mapped)) != 0) return "IPv4 datagram to a dual-stack socket is not from ::ffff:127.0.0.1";
    if (!conflict) return "IPv4 bind on a dual-stack socket's port is not EADDRINUSE";
    int only = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0), on = 1;
    sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    address = address6_of("::", 0);
    length = sizeof(address);
    setsockopt(only, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    if (bind(only, (struct sockaddr *)&address, sizeof(address)) != 0) return "IPV6_V6ONLY bind [::]:0";
    getsockname(only, (struct sockaddr *)&address, &length);
    target.sin_port = address.sin6_port;
    int shared = bind(sender, (struct sockaddr *)&target, sizeof(target)) == 0;
    int locked = setsockopt(only, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on)) != 0 && errno == EINVAL;
    close(sender);
    close(only);
    if (!shared) return "IPv4 bind on an IPV6_V6ONLY socket's port failed";
    return locked ? NULL : "IPV6_V6ONLY on a bound socket is not EINVAL";
}

/* RFC 4862 SLAAC from the slirp router advertisement for fec0::/64 (router solicitation, DAD, RFC 7217 identifier). */
static int slaac_address_listed(void) {
    for (int second = 0; second < DHCP_WAIT_SECONDS; second++) {
        struct ifaddrs *list = NULL;
        int found = 0;
        if (getifaddrs(&list) == 0)
            for (struct ifaddrs *entry = list; entry && !found; entry = entry->ifa_next) {
                if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET6 || strcmp(entry->ifa_name, "eth0") != 0) continue;
                const uint8_t *bytes = ((struct sockaddr_in6 *)entry->ifa_addr)->sin6_addr.s6_addr;
                found = bytes[0] == 0xFE && bytes[1] == 0xC0 && !memcmp(bytes + 2, "\0\0\0\0\0\0", 6);
            }
        freeifaddrs(list);
        if (found) return 1;
        sleep(1);
    }
    return 0;
}

static int address6_request(int netlink, uint16_t type, uint16_t flags) {
    netlink_request_t request;
    struct ifaddrmsg *message = request_begin(&request, type, flags, sizeof(*message));
    *message = (struct ifaddrmsg){ .ifa_family = AF_INET6, .ifa_prefixlen = 64, .ifa_index = ETH0_INDEX };
    struct in6_addr address;
    uint32_t address_flags = IFA_F_NODAD;
    inet_pton(AF_INET6, TEST_NETWORK6 "1", &address);
    attribute_add(&request, IFA_LOCAL, &address, sizeof(address));
    attribute_add(&request, IFA_FLAGS, &address_flags, sizeof(address_flags));
    return netlink_acknowledged(netlink, &request);
}

static int route6_request(int netlink, uint16_t type, uint16_t flags) {
    netlink_request_t request;
    struct rtmsg *message = request_begin(&request, type, flags, sizeof(*message));
    *message = (struct rtmsg){ .rtm_family = AF_INET6, .rtm_dst_len = 48, .rtm_table = RT_TABLE_MAIN, .rtm_protocol = RTPROT_BOOT,
                               .rtm_scope = RT_SCOPE_UNIVERSE, .rtm_type = RTN_UNICAST };
    struct in6_addr destination, gateway;
    uint32_t interface_index = ETH0_INDEX;
    inet_pton(AF_INET6, "2001:db8:1::", &destination);
    inet_pton(AF_INET6, "fe80::2", &gateway);
    attribute_add(&request, RTA_DST, &destination, sizeof(destination));
    attribute_add(&request, RTA_GATEWAY, &gateway, sizeof(gateway));
    attribute_add(&request, RTA_OIF, &interface_index, sizeof(interface_index));
    return netlink_acknowledged(netlink, &request);
}

static const char *netlink6_failure(void) {
    int netlink = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (netlink < 0) return "AF_NETLINK socket";
    char text[FILE_TEXT_LIMIT * 8];
    const char *failure = NULL;
    if (address6_request(netlink, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL) != 0) failure = "RTM_NEWADDR 2001:db8::1/64";
    else if (address6_request(netlink, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL) != -EEXIST) failure = "a second IPv6 RTM_NEWADDR is not EEXIST";
    else if (read_text("/proc/net/if_inet6", text, sizeof(text)) <= 0 || !strstr(text, "20010db8000000000000000000000001 02 40 00"))
        failure = "/proc/net/if_inet6 lacks 2001:db8::1/64 on eth0";
    else if (route6_request(netlink, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL) != 0) failure = "RTM_NEWROUTE 2001:db8:1::/48 via fe80::2";
    else if (read_text("/proc/net/ipv6_route", text, sizeof(text)) <= 0 || !strstr(text, "20010db8000100000000000000000000 30"))
        failure = "/proc/net/ipv6_route lacks 2001:db8:1::/48";
    else if (route6_request(netlink, RTM_DELROUTE, 0) != 0 || route6_request(netlink, RTM_DELROUTE, 0) != -ESRCH)
        failure = "RTM_DELROUTE 2001:db8:1::/48 twice is not 0, then ESRCH";
    else if (address6_request(netlink, RTM_DELADDR, 0) != 0 || address6_request(netlink, RTM_DELADDR, 0) != -EADDRNOTAVAIL)
        failure = "RTM_DELADDR 2001:db8::1 twice is not 0, then EADDRNOTAVAIL";
    close(netlink);
    return failure;
}

static void test_ipv6(void) {
    const char *failure = NULL;
    int unprivileged = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6);
    if (unprivileged >= 0) { close(unprivileged); failure = "SOCK_DGRAM ICMPv6 is not EACCES"; }
    else if (!ping6("::1", 1)) failure = "no echo reply from ::1";
    if (!failure) failure = udp6_failure();
    if (!failure) failure = tcp6_failure();
    if (!failure) failure = dual_stack_failure();
    if (!failure && !slaac_address_listed()) failure = "getifaddrs lacks a SLAAC fec0::/64 address on eth0";
    if (!failure && !ping6("fec0::2", 2)) failure = "no echo reply from the slirp router fec0::2";
    if (!failure) failure = netlink6_failure();
    report("IPV6", failure == NULL, failure);
}

static void test_netlink(void) {
    const char *failure = netlink_dump_failure();
    if (!failure) failure = netlink_request_failure();
    if (!failure) failure = netlink_notification_failure();
    report("NETLINK", failure == NULL, failure);
}

/* ── MAC address: SIOCSIFHWADDR, RTM_NEWLINK IFLA_ADDRESS, IFLA_PERM_ADDRESS ── */

static int hardware_address(int control, struct ifreq *request, const uint8_t *set) {
    memset(request, 0, sizeof(*request));
    strncpy(request->ifr_name, "eth0", IFNAMSIZ - 1);
    if (!set) return ioctl(control, SIOCGIFHWADDR, request);
    request->ifr_hwaddr.sa_family = ARPHRD_ETHER;
    memcpy(request->ifr_hwaddr.sa_data, set, ETH_ALEN);
    return ioctl(control, SIOCSIFHWADDR, request) == 0 ? 0 : -errno;
}

/* RTM_GETLINK for eth0: copies IFLA_PERM_ADDRESS out; 0 when present. */
static int permanent_address(int netlink, uint8_t *permanent) {
    static char buffer[NETLINK_BUFFER];
    netlink_request_t request;
    struct ifinfomsg *message = request_begin(&request, RTM_GETLINK, 0, sizeof(*message));
    *message = (struct ifinfomsg){ .ifi_family = AF_UNSPEC, .ifi_index = ETH0_INDEX };
    request.header.nlmsg_flags = NLM_F_REQUEST;
    if (send(netlink, &request, request.header.nlmsg_len, 0) < 0) return -1;
    ssize_t length = recv(netlink, buffer, sizeof(buffer), 0);
    for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; length > 0 && NLMSG_OK(header, length); header = NLMSG_NEXT(header, length)) {
        if (header->nlmsg_type != RTM_NEWLINK) continue;
        int attributes_length = (int)IFLA_PAYLOAD(header);
        for (struct rtattr *attribute = IFLA_RTA(NLMSG_DATA(header)); RTA_OK(attribute, attributes_length); attribute = RTA_NEXT(attribute, attributes_length))
            if (attribute->rta_type == IFLA_PERM_ADDRESS && RTA_PAYLOAD(attribute) == ETH_ALEN) { memcpy(permanent, RTA_DATA(attribute), ETH_ALEN); return 0; }
    }
    return -1;
}

static int link_address_request(int netlink, const uint8_t *address) {
    netlink_request_t request;
    struct ifinfomsg *message = request_begin(&request, RTM_NEWLINK, 0, sizeof(*message));
    *message = (struct ifinfomsg){ .ifi_family = AF_UNSPEC, .ifi_index = ETH0_INDEX };
    attribute_add(&request, IFLA_ADDRESS, address, ETH_ALEN);
    return netlink_acknowledged(netlink, &request);
}

/* A random locally administered unicast address, as NetworkManager's cloned-mac-address=random makes one. */
static void random_address(uint8_t *address) {
    if (getrandom(address, ETH_ALEN, 0) != ETH_ALEN) memset(address, 0x5A, ETH_ALEN);
    address[0] = (uint8_t)((address[0] & ~1) | 2);
}

static const char *mac_failure(int control, int netlink) {
    struct ifreq request;
    uint8_t original[ETH_ALEN], cloned[ETH_ALEN], permanent[ETH_ALEN], multicast[ETH_ALEN] = { 0x03, 0, 0, 0, 0, 1 };
    if (hardware_address(control, &request, NULL) != 0) return "SIOCGIFHWADDR eth0";
    memcpy(original, request.ifr_hwaddr.sa_data, ETH_ALEN);
    random_address(cloned);
    if (hardware_address(control, &request, multicast) != -EADDRNOTAVAIL) return "a multicast SIOCSIFHWADDR is not EADDRNOTAVAIL";
    if (hardware_address(control, &request, cloned) != 0) return "SIOCSIFHWADDR eth0 to a random address";
    if (hardware_address(control, &request, NULL) != 0 || memcmp(request.ifr_hwaddr.sa_data, cloned, ETH_ALEN) != 0)
        return "SIOCGIFHWADDR does not report the new address";
    if (permanent_address(netlink, permanent) != 0 || memcmp(permanent, original, ETH_ALEN) != 0) return "IFLA_PERM_ADDRESS is not the burned-in address";
    if (!ping("10.0.2.2", 3)) return "no echo reply from the gateway with the new address";
    if (link_address_request(netlink, original) != 0) return "RTM_NEWLINK IFLA_ADDRESS back to the burned-in address";
    if (hardware_address(control, &request, NULL) != 0 || memcmp(request.ifr_hwaddr.sa_data, original, ETH_ALEN) != 0)
        return "RTM_NEWLINK did not restore the address";
    return ping("10.0.2.2", 4) ? NULL : "no echo reply from the gateway after the restore";
}

static void test_mac(void) {
    int control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), netlink = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    const char *failure = control < 0 || netlink < 0 ? "sockets" : mac_failure(control, netlink);
    close(control);
    close(netlink);
    report("MAC", failure == NULL, failure);
}

/* ── Packet filter (ocarina_fw generic netlink family) and the "no network" process tag ── */

#define FIREWALL_FAMILY_NAME        "ocarina_fw"
#define FIREWALL_COMMAND_GET        1
#define FIREWALL_COMMAND_NEW_RULE   2
#define FIREWALL_COMMAND_DELETE_RULE 3
#define FIREWALL_COMMAND_SET_POLICY 4
#define FIREWALL_ATTRIBUTE_HOOK     1
#define FIREWALL_ATTRIBUTE_POLICY   2
#define FIREWALL_ATTRIBUTE_HANDLE   3
#define FIREWALL_ATTRIBUTE_POSITION 4
#define FIREWALL_ATTRIBUTE_INTERFACE 7
#define FIREWALL_ATTRIBUTE_VERDICT  15
#define FIREWALL_HOOKS              4
#define FIREWALL_LOCAL_IN           1
#define FIREWALL_ACCEPT             1
#define LOOPBACK_INDEX              1
#define BLOCKED_WAIT_MS             1500
#define PR_OCARINA_SET_NO_NETWORK   0x4F430001
#define PR_OCARINA_GET_NO_NETWORK   0x4F430002

typedef struct {
    int      policies[FIREWALL_HOOKS];
    uint32_t loopback_handle, loopback_position;
} firewall_view_t;

static void *generic_begin(netlink_request_t *request, uint16_t family, uint8_t command, uint16_t flags) {
    struct genlmsghdr *header = request_begin(request, family, flags, GENL_HDRLEN);
    header->cmd = command;
    header->version = 1;
    return header;
}

static uint32_t attribute_u32(const struct nlattr *attribute) {
    uint32_t value;
    memcpy(&value, (const char *)attribute + NLA_HDRLEN, sizeof(value));
    return value;
}

/* Calls visit for every attribute after the generic header of message. */
static void each_attribute(struct nlmsghdr *message, void (*visit)(const struct nlattr *, void *), void *context) {
    int remaining = (int)message->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
    const struct nlattr *attribute = (const struct nlattr *)((char *)NLMSG_DATA(message) + GENL_HDRLEN);
    while (remaining >= NLA_HDRLEN && attribute->nla_len >= NLA_HDRLEN && attribute->nla_len <= remaining) {
        visit(attribute, context);
        remaining -= NLA_ALIGN(attribute->nla_len);
        attribute = (const struct nlattr *)((const char *)attribute + NLA_ALIGN(attribute->nla_len));
    }
}

static void read_family_id(const struct nlattr *attribute, void *context) {
    if ((attribute->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_FAMILY_ID) memcpy(context, (const char *)attribute + NLA_HDRLEN, sizeof(uint16_t));
}

static uint16_t firewall_family(int netlink) {
    static char buffer[NETLINK_BUFFER];
    netlink_request_t request;
    generic_begin(&request, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 0);
    attribute_add(&request, CTRL_ATTR_FAMILY_NAME, FIREWALL_FAMILY_NAME, sizeof(FIREWALL_FAMILY_NAME));
    request.header.nlmsg_flags = NLM_F_REQUEST;
    if (send(netlink, &request, request.header.nlmsg_len, 0) < 0) return 0;
    ssize_t length = recv(netlink, buffer, sizeof(buffer), 0);
    uint16_t family = 0;
    struct nlmsghdr *header = (struct nlmsghdr *)buffer;
    if (length > 0 && NLMSG_OK(header, length) && header->nlmsg_type == GENL_ID_CTRL) each_attribute(header, read_family_id, &family);
    return family;
}

typedef struct { uint32_t hook, policy, handle, interface; int has_policy; } firewall_entry_t;

static void read_entry(const struct nlattr *attribute, void *context) {
    firewall_entry_t *entry = context;
    switch (attribute->nla_type & NLA_TYPE_MASK) {
    case FIREWALL_ATTRIBUTE_HOOK:      entry->hook = attribute_u32(attribute); break;
    case FIREWALL_ATTRIBUTE_POLICY:    entry->policy = attribute_u32(attribute); entry->has_policy = 1; break;
    case FIREWALL_ATTRIBUTE_HANDLE:    entry->handle = attribute_u32(attribute); break;
    case FIREWALL_ATTRIBUTE_INTERFACE: entry->interface = attribute_u32(attribute); break;
    default: break;
    }
}

/* Dumps every chain: the policies and the handle and position of the "accept loopback" input rule. */
static int firewall_dump(int netlink, uint16_t family, firewall_view_t *view) {
    static char buffer[NETLINK_BUFFER];
    netlink_request_t request;
    generic_begin(&request, family, FIREWALL_COMMAND_GET, NLM_F_DUMP);
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    if (send(netlink, &request, request.header.nlmsg_len, 0) < 0) return -1;
    uint32_t input_rules = 0;
    memset(view, 0xFF, sizeof(*view));
    for (;;) {
        ssize_t length = recv(netlink, buffer, sizeof(buffer), 0);
        if (length <= 0) return -1;
        for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; NLMSG_OK(header, length); header = NLMSG_NEXT(header, length)) {
            if (header->nlmsg_type == NLMSG_DONE) return 0;
            if (header->nlmsg_type != family) return -1;
            firewall_entry_t entry = { 0 };
            each_attribute(header, read_entry, &entry);
            if (entry.has_policy && entry.hook < FIREWALL_HOOKS) { view->policies[entry.hook] = (int)entry.policy; continue; }
            if (entry.hook != FIREWALL_LOCAL_IN) continue;
            if (entry.interface == LOOPBACK_INDEX) { view->loopback_handle = entry.handle; view->loopback_position = input_rules; }
            input_rules++;
        }
    }
}

static int loopback_rule_request(int netlink, uint16_t family, const firewall_view_t *view, int add) {
    netlink_request_t request;
    uint32_t hook = FIREWALL_LOCAL_IN, verdict = FIREWALL_ACCEPT, interface = LOOPBACK_INDEX;
    generic_begin(&request, family, add ? FIREWALL_COMMAND_NEW_RULE : FIREWALL_COMMAND_DELETE_RULE, 0);
    attribute_add(&request, FIREWALL_ATTRIBUTE_HOOK, &hook, sizeof(hook));
    if (!add) {
        attribute_add(&request, FIREWALL_ATTRIBUTE_HANDLE, &view->loopback_handle, sizeof(view->loopback_handle));
        return netlink_acknowledged(netlink, &request);
    }
    attribute_add(&request, FIREWALL_ATTRIBUTE_POSITION, &view->loopback_position, sizeof(view->loopback_position));
    attribute_add(&request, FIREWALL_ATTRIBUTE_INTERFACE, &interface, sizeof(interface));
    attribute_add(&request, FIREWALL_ATTRIBUTE_VERDICT, &verdict, sizeof(verdict));
    return netlink_acknowledged(netlink, &request);
}

/* A new loopback connection must not complete; returns the pending socket (closed by the caller). */
static int blocked_connect(uint16_t port) {
    int socket_descriptor = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in address = address_of("127.0.0.1", port);
    connect(socket_descriptor, (struct sockaddr *)&address, sizeof(address));
    struct pollfd waiter = { .fd = socket_descriptor, .events = POLLOUT };
    if (poll(&waiter, 1, BLOCKED_WAIT_MS) != 0) { close(socket_descriptor); return -1; }
    return socket_descriptor;
}

/* With the loopback rule gone, the default policy denies new inbound connections but keeps established ones. */
static const char *default_deny_failure(int netlink, uint16_t family, const firewall_view_t *view) {
    int client, server, listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = address_of("127.0.0.1", 0);
    socklen_t length = sizeof(address);
    if (connected_pair(&client, &server) != 0) return "loopback pair before the rule change";
    bind(listener, (struct sockaddr *)&address, sizeof(address));
    listen(listener, 4);
    getsockname(listener, (struct sockaddr *)&address, &length);
    const char *failure = NULL;
    char byte = 'f';
    if (loopback_rule_request(netlink, family, view, 0) != 0) failure = "deleting the loopback rule";
    int pending = failure ? -1 : blocked_connect(ntohs(address.sin_port));
    if (!failure && pending < 0) failure = "a new inbound connection passed the default deny policy";
    else if (!failure && (send(client, &byte, 1, 0) != 1 || recv(server, &byte, 1, 0) != 1)) failure = "an established connection was blocked";
    if (loopback_rule_request(netlink, family, view, 1) != 0 && !failure) failure = "restoring the loopback rule";
    int fresh = socket(AF_INET, SOCK_STREAM, 0);
    if (!failure && connect(fresh, (struct sockaddr *)&address, sizeof(address)) != 0) failure = "connect after restoring the loopback rule";
    close(fresh); close(pending); close(listener); close(client); close(server);
    return failure;
}

/* In a child: the tag is one-way and makes connect and sendto fail with EACCES. */
static int no_network_child(void) {
    if (prctl(PR_OCARINA_SET_NO_NETWORK, 0, 0, 0, 0) != -1 || errno != EINVAL) return 1;
    if (prctl(PR_OCARINA_SET_NO_NETWORK, 1, 0, 0, 0) != 0 || prctl(PR_OCARINA_GET_NO_NETWORK, 0, 0, 0, 0) != 1) return 2;
    int stream = socket(AF_INET, SOCK_STREAM, 0), datagram = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in address = address_of("127.0.0.1", REFUSED_PORT);
    struct sockaddr_in6 address6 = { .sin6_family = AF_INET6, .sin6_port = htons(DNS_PORT), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
    if (connect(stream, (struct sockaddr *)&address, sizeof(address)) != -1 || errno != EACCES) return 3;
    if (sendto(datagram, "x", 1, 0, (struct sockaddr *)&address6, sizeof(address6)) != -1 || errno != EACCES) return 4;
    return 0;
}

static const char *no_network_failure(void) {
    pid_t child = fork();
    if (child == 0) _exit(no_network_child());
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) return "fork for the no-network tag";
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return "the no-network tag did not block connect and sendto with EACCES";
    return prctl(PR_OCARINA_GET_NO_NETWORK, 0, 0, 0, 0) == 0 ? NULL : "the no-network tag leaked to the parent";
}

static void test_firewall(void) {
    int netlink = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    uint16_t family = netlink < 0 ? 0 : firewall_family(netlink);
    firewall_view_t view;
    const char *failure = NULL;
    if (!family) failure = "no ocarina_fw generic netlink family";
    else if (firewall_dump(netlink, family, &view) != 0) failure = "dumping the firewall chains";
    else if (view.policies[0] != 1 || view.policies[1] != 0 || view.policies[2] != 0 || view.policies[3] != 1) {
        static char detail[80];
        snprintf(detail, sizeof(detail), "default policies are %d %d %d %d, not 1 0 0 1",
                 view.policies[0], view.policies[1], view.policies[2], view.policies[3]);
        failure = detail;
    }
    else if (view.loopback_handle == UINT32_MAX) failure = "no input rule accepting loopback";
    if (!failure) failure = default_deny_failure(netlink, family, &view);
    if (!failure) failure = no_network_failure();
    close(netlink);
    printf("OCARINA-ABI-FIREWALL-%s%s%s\n", failure ? "FAIL" : "OK", failure ? ": " : "", failure ? failure : "");
    fflush(stdout);
}

int main(void) {
    test_dhcp();
    test_interface_ioctls();
    test_icmp();
    test_udp();
    test_dns();
    test_tcp();
    test_tcp_throughput();
    test_clock();
    test_ipv6();
    test_netlink();
    test_mac();
    test_firewall();
    return 0;
}
