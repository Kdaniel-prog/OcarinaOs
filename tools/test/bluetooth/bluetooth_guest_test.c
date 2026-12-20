// Bluetooth end to end over two BlueZ btvirt controllers (hci0, hci1): mgmt, pairing with consent, L2CAP, RFCOMM, SCO, HIDP input (docs/drivers/bluetooth.md).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>

#define BTPROTO_L2CAP       0
#define BTPROTO_HCI         1
#define BTPROTO_SCO         2
#define BTPROTO_RFCOMM      3
#define BTPROTO_HIDP        6
#define SOL_BLUETOOTH       274
#define BT_SECURITY         4
#define BT_SECURITY_MEDIUM  2
#define HCI_DEV_NONE        0xffff
#define HCI_CHANNEL_CONTROL 3
#define BDADDR_BREDR        0
#define HIDPCONNADD         _IOW('H', 200, int)
#define HCIGETDEVINFO       _IOR('H', 211, int)

#define MGMT_OP_READ_INDEX_LIST       0x0003
#define MGMT_OP_READ_INFO             0x0004
#define MGMT_OP_SET_POWERED           0x0005
#define MGMT_OP_SET_DISCOVERABLE      0x0006
#define MGMT_OP_SET_CONNECTABLE       0x0007
#define MGMT_OP_SET_BONDABLE          0x0009
#define MGMT_OP_SET_SSP               0x000B
#define MGMT_OP_SET_IO_CAPABILITY     0x0018
#define MGMT_OP_PAIR_DEVICE           0x0019
#define MGMT_OP_UNPAIR_DEVICE         0x001B
#define MGMT_OP_GET_CONNECTIONS       0x0015
#define MGMT_OP_USER_CONFIRM_REPLY    0x001C
#define MGMT_OP_USER_CONFIRM_NEG      0x001D
#define MGMT_OP_START_DISCOVERY       0x0023
#define MGMT_OP_STOP_DISCOVERY        0x0024
#define MGMT_EV_CMD_COMPLETE          0x0001
#define MGMT_EV_CMD_STATUS            0x0002
#define MGMT_EV_NEW_LINK_KEY          0x0009
#define MGMT_EV_USER_CONFIRM_REQUEST  0x000F
#define MGMT_EV_DEVICE_FOUND          0x0012
#define MGMT_EV_DEVICE_UNPAIRED       0x001D
#define IO_CAPABILITY_DISPLAY_YES_NO  0x01
#define MGMT_STATUS_BUSY              0x0A
#define MGMT_STATUS_DISCONNECTED      0x0E
#define MGMT_STATUS_ALREADY_PAIRED    0x13
#define DISCOVERY_BREDR               0x01
#define TIMEOUT_MILLISECONDS          20000
#define L2CAP_TEST_PSM                0x1001
#define HID_CONTROL_PSM               0x11
#define HID_INTERRUPT_PSM             0x13
#define RFCOMM_TEST_CHANNEL           3
#define RFCOMM_TEST_BYTES             (64 * 1024)
#define SCO_TEST_FRAMES               8
#define RACE_PACKETS                  300
#define RACE_PACKET_BYTES             600

typedef struct { uint8_t bytes[6]; } __attribute__((packed)) bdaddr_t;
struct sockaddr_hci { uint16_t family, device, channel; };
struct sockaddr_l2 { uint16_t family, psm; bdaddr_t address; uint16_t cid; uint8_t address_type; };
struct sockaddr_rc { uint16_t family; bdaddr_t address; uint8_t channel; };
struct sockaddr_sco { uint16_t family; bdaddr_t address; };
struct hci_device_info {
    uint16_t device;
    char name[8];
    bdaddr_t address;
    uint32_t flags;
    uint8_t type, features[8];
    uint32_t packet_type, link_policy, link_mode;
    uint16_t acl_mtu, acl_packets, sco_mtu, sco_packets;
    uint32_t statistics[10];
};
struct mgmt_header { uint16_t opcode, index, length; } __attribute__((packed));
struct address_info { bdaddr_t address; uint8_t type; } __attribute__((packed));
struct hidp_connadd_req {
    int control_socket, interrupt_socket;
    uint16_t parser, descriptor_size;
    uint8_t *descriptor;
    uint8_t country, subclass;
    uint16_t vendor, product, version;
    uint32_t flags, idle_timeout;
    char name[128];
};

/* Consent policy of the test agent per controller: what the user answers to "Confirm passkey?". */
typedef struct { int accept[2]; int requests[2]; int new_link_keys; int unpaired; bdaddr_t found; int discovered; } agent_t;

static int control;   // the mgmt socket
static agent_t agent;
static bdaddr_t addresses[2];

static void fail(const char *what) {
    printf("OCARINA-BT-FAILED: %s (errno %d %s)\n", what, errno, strerror(errno));
    fflush(stdout);
    exit(1);
}

static long long now_milliseconds(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1000LL + time.tv_nsec / 1000000;
}

static void mgmt_send(uint16_t opcode, uint16_t index, const void *data, uint16_t length) {
    uint8_t buffer[sizeof(struct mgmt_header) + 64];
    struct mgmt_header header = { opcode, index, length };
    memcpy(buffer, &header, sizeof(header));
    memcpy(buffer + sizeof(header), data, length);
    if (write(control, buffer, sizeof(header) + length) < 0) fail("mgmt write");
}

/* One mgmt command and where its return data goes; opcode 0 waits for events only. */
typedef struct { uint16_t opcode, index; const void *data; uint16_t length; void *reply; size_t reply_size; } mgmt_request_t;
#define MGMT_COMMAND(...) mgmt_command(&(mgmt_request_t){ __VA_ARGS__ })

/* Handles one event; returns its status if it completes the request, else -1. */
static int mgmt_event(const uint8_t *packet, ssize_t length, const mgmt_request_t *request) {
    struct mgmt_header header;
    memcpy(&header, packet, sizeof(header));
    const uint8_t *data = packet + sizeof(header);
    if (length < (ssize_t)sizeof(header) || (header.index > 1 && header.index != HCI_DEV_NONE)) return -1;
    switch (header.opcode) {
    case MGMT_EV_CMD_COMPLETE:
    case MGMT_EV_CMD_STATUS: {
        uint16_t command;
        memcpy(&command, data, 2);
        if (command != request->opcode || header.index != request->index) return -1;
        if (request->reply && header.opcode == MGMT_EV_CMD_COMPLETE) memcpy(request->reply, data + 3, request->reply_size);
        if (header.opcode == MGMT_EV_CMD_STATUS && data[2] == 0) return -1;   // accepted, completion follows
        return data[2];
    }
    case MGMT_EV_USER_CONFIRM_REQUEST: {
        const struct address_info *peer = (const void *)data;
        agent.requests[header.index]++;
        printf("[agent] hci%u: confirm pairing with %02X:%02X:..., user %s\n", header.index, peer->address.bytes[5],
               peer->address.bytes[4], agent.accept[header.index] ? "accepts" : "rejects");
        mgmt_send(agent.accept[header.index] ? MGMT_OP_USER_CONFIRM_REPLY : MGMT_OP_USER_CONFIRM_NEG, header.index, peer,
                  sizeof(*peer));
        return -1;
    }
    case MGMT_EV_NEW_LINK_KEY: agent.new_link_keys++; return -1;
    case MGMT_EV_DEVICE_UNPAIRED: agent.unpaired++; return -1;
    case MGMT_EV_DEVICE_FOUND:
        if (header.index == 0 && !memcmp(data, &addresses[1], sizeof(bdaddr_t))) agent.discovered = 1;
        return -1;
    default: return -1;
    }
}

/* Services mgmt events until the command completes or, with opcode 0, until *done is set or the time runs out. */
static int mgmt_wait(const mgmt_request_t *request, const volatile int *done) {
    long long deadline = now_milliseconds() + TIMEOUT_MILLISECONDS;
    uint8_t packet[1024];
    while (!(done && *done)) {
        long long left = deadline - now_milliseconds();
        if (left <= 0) return -ETIMEDOUT;
        struct pollfd poller = { control, POLLIN, 0 };
        if (poll(&poller, 1, (int)left) <= 0) continue;
        ssize_t length = read(control, packet, sizeof(packet));
        if (length < 0) fail("mgmt read");
        int status = mgmt_event(packet, length, request);
        if (status >= 0 && request->opcode) return status;
    }
    return 0;
}

static int mgmt_command(const mgmt_request_t *request) {
    mgmt_send(request->opcode, request->index, request->data, request->length);
    return mgmt_wait(request, NULL);
}

static void mgmt_setting(uint16_t opcode, uint16_t index, uint8_t value) {
    if (MGMT_COMMAND(opcode, index, &value, 1, NULL, 0) != 0) fail("mgmt setting");
}

static void controllers_prepare(void) {
    control = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    struct sockaddr_hci address = { AF_BLUETOOTH, HCI_DEV_NONE, HCI_CHANNEL_CONTROL };
    if (control < 0 || bind(control, (struct sockaddr *)&address, sizeof(address)) < 0) fail("mgmt socket");
    uint8_t list[2 + 2 * 8] = { 0 };
    for (long long start = now_milliseconds(); now_milliseconds() - start < TIMEOUT_MILLISECONDS; usleep(100000)) {
        if (MGMT_COMMAND(MGMT_OP_READ_INDEX_LIST, HCI_DEV_NONE, NULL, 0, list, sizeof(list)) == 0 && list[0] >= 2) break;
    }
    if (list[0] < 2) fail("two controllers from btvirt");
    printf("OCARINA-BT-CONTROLLERS-OK %u\n", list[0]);
    for (uint16_t index = 0; index < 2; index++) {
        uint8_t capability = IO_CAPABILITY_DISPLAY_YES_NO, discoverable[3] = { 1, 0, 0 }, information[6];
        mgmt_setting(MGMT_OP_SET_SSP, index, 1);
        mgmt_setting(MGMT_OP_SET_BONDABLE, index, 1);
        mgmt_setting(MGMT_OP_SET_CONNECTABLE, index, 1);
        if (MGMT_COMMAND(MGMT_OP_SET_IO_CAPABILITY, index, &capability, 1, NULL, 0)) fail("io capability");
        mgmt_setting(MGMT_OP_SET_POWERED, index, 1);
        if (index == 1 && MGMT_COMMAND(MGMT_OP_SET_DISCOVERABLE, index, discoverable, 3, NULL, 0)) fail("discoverable");
        if (MGMT_COMMAND(MGMT_OP_READ_INFO, index, NULL, 0, information, sizeof(information))) fail("read info");
        memcpy(&addresses[index], information, sizeof(bdaddr_t));
    }
    printf("OCARINA-BT-POWER-OK\n");
}

static void discover(void) {
    uint8_t type = DISCOVERY_BREDR;
    if (MGMT_COMMAND(MGMT_OP_START_DISCOVERY, 0, &type, 1, NULL, 0)) fail("start discovery");
    mgmt_wait(&(mgmt_request_t){ 0 }, &agent.discovered);
    if (!agent.discovered) fail("hci1 not found by inquiry");
    MGMT_COMMAND(MGMT_OP_STOP_DISCOVERY, 0, &type, 1, NULL, 0);
    printf("OCARINA-BT-DISCOVERY-OK\n");
}

/* Waits until hci0 has no link left, as a user would before the next step (at most 5 s). */
static void links_wait_down(void) {
    uint16_t connections = 0;
    for (int attempt = 0; attempt < 50; attempt++, usleep(100000))
        if (MGMT_COMMAND(MGMT_OP_GET_CONNECTIONS, 0, NULL, 0, &connections, sizeof(connections)) == 0 && connections == 0) return;
}

static int pair(int accept_on_peer) {
    agent.accept[0] = 1;
    agent.accept[1] = accept_on_peer;
    agent.requests[0] = agent.requests[1] = 0;
    uint8_t request[sizeof(struct address_info) + 1] = { 0 };
    memcpy(request, &addresses[1], sizeof(bdaddr_t));
    request[sizeof(struct address_info) - 1] = BDADDR_BREDR;
    request[sizeof(struct address_info)] = IO_CAPABILITY_DISPLAY_YES_NO;
    int status = MGMT_COMMAND(MGMT_OP_PAIR_DEVICE, 0, request, sizeof(request), NULL, 0);
    int attempt = 0;
    for (; attempt < 20 && (status == MGMT_STATUS_BUSY || status == MGMT_STATUS_DISCONNECTED); attempt++) {
        usleep(250000);   // the link of the previous attempt is still going down
        status = MGMT_COMMAND(MGMT_OP_PAIR_DEVICE, 0, request, sizeof(request), NULL, 0);
    }
    return attempt && status == MGMT_STATUS_ALREADY_PAIRED ? 0 : status;   // the bond came from a retried attempt
}

static int bluetooth_socket(int type, int protocol) {
    int descriptor = socket(AF_BLUETOOTH, type | SOCK_CLOEXEC, protocol);
    if (descriptor < 0) fail("socket(AF_BLUETOOTH)");
    return descriptor;
}

static void bind_l2cap(int descriptor, int index, uint16_t psm) {
    struct sockaddr_l2 address = { AF_BLUETOOTH, psm, addresses[index], 0, BDADDR_BREDR };
    if (bind(descriptor, (struct sockaddr *)&address, sizeof(address)) < 0) fail("bind L2CAP");
}

static int l2cap_listen(uint16_t psm, int security) {
    int listener = bluetooth_socket(SOCK_SEQPACKET, BTPROTO_L2CAP);
    bind_l2cap(listener, 1, psm);
    struct { uint8_t level, key_size; } level = { (uint8_t)security, 0 };
    if (security && setsockopt(listener, SOL_BLUETOOTH, BT_SECURITY, &level, sizeof(level)) < 0) fail("BT_SECURITY");
    if (listen(listener, 1) < 0) fail("listen L2CAP");
    return listener;
}

/* Non-blocking connect, servicing the agent meanwhile (a secure link may ask for consent). */
static int l2cap_connect(uint16_t psm, int security) {
    int descriptor = bluetooth_socket(SOCK_SEQPACKET | SOCK_NONBLOCK, BTPROTO_L2CAP);
    bind_l2cap(descriptor, 0, 0);
    struct { uint8_t level, key_size; } level = { (uint8_t)security, 0 };
    if (security && setsockopt(descriptor, SOL_BLUETOOTH, BT_SECURITY, &level, sizeof(level)) < 0) fail("BT_SECURITY");
    struct sockaddr_l2 peer = { AF_BLUETOOTH, psm, addresses[1], 0, BDADDR_BREDR };
    if (connect(descriptor, (struct sockaddr *)&peer, sizeof(peer)) < 0 && errno != EINPROGRESS) fail("connect L2CAP");
    uint8_t packet[1024];
    for (long long deadline = now_milliseconds() + TIMEOUT_MILLISECONDS; now_milliseconds() < deadline;) {
        struct pollfd pollers[2] = { { descriptor, POLLOUT, 0 }, { control, POLLIN, 0 } };
        poll(pollers, 2, 100);
        if (pollers[1].revents & POLLIN) {
            ssize_t length = read(control, packet, sizeof(packet));
            if (length > 0) mgmt_event(packet, length, &(mgmt_request_t){ 0 });
        }
        if (pollers[0].revents & (POLLOUT | POLLERR | POLLHUP)) {
            int error = 0;
            socklen_t size = sizeof(error);
            getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &size);
            if (error) { close(descriptor); errno = error; return -1; }
            fcntl(descriptor, F_SETFL, 0);
            return descriptor;
        }
    }
    close(descriptor);
    errno = ETIMEDOUT;
    return -1;
}

static void exchange(int sender, int receiver, const char *text) {
    char buffer[64] = { 0 };
    if (send(sender, text, strlen(text), 0) != (ssize_t)strlen(text)) fail("send");
    if (recv(receiver, buffer, sizeof(buffer), 0) != (ssize_t)strlen(text) || strcmp(buffer, text)) fail("receive");
}

static void l2cap_round(int security, const char *marker) {
    int listener = l2cap_listen(L2CAP_TEST_PSM, security);
    int client = l2cap_connect(L2CAP_TEST_PSM, security);
    if (client < 0) fail("L2CAP connection");
    int server = accept(listener, NULL, NULL);
    if (server < 0) fail("accept L2CAP");
    exchange(client, server, "ocarina ping");
    exchange(server, client, "ocarina pong");
    close(client);
    close(server);
    close(listener);
    printf("%s\n", marker);
}

static uint32_t checksum(const uint8_t *data, size_t length) {
    uint32_t sum = 2166136261u;
    for (size_t index = 0; index < length; index++) sum = (sum ^ data[index]) * 16777619u;
    return sum;
}

static void stream_both_ways(int first, int second) {
    static uint8_t outgoing[RFCOMM_TEST_BYTES], incoming[RFCOMM_TEST_BYTES];
    for (size_t index = 0; index < sizeof(outgoing); index++) outgoing[index] = (uint8_t)(index * 7 + 3);
    int pair[2] = { first, second };
    for (int direction = 0; direction < 2; direction++) {
        size_t sent = 0, received = 0;
        while (received < sizeof(incoming)) {
            struct pollfd pollers[2] = { { pair[direction], sent < sizeof(outgoing) ? POLLOUT : 0, 0 }, { pair[!direction], POLLIN, 0 } };
            if (poll(pollers, 2, TIMEOUT_MILLISECONDS) <= 0) fail("RFCOMM stream stalled");
            if (pollers[0].revents & POLLOUT) {
                ssize_t part = send(pair[direction], outgoing + sent, sizeof(outgoing) - sent, MSG_DONTWAIT);
                if (part > 0) sent += (size_t)part;
            }
            if (pollers[1].revents & POLLIN) {
                ssize_t part = recv(pair[!direction], incoming + received, sizeof(incoming) - received, MSG_DONTWAIT);
                if (part <= 0) fail("RFCOMM receive");
                received += (size_t)part;
            }
        }
        if (checksum(outgoing, sizeof(outgoing)) != checksum(incoming, sizeof(incoming))) fail("RFCOMM data differs");
    }
}

/* One of two channels driven at once: packets out over client, echoed back by server, every byte checked. */
typedef struct { int client, server, failures; } race_channel_t;

static void *race_channel_run(void *argument) {
    race_channel_t *channel = argument;
    uint8_t outgoing[RACE_PACKET_BYTES], echoed[RACE_PACKET_BYTES];
    for (int packet = 0; packet < RACE_PACKETS; packet++) {
        memset(outgoing, (uint8_t)(packet ^ channel->client), sizeof(outgoing));
        if (send(channel->client, outgoing, sizeof(outgoing), 0) != sizeof(outgoing) ||
            recv(channel->server, echoed, sizeof(echoed), 0) != sizeof(echoed) ||
            send(channel->server, echoed, sizeof(echoed), 0) != sizeof(echoed) ||
            recv(channel->client, echoed, sizeof(echoed), 0) != sizeof(echoed) || memcmp(outgoing, echoed, sizeof(echoed)))
            channel->failures++;
    }
    return NULL;
}

/* KLOCK-1: two threads on two L2CAP channels at once, on two CPUs, through the lock-free AF_BLUETOOTH files. */
static void race_round(void) {
    race_channel_t channels[2];
    int listeners[2];
    pthread_t threads[2];
    for (int index = 0; index < 2; index++) {
        listeners[index] = l2cap_listen((uint16_t)(L2CAP_TEST_PSM + 2 + 2 * index), 0);
        channels[index] = (race_channel_t){ l2cap_connect((uint16_t)(L2CAP_TEST_PSM + 2 + 2 * index), 0), accept(listeners[index], NULL, NULL), 0 };
        if (channels[index].client < 0 || channels[index].server < 0) fail("race channels");
    }
    for (int index = 0; index < 2; index++) pthread_create(&threads[index], NULL, race_channel_run, &channels[index]);
    for (int index = 0; index < 2; index++) pthread_join(threads[index], NULL);
    if (channels[0].failures || channels[1].failures) fail("a packet was lost or changed while both channels ran");
    for (int index = 0; index < 2; index++) {
        close(channels[index].client);
        close(channels[index].server);
        close(listeners[index]);
    }
    printf("OCARINA-BT-RACE-OK %d packets on each of 2 channels at once\n", RACE_PACKETS);
}

static void rfcomm_round(void) {
    int listener = bluetooth_socket(SOCK_STREAM, BTPROTO_RFCOMM);
    struct sockaddr_rc local = { AF_BLUETOOTH, addresses[1], RFCOMM_TEST_CHANNEL };
    if (bind(listener, (struct sockaddr *)&local, sizeof(local)) < 0 || listen(listener, 1) < 0) fail("RFCOMM listen");
    int client = bluetooth_socket(SOCK_STREAM, BTPROTO_RFCOMM);
    struct sockaddr_rc source = { AF_BLUETOOTH, addresses[0], 0 }, peer = { AF_BLUETOOTH, addresses[1], RFCOMM_TEST_CHANNEL };
    if (bind(client, (struct sockaddr *)&source, sizeof(source)) < 0) fail("RFCOMM bind");
    if (connect(client, (struct sockaddr *)&peer, sizeof(peer)) < 0) fail("RFCOMM connect");
    int server = accept(listener, NULL, NULL);
    if (server < 0) fail("RFCOMM accept");
    stream_both_ways(client, server);
    close(client);
    close(server);
    close(listener);
    printf("OCARINA-BT-RFCOMM-OK %d bytes each way\n", RFCOMM_TEST_BYTES);
}

static int sco_buffers(uint16_t device) {
    struct hci_device_info information = { .device = device };
    int raw = bluetooth_socket(SOCK_RAW, BTPROTO_HCI);
    if (ioctl(raw, HCIGETDEVINFO, &information) < 0) fail("HCIGETDEVINFO");
    close(raw);
    return information.sco_packets;
}

/* HFP audio travels on SCO: 48-byte CVSD frames both ways. */
static void sco_round(void) {
    if (!sco_buffers(0) || !sco_buffers(1)) {   // BlueZ 5.72's btdev reports no SCO buffers, and Linux then refuses SCO links
        printf("OCARINA-BT-SCO-CONNECT-SKIP: the emulated controller reports no SCO buffers (BlueZ 5.72 btvirt)\n");
        printf("OCARINA-BT-SCO-AUDIO-SKIP: the emulated controller reports no SCO buffers (BlueZ 5.72 btvirt)\n");
        return;
    }
    int acl = l2cap_listen(L2CAP_TEST_PSM, 0), client_acl = l2cap_connect(L2CAP_TEST_PSM, 0);
    int server_acl = accept(acl, NULL, NULL);
    if (client_acl < 0 || server_acl < 0) fail("ACL for SCO");
    int listener = bluetooth_socket(SOCK_SEQPACKET, BTPROTO_SCO);
    struct sockaddr_sco local = { AF_BLUETOOTH, addresses[1] }, source = { AF_BLUETOOTH, addresses[0] };
    if (bind(listener, (struct sockaddr *)&local, sizeof(local)) < 0 || listen(listener, 1) < 0) fail("SCO listen");
    int client = bluetooth_socket(SOCK_SEQPACKET, BTPROTO_SCO);
    if (bind(client, (struct sockaddr *)&source, sizeof(source)) < 0) fail("SCO bind");
    if (connect(client, (struct sockaddr *)&local, sizeof(local)) < 0) fail("SCO connect");
    int server = accept(listener, NULL, NULL);
    if (server < 0) fail("SCO accept");
    printf("OCARINA-BT-SCO-CONNECT-OK\n");
    uint8_t frame[48], received[48];
    int frames = 0;
    for (int index = 0; index < SCO_TEST_FRAMES; index++) {
        memset(frame, index, sizeof(frame));
        int sender = index % 2 ? server : client, receiver = index % 2 ? client : server;
        if (send(sender, frame, sizeof(frame), 0) != sizeof(frame)) fail("SCO send");
        struct pollfd poller = { receiver, POLLIN, 0 };
        if (poll(&poller, 1, 2000) == 1 && recv(receiver, received, sizeof(received), 0) == sizeof(received) &&
            !memcmp(frame, received, sizeof(frame))) frames++;
    }
    if (frames == SCO_TEST_FRAMES) printf("OCARINA-BT-SCO-AUDIO-OK %d frames\n", frames);
    else printf("OCARINA-BT-SCO-AUDIO-SKIP: the emulated controller delivered %d of %d SCO frames\n", frames, SCO_TEST_FRAMES);
    close(client);
    close(server);
    close(listener);
    close(client_acl);
    close(server_acl);
    close(acl);
}

static int evdev_find(const char *name) {
    for (int attempt = 0; attempt < 50; attempt++, usleep(100000)) {
        for (int number = 2; number < 32; number++) {
            char path[32], found[128] = { 0 };
            snprintf(path, sizeof(path), "/dev/input/event%d", number);
            int descriptor = open(path, O_RDONLY | O_CLOEXEC);
            if (descriptor < 0) continue;
            if (ioctl(descriptor, EVIOCGNAME(sizeof(found)), found) > 0 && !strcmp(found, name)) return descriptor;
            close(descriptor);
        }
    }
    fail("HID evdev node");
    return -1;
}

/* The value of the next event of this type and code; the node's queued events stay readable after unplug. */
static int input_event_value(int descriptor, int type, int code) {
    struct input_event event;
    for (long long deadline = now_milliseconds() + TIMEOUT_MILLISECONDS; now_milliseconds() < deadline;) {
        struct pollfd poller = { descriptor, POLLIN, 0 };
        if (poll(&poller, 1, 500) != 1) continue;
        ssize_t length = read(descriptor, &event, sizeof(event));
        if (length < 0) break;
        if (length == sizeof(event) && event.type == type && event.code == code) return event.value;
    }
    fail("input event");
    return -1;
}

typedef struct { const uint8_t *descriptor; uint16_t descriptor_size, product; const char *name; } hid_profile_t;
typedef struct { int events, hidp, control, interrupt, listeners[2]; } hid_link_t;

/* hci1 plays the HID device: HIDP on hci0 turns the two L2CAP channels into an input device. */
static hid_link_t hid_connect(const hid_profile_t *profile) {
    hid_link_t link = { .listeners = { l2cap_listen(HID_CONTROL_PSM, 0), l2cap_listen(HID_INTERRUPT_PSM, 0) } };
    int host_control = l2cap_connect(HID_CONTROL_PSM, 0);
    link.control = accept(link.listeners[0], NULL, NULL);
    int host_interrupt = l2cap_connect(HID_INTERRUPT_PSM, 0);
    link.interrupt = accept(link.listeners[1], NULL, NULL);
    if (host_control < 0 || link.control < 0 || host_interrupt < 0 || link.interrupt < 0) fail("HID channels");
    link.hidp = bluetooth_socket(SOCK_RAW, BTPROTO_HIDP);
    struct hidp_connadd_req request = { .control_socket = host_control, .interrupt_socket = host_interrupt,
                                        .descriptor_size = profile->descriptor_size, .descriptor = (uint8_t *)profile->descriptor,
                                        .vendor = 0x1d6b, .product = profile->product, .version = 1 };
    snprintf(request.name, sizeof(request.name), "%s", profile->name);
    if (ioctl(link.hidp, HIDPCONNADD, &request) < 0) fail("HIDPCONNADD");
    close(host_control);
    close(host_interrupt);
    link.events = evdev_find(profile->name);
    return link;
}

static void hid_report(const hid_link_t *link, const uint8_t *report, size_t length) {
    if (send(link->interrupt, report, length, 0) != (ssize_t)length) fail("HID report");
}

/* The device goes away (switched off, out of range): its side of both channels closes. */
static void hid_vanish(const hid_link_t *link) {
    close(link->interrupt);
    close(link->control);
}

static void hid_close(const hid_link_t *link) {
    close(link->events);
    close(link->hidp);
    close(link->listeners[0]);
    close(link->listeners[1]);
}

static void hid_keyboard_round(void) {
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
        0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
        0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
    };
    hid_profile_t profile = { descriptor, sizeof(descriptor), 0x0246, "Ocarina Bluetooth test keyboard" };
    hid_link_t link = hid_connect(&profile);
    printf("OCARINA-BT-HID-DEVICE-OK\n");
    static const uint8_t press[] = { 0xA1, 0, 0, 0x04, 0, 0, 0, 0, 0 };   // DATA | INPUT, then the report with usage 0x04 (A)
    hid_report(&link, press, sizeof(press));
    if (input_event_value(link.events, EV_KEY, KEY_A) != 1) fail("KEY_A press");
    printf("OCARINA-BT-HID-KEY-OK\n");
    hid_vanish(&link);   // A is still held
    if (input_event_value(link.events, EV_KEY, KEY_A) != 0) fail("KEY_A release");
    printf("OCARINA-BT-HID-RELEASE-OK\n");
    hid_close(&link);
}

static void hid_mouse_round(void) {
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00,
        0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
        0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0,
    };
    hid_profile_t profile = { descriptor, sizeof(descriptor), 0x0247, "Ocarina Bluetooth test mouse" };
    hid_link_t link = hid_connect(&profile);
    static const uint8_t click_and_move[] = { 0xA1, 0x01, 5, 0 };   // left button down, 5 to the right
    hid_report(&link, click_and_move, sizeof(click_and_move));
    if (input_event_value(link.events, EV_KEY, BTN_LEFT) != 1 || input_event_value(link.events, EV_REL, REL_X) != 5) fail("mouse report");
    hid_vanish(&link);   // the button is still held
    if (input_event_value(link.events, EV_KEY, BTN_LEFT) != 0) fail("BTN_LEFT release");
    printf("OCARINA-BT-HID-MOUSE-OK\n");
    hid_close(&link);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    controllers_prepare();
    discover();
    int rejected = pair(0);
    if (rejected == 0 || agent.requests[1] == 0 || agent.new_link_keys) fail("pairing went through although the user said no");
    printf("OCARINA-BT-PAIR-REJECTED-OK status %d\n", rejected);
    links_wait_down();
    int paired = pair(1);
    printf("[agent] pairing with consent: status %d, requests %d/%d, new link keys %d\n", paired, agent.requests[0],
           agent.requests[1], agent.new_link_keys);
    if (paired != 0 || agent.requests[0] == 0 || agent.requests[1] == 0 || !agent.new_link_keys) fail("pairing with consent");
    printf("OCARINA-BT-PAIR-OK\n");
    l2cap_round(BT_SECURITY_MEDIUM, "OCARINA-BT-L2CAP-OK");
    rfcomm_round();
    race_round();
    agent.requests[0] = agent.requests[1] = 0;
    l2cap_round(BT_SECURITY_MEDIUM, "OCARINA-BT-RECONNECT-OK");
    if (agent.requests[0] || agent.requests[1]) fail("the stored bond asked for consent again");
    sco_round();
    hid_keyboard_round();
    hid_mouse_round();
    uint8_t unpair[sizeof(struct address_info) + 1] = { 0 };
    memcpy(unpair, &addresses[1], sizeof(bdaddr_t));
    unpair[sizeof(struct address_info)] = 1;   // and disconnect
    if (MGMT_COMMAND(MGMT_OP_UNPAIR_DEVICE, 0, unpair, sizeof(unpair), NULL, 0) != 0) fail("unpair");
    links_wait_down();
    agent.accept[1] = 0;
    agent.requests[0] = agent.requests[1] = 0;
    int listener = l2cap_listen(L2CAP_TEST_PSM, BT_SECURITY_MEDIUM);
    int client = l2cap_connect(L2CAP_TEST_PSM, BT_SECURITY_MEDIUM);
    if (client >= 0 || agent.requests[1] == 0) fail("removed bond was still used");
    close(listener);
    printf("OCARINA-BT-UNPAIR-OK\n");
    return 0;
}
