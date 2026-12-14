/* kernel/net/core/dhcp.c — DHCP client state machine per interface (RFC 2131), options (RFC 2132, RFC 3442) (see docs/drivers/network.md, "DHCP"). */
#include "dhcp.h"
#include "network_timer.h"
#include "route.h"
#include "neighbour.h"
#include "udp/udp.h"
#include "platform/serial.h"
#include "vfs/vfs.h"
#include "vfs/dentry.h"
#include "../../kernel/mm/heap.h"

#define DHCP_SERVER_PORT        67
#define DHCP_CLIENT_PORT        68
#define DHCP_MAGIC_COOKIE       0x63825363u
#define DHCP_OPTIONS_OFFSET     240
#define DHCP_OPTIONS_SPACE      312
#define BOOTP_REQUEST           1
#define BOOTP_REPLY             2
#define BOOTP_FLAG_BROADCAST    0x8000
#define DHCP_DISCOVER  1
#define DHCP_OFFER     2
#define DHCP_REQUEST   3
#define DHCP_ACK       5
#define DHCP_NAK       6
#define DHCP_RELEASE   7
#define OPTION_PAD                 0
#define OPTION_SUBNET_MASK         1
#define OPTION_ROUTER              3
#define OPTION_DNS_SERVER          6
#define OPTION_HOST_NAME           12
#define OPTION_DOMAIN_NAME         15
#define OPTION_INTERFACE_MTU       26
#define OPTION_NTP_SERVER          42
#define OPTION_REQUESTED_ADDRESS   50
#define OPTION_LEASE_TIME          51
#define OPTION_MESSAGE_TYPE        53
#define OPTION_SERVER_IDENTIFIER   54
#define OPTION_PARAMETER_LIST      55
#define OPTION_MAXIMUM_SIZE        57
#define OPTION_RENEWAL_TIME        58
#define OPTION_REBINDING_TIME      59
#define OPTION_CLIENT_IDENTIFIER   61
#define OPTION_CLASSLESS_ROUTES    121
#define OPTION_END                 255
#define LEASE_SERVERS_MAXIMUM      3
#define LEASE_ROUTES_MAXIMUM       8
#define DOMAIN_NAME_MAXIMUM        64
#define RETRANSMIT_FIRST           4000
#define RETRANSMIT_LAST            64000
#define REQUEST_ATTEMPTS           4
#define RENEW_RETRANSMIT_MINIMUM   60000
#define RESOLVER_CONFIGURATION     "/etc/resolv.conf"
#define NTP_DIRECTORY              "/run/systemd/timesyncd.conf.d"
#define NTP_CONFIGURATION          NTP_DIRECTORY "/ocarina-dhcp.conf"

typedef enum {
    DHCP_STATE_STOPPED, DHCP_STATE_SELECTING, DHCP_STATE_REQUESTING, DHCP_STATE_BOUND,
    DHCP_STATE_RENEWING, DHCP_STATE_REBINDING, DHCP_STATE_REBOOTING,
} dhcp_state_t;

typedef struct __attribute__((packed)) {
    uint8_t  operation, hardware_type, hardware_length, hops;
    uint32_t transaction_id;
    uint16_t seconds, flags;
    ip4_t    client_address, your_address, server_address, relay_address;
    uint8_t  client_hardware_address[16];
    uint8_t  server_name[64];
    uint8_t  boot_file[128];
    uint32_t magic_cookie;
    uint8_t  options[DHCP_OPTIONS_SPACE];
} dhcp_message_t;

typedef struct { ip4_t destination; uint8_t prefix_length; ip4_t gateway; } lease_route_t;

typedef struct {
    ip4_t         address;
    ip4_t         server;
    uint8_t       prefix_length;
    ip4_t         router;
    ip4_t         dns_servers[LEASE_SERVERS_MAXIMUM];
    int           dns_count;
    ip4_t         ntp_servers[LEASE_SERVERS_MAXIMUM];
    int           ntp_count;
    char          domain_name[DOMAIN_NAME_MAXIMUM];
    uint16_t      mtu;
    uint32_t      lease_time, renewal_time, rebinding_time;
    lease_route_t routes[LEASE_ROUTES_MAXIMUM];
    int           route_count;
} dhcp_lease_t;

typedef struct dhcp_client {
    network_interface_t *interface;
    udp_socket_t        *socket;
    dhcp_state_t         state;
    uint32_t             transaction_id;
    uint32_t             attempts;
    uint64_t             started;
    network_timer_t      retransmit_timer, renewal_timer, rebinding_timer, expiry_timer;
    dhcp_lease_t         offer;
    dhcp_lease_t         lease;
    int                  has_lease;
    uint64_t             lease_expires;
    void               (*observer)(struct dhcp_client *client, const dhcp_message_t *sent);   /* self-test hook */
} dhcp_client_t;

static void dhcp_send(dhcp_client_t *client, uint8_t type);
static void dhcp_enter_selecting(dhcp_client_t *client);
static void enter_state(dhcp_client_t *client, dhcp_state_t state);

static void log_prefix(const dhcp_client_t *client) {
    serial_puts("[DHCP] "); serial_puts(client->interface->name);
    serial_puts(" ("); serial_puts(client->interface->driver_name); serial_puts("): ");
}

/* Linux interface registry membership decides whether the lease configures the whole system (resolver, NTP). */
static int interface_is_registered(const network_interface_t *interface) {
    return network_interface_find(interface->index) == interface;
}

static uint64_t randomized(uint64_t milliseconds) {
    // RFC 2131 4.1: randomize each retransmission delay by -1..+1 seconds.
    return milliseconds - 1000 + network_random() % 2001;
}

static void write_file_atomically(const char *path, const char *temporary_path, const char *text, uint32_t length) {
    vfs_unlink(temporary_path, 0);
    dentry_t *file;
    if (vfs_create(temporary_path, VFS_TYPE_REG | 0644, &file) < 0) return;
    int written = vfs_write(file->vnode, text, 0, length) == (int64_t)length;
    dentry_release(file);
    if (written) vfs_rename(temporary_path, path);
    else vfs_unlink(temporary_path, 0);
}

static uint32_t append_text(char *buffer, uint32_t used, uint32_t capacity, const char *text) {
    while (*text && used + 1 < capacity) buffer[used++] = *text++;
    buffer[used] = '\0';
    return used;
}

static uint32_t append_address(char *buffer, uint32_t used, uint32_t capacity, ip4_t address) {
    uint32_t host = ntohl(address);
    for (int octet = 3; octet >= 0; octet--) {
        char digits[4];
        uint32_t value = (host >> (octet * 8)) & 0xFF, count = 0;
        do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
        while (count && used + 1 < capacity) buffer[used++] = digits[--count];
        if (octet && used + 1 < capacity) buffer[used++] = '.';
    }
    buffer[used] = '\0';
    return used;
}

/* /etc/resolv.conf and the systemd-timesyncd drop-in follow the lease (temporary file + rename, so readers never see half a file). */
static void write_system_configuration(const dhcp_lease_t *lease) {
    char text[512];
    uint32_t used = append_text(text, 0, sizeof(text), "# generated by the OcarinaOs DHCP client\n");
    if (lease->domain_name[0]) {
        used = append_text(text, used, sizeof(text), "search ");
        used = append_text(text, used, sizeof(text), lease->domain_name);
        used = append_text(text, used, sizeof(text), "\n");
    }
    for (int server = 0; server < lease->dns_count; server++) {
        used = append_text(text, used, sizeof(text), "nameserver ");
        used = append_address(text, used, sizeof(text), lease->dns_servers[server]);
        used = append_text(text, used, sizeof(text), "\n");
    }
    write_file_atomically(RESOLVER_CONFIGURATION, RESOLVER_CONFIGURATION ".dhcp", text, used);
    if (!lease->ntp_count) return;
    used = append_text(text, 0, sizeof(text), "[Time]\nNTP=");
    for (int server = 0; server < lease->ntp_count; server++) {
        if (server) used = append_text(text, used, sizeof(text), " ");
        used = append_address(text, used, sizeof(text), lease->ntp_servers[server]);
    }
    used = append_text(text, used, sizeof(text), "\n");
    vfs_create("/run/systemd", VFS_TYPE_DIR | 0755, NULL);
    vfs_create(NTP_DIRECTORY, VFS_TYPE_DIR | 0755, NULL);
    write_file_atomically(NTP_CONFIGURATION, NTP_CONFIGURATION ".tmp", text, used);
}

static void cancel_lease_timers(dhcp_client_t *client) {
    network_timer_cancel(&client->renewal_timer);
    network_timer_cancel(&client->rebinding_timer);
    network_timer_cancel(&client->expiry_timer);
}

static void drop_lease(dhcp_client_t *client) {
    cancel_lease_timers(client);
    if (!client->has_lease) return;
    client->has_lease = 0;
    route_remove_by_protocol(client->interface, RTPROT_DHCP);
    if (client->interface->has_address && client->interface->ipv4.address == client->lease.address)
        network_interface_clear_address(client->interface);
}

static void apply_lease(dhcp_client_t *client, const dhcp_lease_t *lease) {
    network_interface_t *interface = client->interface;
    uint64_t now = network_milliseconds();
    client->lease = *lease;
    client->has_lease = 1;
    client->lease_expires = now + (uint64_t)lease->lease_time * 1000;
    network_interface_set_address(interface, &(network_address_request_t){ lease->address, lease->prefix_length, 0, lease->lease_time, lease->lease_time });
    if (lease->mtu >= 576) network_interface_set_mtu(interface, lease->mtu);
    route_remove_by_protocol(interface, RTPROT_DHCP);
    // RFC 3442: classless static routes replace the router option.
    for (int index = 0; index < lease->route_count; index++) {
        route_t route = { .destination = lease->routes[index].destination, .gateway = lease->routes[index].gateway,
                          .preferred_source = lease->address, .prefix_length = lease->routes[index].prefix_length,
                          .protocol = RTPROT_DHCP, .scope = lease->routes[index].gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,
                          .metric = DHCP_ROUTE_METRIC, .interface_index = interface->index };
        route_add(&route);
    }
    if (!lease->route_count && lease->router) {
        route_t route = { .gateway = lease->router, .preferred_source = lease->address, .protocol = RTPROT_DHCP,
                          .metric = DHCP_ROUTE_METRIC, .interface_index = interface->index };
        route_add(&route);
    }
    if (interface_is_registered(interface)) write_system_configuration(lease);
    network_timer_arm(&client->renewal_timer, now + (uint64_t)lease->renewal_time * 1000);
    network_timer_arm(&client->rebinding_timer, now + (uint64_t)lease->rebinding_time * 1000);
    network_timer_arm(&client->expiry_timer, client->lease_expires);
}

static void parse_addresses(ip4_t *addresses, int *count, const uint8_t *value, uint8_t length) {
    *count = 0;
    for (uint8_t offset = 0; offset + 4 <= length && *count < LEASE_SERVERS_MAXIMUM; offset += 4)
        memory_copy(&addresses[(*count)++], value + offset, 4);
}

/* RFC 3442: each route is a prefix length, the significant octets of the destination, then the gateway. */
static void parse_classless_routes(dhcp_lease_t *lease, const uint8_t *value, uint8_t length) {
    uint32_t offset = 0;
    lease->route_count = 0;
    while (offset < length && lease->route_count < LEASE_ROUTES_MAXIMUM) {
        uint8_t prefix_length = value[offset++];
        uint32_t significant = (prefix_length + 7u) / 8u;
        if (prefix_length > 32 || offset + significant + 4 > length) { lease->route_count = 0; return; }
        lease_route_t *route = &lease->routes[lease->route_count++];
        route->destination = 0;
        memory_copy(&route->destination, value + offset, significant);
        route->destination &= ip4_prefix_mask(prefix_length);
        route->prefix_length = prefix_length;
        memory_copy(&route->gateway, value + offset + significant, 4);
        offset += significant + 4;
    }
}

static uint32_t read_u32(const uint8_t *value) {
    return ((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16) | ((uint32_t)value[2] << 8) | value[3];
}

/* Fills lease from a reply and returns its message type (0 = malformed); every option is bounds-checked. */
static uint8_t parse_reply(const uint8_t *message, uint32_t length, dhcp_lease_t *lease) {
    memory_set(lease, 0, sizeof(dhcp_lease_t));
    const dhcp_message_t *header = (const dhcp_message_t *)message;
    lease->address = header->your_address;
    lease->prefix_length = 24;
    uint8_t type = 0;
    uint32_t offset = DHCP_OPTIONS_OFFSET;
    while (offset < length) {
        uint8_t code = message[offset++];
        if (code == OPTION_PAD) continue;
        if (code == OPTION_END) break;
        if (offset >= length) return 0;
        uint8_t option_length = message[offset++];
        if (offset + option_length > length) return 0;
        const uint8_t *value = message + offset;
        offset += option_length;
        switch (code) {
        case OPTION_MESSAGE_TYPE:      if (option_length == 1) type = value[0]; break;
        case OPTION_SERVER_IDENTIFIER: if (option_length == 4) memory_copy(&lease->server, value, 4); break;
        case OPTION_ROUTER:            if (option_length >= 4) memory_copy(&lease->router, value, 4); break;
        case OPTION_DNS_SERVER:        parse_addresses(lease->dns_servers, &lease->dns_count, value, option_length); break;
        case OPTION_NTP_SERVER:        parse_addresses(lease->ntp_servers, &lease->ntp_count, value, option_length); break;
        case OPTION_LEASE_TIME:        if (option_length == 4) lease->lease_time = read_u32(value); break;
        case OPTION_RENEWAL_TIME:      if (option_length == 4) lease->renewal_time = read_u32(value); break;
        case OPTION_REBINDING_TIME:    if (option_length == 4) lease->rebinding_time = read_u32(value); break;
        case OPTION_INTERFACE_MTU:     if (option_length == 2) lease->mtu = (uint16_t)(value[0] << 8 | value[1]); break;
        case OPTION_CLASSLESS_ROUTES:  parse_classless_routes(lease, value, option_length); break;
        case OPTION_SUBNET_MASK:
            if (option_length == 4) {
                uint32_t mask = read_u32(value), prefix = 0;
                while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
                lease->prefix_length = (uint8_t)prefix;
            }
            break;
        case OPTION_DOMAIN_NAME: {
            uint32_t copied = 0;
            for (; copied < option_length && copied + 1 < DOMAIN_NAME_MAXIMUM && value[copied] > ' ' && value[copied] < 127; copied++)
                lease->domain_name[copied] = (char)value[copied];
            lease->domain_name[copied] = '\0';
            break;
        }
        }
    }
    if (!lease->lease_time) lease->lease_time = 3600;
    if (lease->lease_time != UINT32_MAX) {
        if (!lease->renewal_time || lease->renewal_time >= lease->lease_time) lease->renewal_time = lease->lease_time / 2;
        if (!lease->rebinding_time || lease->rebinding_time >= lease->lease_time || lease->rebinding_time < lease->renewal_time)
            lease->rebinding_time = (uint32_t)((uint64_t)lease->lease_time * 7 / 8);
    }
    return type;
}

static void log_lease(const dhcp_lease_t *lease) {
    serial_puts("IP="); serial_put_ip4(lease->address); serial_puts("/"); serial_put_decimal(lease->prefix_length);
    if (lease->router) { serial_puts(" gateway "); serial_put_ip4(lease->router); }
    serial_puts(" lease "); serial_put_decimal(lease->lease_time); serial_puts(" s\n");
}

static void dhcp_receive(udp_socket_t *socket, const network_packet_t *packet) {
    dhcp_client_t *client = socket->kernel_context;
    const dhcp_message_t *header = (const dhcp_message_t *)packet->data;
    if (packet->length < DHCP_OPTIONS_OFFSET || header->operation != BOOTP_REPLY || header->hardware_type != 1 ||
        header->hardware_length != MAC_ADDRESS_LENGTH || ntohl(header->transaction_id) != client->transaction_id ||
        ntohl(header->magic_cookie) != DHCP_MAGIC_COOKIE ||
        memory_compare(header->client_hardware_address, client->interface->mac_address, MAC_ADDRESS_LENGTH)) return;
    dhcp_lease_t lease;
    uint8_t type = parse_reply(packet->data, packet->length, &lease);
    if (type == DHCP_OFFER && client->state == DHCP_STATE_SELECTING && lease.server && lease.address) {
        client->offer = lease;
        enter_state(client, DHCP_STATE_REQUESTING);
        return;
    }
    int waiting = client->state == DHCP_STATE_REQUESTING || client->state == DHCP_STATE_REBOOTING ||
                  client->state == DHCP_STATE_RENEWING || client->state == DHCP_STATE_REBINDING;
    if (!waiting) return;
    if (client->state == DHCP_STATE_REQUESTING && lease.server != client->offer.server) return;
    if (type == DHCP_NAK) {
        log_prefix(client); serial_puts("NAK, restarting\n");
        drop_lease(client);
        dhcp_enter_selecting(client);
    } else if (type == DHCP_ACK && lease.address) {
        int renewal = client->state == DHCP_STATE_RENEWING || client->state == DHCP_STATE_REBINDING;
        int reboot = client->state == DHCP_STATE_REBOOTING;
        if (!lease.server) lease.server = client->has_lease ? client->lease.server : client->offer.server;
        network_timer_cancel(&client->retransmit_timer);
        client->state = DHCP_STATE_BOUND;
        apply_lease(client, &lease);
        log_prefix(client);
        serial_puts(renewal ? "renewed, " : reboot ? "confirmed, " : "");
        log_lease(&lease);
    }
}

/* Appends DHCP options (code, length, value) at offset. */
typedef struct {
    uint8_t *options;
    uint32_t offset;
} option_writer_t;

static void put_option(option_writer_t *writer, uint8_t code, const void *value, uint8_t length) {
    writer->options[writer->offset] = code;
    writer->options[writer->offset + 1] = length;
    memory_copy(writer->options + writer->offset + 2, value, length);
    writer->offset += 2u + length;
}

static void dhcp_send(dhcp_client_t *client, uint8_t type) {
    network_interface_t *interface = client->interface;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, sizeof(dhcp_message_t));
    if (!packet) return;
    dhcp_message_t *message = (dhcp_message_t *)packet->data;
    memory_set(message, 0, sizeof(dhcp_message_t));
    message->operation = BOOTP_REQUEST;
    message->hardware_type = 1;
    message->hardware_length = MAC_ADDRESS_LENGTH;
    message->transaction_id = htonl(client->transaction_id);
    uint64_t elapsed = (network_milliseconds() - client->started) / 1000;
    message->seconds = htons((uint16_t)(elapsed > 0xFFFF ? 0xFFFF : elapsed));
    memory_copy(message->client_hardware_address, interface->mac_address, MAC_ADDRESS_LENGTH);
    message->magic_cookie = htonl(DHCP_MAGIC_COOKIE);
    int release = type == DHCP_RELEASE;
    int unicast = client->state == DHCP_STATE_RENEWING || release;
    int has_address = client->state == DHCP_STATE_RENEWING || client->state == DHCP_STATE_REBINDING || release;
    if (has_address) message->client_address = client->lease.address;
    else message->flags = htons(BOOTP_FLAG_BROADCAST);
    uint8_t client_identifier[1 + MAC_ADDRESS_LENGTH] = { 1 };
    memory_copy(client_identifier + 1, interface->mac_address, MAC_ADDRESS_LENGTH);
    static const uint8_t parameters[] = {
        OPTION_SUBNET_MASK, OPTION_ROUTER, OPTION_DNS_SERVER, OPTION_DOMAIN_NAME, OPTION_INTERFACE_MTU, OPTION_NTP_SERVER,
        OPTION_LEASE_TIME, OPTION_SERVER_IDENTIFIER, OPTION_RENEWAL_TIME, OPTION_REBINDING_TIME, OPTION_CLASSLESS_ROUTES,
    };
    uint8_t maximum_size[2] = { (uint8_t)(ETHERNET_MTU >> 8), (uint8_t)(ETHERNET_MTU & 0xFF) };
    option_writer_t writer = { message->options, 0 };
    put_option(&writer, OPTION_MESSAGE_TYPE, &type, 1);
    put_option(&writer, OPTION_CLIENT_IDENTIFIER, client_identifier, sizeof(client_identifier));
    if (release) {
        // RFC 2131 table 5: a DHCPRELEASE carries the server identifier and no other option.
        put_option(&writer, OPTION_SERVER_IDENTIFIER, &client->lease.server, 4);
    } else if (type == DHCP_REQUEST && client->state == DHCP_STATE_REQUESTING) {
        put_option(&writer, OPTION_REQUESTED_ADDRESS, &client->offer.address, 4);
        put_option(&writer, OPTION_SERVER_IDENTIFIER, &client->offer.server, 4);
    } else if (type == DHCP_REQUEST && client->state == DHCP_STATE_REBOOTING) {
        put_option(&writer, OPTION_REQUESTED_ADDRESS, &client->lease.address, 4);
    }
    if (!release) {
        put_option(&writer, OPTION_PARAMETER_LIST, parameters, sizeof(parameters));
        put_option(&writer, OPTION_MAXIMUM_SIZE, maximum_size, 2);
        put_option(&writer, OPTION_HOST_NAME, "ocarina", 7);
    }
    message->options[writer.offset] = OPTION_END;
    if (client->observer) client->observer(client, message);
    ipv4_send_options_t send_options = { .interface = interface };
    packet->destination_address = unicast ? client->lease.server : IP4_BROADCAST;
    packet->destination_port = DHCP_SERVER_PORT;
    udp_socket_send(client->socket, packet, &send_options);
}

static void retransmit_expired(network_timer_t *timer) {
    dhcp_client_t *client = NETWORK_CONTAINER(timer, dhcp_client_t, retransmit_timer);
    uint64_t now = network_milliseconds();
    client->attempts++;
    switch (client->state) {
    case DHCP_STATE_SELECTING: {
        uint64_t delay = RETRANSMIT_FIRST << (client->attempts < 4 ? client->attempts : 4);
        dhcp_send(client, DHCP_DISCOVER);
        network_timer_arm_in(timer, randomized(delay > RETRANSMIT_LAST ? RETRANSMIT_LAST : delay));
        break;
    }
    case DHCP_STATE_REQUESTING:
    case DHCP_STATE_REBOOTING:
        if (client->attempts >= REQUEST_ATTEMPTS) { dhcp_enter_selecting(client); break; }
        dhcp_send(client, DHCP_REQUEST);
        network_timer_arm_in(timer, randomized(RETRANSMIT_FIRST << client->attempts));
        break;
    case DHCP_STATE_RENEWING:
    case DHCP_STATE_REBINDING: {
        // RFC 2131 4.4.5: wait half the time left until T2 (renewing) or expiry (rebinding), at least 60 s.
        uint64_t end = client->state == DHCP_STATE_RENEWING ? client->rebinding_timer.deadline : client->lease_expires;
        uint64_t delay = end > now ? (end - now) / 2 : 0;
        if (delay < RENEW_RETRANSMIT_MINIMUM) delay = RENEW_RETRANSMIT_MINIMUM;
        dhcp_send(client, DHCP_REQUEST);
        network_timer_arm_in(timer, delay);
        break;
    }
    default:
        break;
    }
}

static void enter_state(dhcp_client_t *client, dhcp_state_t state) {
    if (state != DHCP_STATE_REQUESTING) client->started = network_milliseconds();   // REQUESTING continues the same exchange
    client->state = state;
    client->attempts = 0;
    network_timer_arm(&client->retransmit_timer, 0);   // the first message goes out at once
}

static void dhcp_enter_selecting(dhcp_client_t *client) {
    client->transaction_id = network_random();
    client->attempts = 0;
    client->state = DHCP_STATE_SELECTING;
    client->started = network_milliseconds();
    dhcp_send(client, DHCP_DISCOVER);
    network_timer_arm_in(&client->retransmit_timer, randomized(RETRANSMIT_FIRST));
}

static void renewal_expired(network_timer_t *timer) {
    dhcp_client_t *client = NETWORK_CONTAINER(timer, dhcp_client_t, renewal_timer);
    if (client->state == DHCP_STATE_BOUND) enter_state(client, DHCP_STATE_RENEWING);
}

static void rebinding_expired(network_timer_t *timer) {
    dhcp_client_t *client = NETWORK_CONTAINER(timer, dhcp_client_t, rebinding_timer);
    if (client->state == DHCP_STATE_BOUND || client->state == DHCP_STATE_RENEWING) enter_state(client, DHCP_STATE_REBINDING);
}

static void expiry_expired(network_timer_t *timer) {
    dhcp_client_t *client = NETWORK_CONTAINER(timer, dhcp_client_t, expiry_timer);
    log_prefix(client); serial_puts("lease expired\n");
    drop_lease(client);
    if (client->state != DHCP_STATE_STOPPED) dhcp_enter_selecting(client);
}

static dhcp_client_t *dhcp_client_create(network_interface_t *interface) {
    dhcp_client_t *client = kmalloc(sizeof(dhcp_client_t));
    if (!client) return NULL;
    memory_set(client, 0, sizeof(dhcp_client_t));
    client->interface = interface;
    client->socket = udp_socket_create();
    if (!client->socket) { kfree(client); return NULL; }
    client->socket->bound_interface_index = interface->index;
    client->socket->options = UDP_OPTION_BROADCAST | UDP_OPTION_REUSE_ADDRESS;
    client->socket->kernel_receive = dhcp_receive;
    client->socket->kernel_context = client;
    if (udp_socket_bind(client->socket, IP4_ANY, DHCP_CLIENT_PORT) < 0) {
        udp_socket_destroy(client->socket);
        kfree(client);
        return NULL;
    }
    network_timer_initialize(&client->retransmit_timer, retransmit_expired);
    network_timer_initialize(&client->renewal_timer, renewal_expired);
    network_timer_initialize(&client->rebinding_timer, rebinding_expired);
    network_timer_initialize(&client->expiry_timer, expiry_expired);
    interface->dhcp = client;
    return client;
}

static void dhcp_client_start(dhcp_client_t *client) {
    if (client->has_lease && client->lease_expires > network_milliseconds()) {
        // RFC 2131 3.2: INIT-REBOOT asks to keep the address we had before the link went away.
        log_prefix(client); serial_puts("INIT-REBOOT, requesting "); serial_put_ip4(client->lease.address); serial_puts("\n");
        client->transaction_id = network_random();
        enter_state(client, DHCP_STATE_REBOOTING);
        return;
    }
    drop_lease(client);
    dhcp_enter_selecting(client);
}

void dhcp_interface_changed(network_interface_t *interface) {
    if (interface->hardware_type != ARPHRD_ETHER) return;
    dhcp_client_t *client = interface->dhcp;
    int running = network_interface_is_running(interface);
    if (running && (!client || client->state == DHCP_STATE_STOPPED)) {
        if (!client) {
            client = dhcp_client_create(interface);
            if (!client) return;
            log_prefix(client); serial_puts("starting\n");
        }
        dhcp_client_start(client);
    } else if (!running && client && client->state != DHCP_STATE_STOPPED) {
        // The lease timers keep running while the link is down; the address goes when the lease expires.
        client->state = DHCP_STATE_STOPPED;
        network_timer_cancel(&client->retransmit_timer);
    }
}

static void dhcp_client_destroy(dhcp_client_t *client) {
    network_timer_cancel(&client->retransmit_timer);
    cancel_lease_timers(client);
    udp_socket_destroy(client->socket);
    client->interface->dhcp = NULL;
    kfree(client);
}

void dhcp_interface_removed(network_interface_t *interface) {
    if (interface->dhcp) dhcp_client_destroy(interface->dhcp);
}

/* RFC 2131 4.4.6: hands a bound lease back to its server (unicast DHCPRELEASE) and gives up the address. */
static void dhcp_release(dhcp_client_t *client) {
    int bound = client->state == DHCP_STATE_BOUND || client->state == DHCP_STATE_RENEWING || client->state == DHCP_STATE_REBINDING;
    if (!client->has_lease || !bound) return;
    client->transaction_id = network_random();
    client->started = network_milliseconds();
    dhcp_send(client, DHCP_RELEASE);
    log_prefix(client); serial_puts("released "); serial_put_ip4(client->lease.address); serial_puts("\n");
    client->state = DHCP_STATE_STOPPED;
    network_timer_cancel(&client->retransmit_timer);
    drop_lease(client);
}

void dhcp_interface_release(network_interface_t *interface) {
    if (interface->dhcp) dhcp_release(interface->dhcp);
}

/* ── Self-test: a private interface and a scripted server (see docs/testing.md) ── */

#define SELF_TEST_INTERFACE_INDEX  1000
#define SELF_TEST_LEASE_SECONDS    4

typedef enum { SELF_TEST_OFFER, SELF_TEST_ACK, SELF_TEST_RENEW_ACK, SELF_TEST_IGNORE, SELF_TEST_RELEASE, SELF_TEST_DONE } self_test_step_t;

static network_interface_t self_test_interface;
static network_timer_t self_test_timer;
static self_test_step_t self_test_step;
static int self_test_renewed_by_unicast;
static int self_test_lease_expired;
static int self_test_released;
static const uint8_t self_test_server_mac[MAC_ADDRESS_LENGTH] = { 0x02, 0, 0, 0, 0, 0xFE };

static int self_test_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    (void)interface; (void)frame; (void)length;
    return 0;
}
static int  self_test_poll(network_interface_t *interface, int budget) { (void)interface; (void)budget; return 0; }
static void self_test_read_link(network_interface_t *interface, network_link_t *link) { (void)interface; link->up = 1; }
static const network_driver_operations_t self_test_operations = {
    .send = self_test_send, .poll = self_test_poll, .read_link = self_test_read_link,
};

/* Feeds the client a frame from the scripted server 192.0.2.254: a DHCP reply, or an ARP reply that teaches its MAC. */
static void self_test_reply(uint8_t type) {
    dhcp_client_t *client = self_test_interface.dhcp;
    uint8_t frame[ETHERNET_HEADER_LENGTH + IPV4_HEADER_LENGTH + UDP_HEADER_LENGTH + sizeof(dhcp_message_t)];
    memory_set(frame, 0, sizeof(frame));
    ethernet_header_t *ethernet = (ethernet_header_t *)frame;
    memory_copy(ethernet->destination, self_test_interface.mac_address, MAC_ADDRESS_LENGTH);
    memory_copy(ethernet->source, self_test_server_mac, MAC_ADDRESS_LENGTH);
    ethernet->type = htons(ETHERNET_TYPE_IP4);
    ipv4_header_t *ip = (ipv4_header_t *)(frame + ETHERNET_HEADER_LENGTH);
    uint8_t *udp = frame + ETHERNET_HEADER_LENGTH + IPV4_HEADER_LENGTH;
    dhcp_message_t *message = (dhcp_message_t *)(udp + UDP_HEADER_LENGTH);
    message->operation = BOOTP_REPLY;
    message->hardware_type = 1;
    message->hardware_length = MAC_ADDRESS_LENGTH;
    message->transaction_id = htonl(client->transaction_id);
    message->your_address = IP4(192, 0, 2, 10);
    memory_copy(message->client_hardware_address, self_test_interface.mac_address, MAC_ADDRESS_LENGTH);
    message->magic_cookie = htonl(DHCP_MAGIC_COOKIE);
    ip4_t server = IP4(192, 0, 2, 254), mask = IP4(255, 255, 255, 0);
    uint8_t lease[4] = { 0, 0, 0, SELF_TEST_LEASE_SECONDS }, renewal[4] = { 0, 0, 0, 2 }, rebinding[4] = { 0, 0, 0, 3 };
    option_writer_t writer = { message->options, 0 };
    put_option(&writer, OPTION_MESSAGE_TYPE, &type, 1);
    put_option(&writer, OPTION_SERVER_IDENTIFIER, &server, 4);
    put_option(&writer, OPTION_SUBNET_MASK, &mask, 4);
    put_option(&writer, OPTION_LEASE_TIME, lease, 4);
    put_option(&writer, OPTION_RENEWAL_TIME, renewal, 4);
    put_option(&writer, OPTION_REBINDING_TIME, rebinding, 4);
    message->options[writer.offset] = OPTION_END;
    uint32_t udp_length = UDP_HEADER_LENGTH + sizeof(dhcp_message_t);
    ((uint16_t *)udp)[0] = htons(DHCP_SERVER_PORT);
    ((uint16_t *)udp)[1] = htons(DHCP_CLIENT_PORT);
    ((uint16_t *)udp)[2] = htons((uint16_t)udp_length);
    ip->version_and_length = 0x45;
    ip->total_length = htons((uint16_t)(IPV4_HEADER_LENGTH + udp_length));
    ip->time_to_live = 64;
    ip->protocol = IP_PROTOCOL_UDP;
    ip->source = server;
    ip->destination = IP4_BROADCAST;
    ip->checksum = internet_checksum(ip, IPV4_HEADER_LENGTH);
    network_interface_receive(&self_test_interface, frame, sizeof(frame));
    if (type == DHCP_ACK) {
        // An ARP reply from the server, so the unicast renewal at T1 can be addressed to its MAC.
        uint8_t arp[ETHERNET_HEADER_LENGTH + 28] = { 0 };
        memory_copy(arp, self_test_interface.mac_address, MAC_ADDRESS_LENGTH);
        memory_copy(arp + 6, self_test_server_mac, MAC_ADDRESS_LENGTH);
        arp[12] = 0x08; arp[13] = 0x06; arp[15] = 1; arp[16] = 0x08; arp[18] = 6; arp[19] = 4; arp[21] = 2;
        memory_copy(arp + 22, self_test_server_mac, MAC_ADDRESS_LENGTH);
        memory_copy(arp + 28, &server, 4);
        memory_copy(arp + 32, self_test_interface.mac_address, MAC_ADDRESS_LENGTH);
        memory_copy(arp + 38, &message->your_address, 4);
        network_interface_receive(&self_test_interface, arp, sizeof(arp));
    }
}

static void self_test_finish(dhcp_client_t *client) {
    if (!self_test_renewed_by_unicast) serial_puts("[DHCP] self-test FAILED: no unicast renewal at T1\n");
    else if (!self_test_released) serial_puts("[DHCP] self-test FAILED: no unicast DHCPRELEASE with the server identifier\n");
    else serial_puts("[DHCP] self-test: unicast renewal at T1, renewed, lease expired, released\n");
    neighbour_flush_interface(&self_test_interface);
    dhcp_client_destroy(client);
}

static void self_test_timer_expired(network_timer_t *timer) {
    (void)timer;
    dhcp_client_t *client = self_test_interface.dhcp;
    if (self_test_step == SELF_TEST_OFFER) self_test_reply(DHCP_OFFER);
    else if (self_test_step == SELF_TEST_ACK || self_test_step == SELF_TEST_RENEW_ACK) self_test_reply(DHCP_ACK);
    else if (self_test_step == SELF_TEST_DONE) self_test_finish(client);
    if (self_test_step == SELF_TEST_ACK && self_test_lease_expired && client->state == DHCP_STATE_BOUND) {
        self_test_step = SELF_TEST_RELEASE;
        dhcp_release(client);
    }
}

static const uint8_t *sent_option(const dhcp_message_t *message, uint8_t code) {
    for (uint32_t offset = 0; offset + 1 < DHCP_OPTIONS_SPACE && message->options[offset] != OPTION_END; offset += 2u + message->options[offset + 1])
        if (message->options[offset] == code) return &message->options[offset + 2];
    return NULL;
}

/* Sees every message the client sends and scripts the server's answer, replying from a timer (never re-entrantly). */
static void self_test_observe(dhcp_client_t *client, const dhcp_message_t *sent) {
    uint8_t type = sent->options[2];
    if (self_test_step == SELF_TEST_IGNORE && type == DHCP_DISCOVER && !client->has_lease) {
        // The lease expired and the client started over: lease it again, then release it.
        self_test_lease_expired = 1;
        self_test_step = SELF_TEST_OFFER;
    }
    if (type == DHCP_RELEASE && self_test_step == SELF_TEST_RELEASE) {
        ip4_t server = IP4(192, 0, 2, 254);
        const uint8_t *identifier = sent_option(sent, OPTION_SERVER_IDENTIFIER);
        self_test_released = sent->client_address == IP4(192, 0, 2, 10) && !(ntohs(sent->flags) & BOOTP_FLAG_BROADCAST) &&
                             identifier && !memory_compare(identifier, &server, 4) && !sent_option(sent, OPTION_PARAMETER_LIST);
        self_test_step = SELF_TEST_DONE;   // clean up outside the send path
        network_timer_arm(&self_test_timer, 0);
    } else if (type == DHCP_DISCOVER && self_test_step == SELF_TEST_OFFER) network_timer_arm(&self_test_timer, 0);
    else if (type == DHCP_REQUEST && self_test_step == SELF_TEST_OFFER) { self_test_step = SELF_TEST_ACK; network_timer_arm(&self_test_timer, 0); }
    else if (type == DHCP_REQUEST && self_test_step == SELF_TEST_ACK && client->state == DHCP_STATE_RENEWING) {
        self_test_renewed_by_unicast = sent->client_address == IP4(192, 0, 2, 10) && !(ntohs(sent->flags) & BOOTP_FLAG_BROADCAST);
        self_test_step = SELF_TEST_RENEW_ACK;
        network_timer_arm(&self_test_timer, 0);
    } else if (self_test_step == SELF_TEST_RENEW_ACK && client->state == DHCP_STATE_RENEWING) {
        self_test_step = SELF_TEST_IGNORE;   // the second renewal goes unanswered, so the lease runs out
    }
}

void dhcp_self_test_start(void) {
    static const uint8_t mac_address[MAC_ADDRESS_LENGTH] = { 0x02, 0, 0, 0, 0, 0x01 };
    static const char name[] = "dhcptest";
    self_test_interface.index = SELF_TEST_INTERFACE_INDEX;
    memory_copy(self_test_interface.name, name, sizeof(name));
    self_test_interface.driver_name = "scripted";
    memory_copy(self_test_interface.mac_address, mac_address, MAC_ADDRESS_LENGTH);
    self_test_interface.hardware_type = ARPHRD_ETHER;
    self_test_interface.mtu = ETHERNET_MTU;
    self_test_interface.administrative_flags = IFF_UP | IFF_BROADCAST;
    self_test_interface.operations = &self_test_operations;
    self_test_interface.link.up = 1;
    network_timer_initialize(&self_test_timer, self_test_timer_expired);
    dhcp_client_t *client = dhcp_client_create(&self_test_interface);
    if (!client) return;
    client->observer = self_test_observe;
    dhcp_client_start(client);
}
