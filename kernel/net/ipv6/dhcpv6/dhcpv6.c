/* kernel/net/ipv6/dhcpv6/dhcpv6.c — DHCPv6 client (RFC 8415): Solicit, Advertise, Request, Reply, Renew, Rebind, Release, Information-request (see docs/kernel/network-stack.md, "DHCPv6"). */
#include "dhcpv6.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/dns/resolver.h"
#include "net/core/network_timer.h"
#include "net/udp/udp.h"
#include "hal/platform/serial.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define DHCPV6_CLIENT_PORT        546
#define DHCPV6_SERVER_PORT        547
#define SOLICIT                   1
#define ADVERTISE                 2
#define REQUEST                   3
#define RENEW                     5
#define REBIND                    6
#define REPLY                     7
#define RELEASE                   8
#define INFORMATION_REQUEST       11
#define OPTION_CLIENT_IDENTIFIER  1
#define OPTION_SERVER_IDENTIFIER  2
#define OPTION_IA_NA              3
#define OPTION_IA_ADDRESS         5
#define OPTION_REQUEST            6
#define OPTION_PREFERENCE         7
#define OPTION_ELAPSED_TIME       8
#define OPTION_STATUS_CODE        13
#define OPTION_DNS_SERVERS        23
#define OPTION_DOMAIN_LIST        24
#define OPTION_REFRESH_TIME       32
#define STATUS_SUCCESS            0
#define DUID_LINK_LAYER           3
#define DUID_MAXIMUM              130      /* RFC 8415 11.1: at most 128 bytes plus the type */
#define MESSAGE_MAXIMUM           512
#define OPTION_HEADER_LENGTH      4
#define IA_NA_HEADER_LENGTH       12
#define IA_ADDRESS_LENGTH         24
#define PREFERENCE_MAXIMUM        255
#define SOLICIT_TIMEOUT           1000     /* RFC 8415 7.6 transmission parameters, milliseconds */
#define SOLICIT_MAXIMUM_TIMEOUT   3600000
#define REQUEST_TIMEOUT           1000
#define REQUEST_MAXIMUM_TIMEOUT   30000
#define REQUEST_MAXIMUM_COUNT     10
#define RENEW_TIMEOUT             10000
#define RENEW_MAXIMUM_TIMEOUT     600000
#define INFORMATION_TIMEOUT       1000
#define INFORMATION_MAXIMUM_TIMEOUT 3600000
#define FIRST_MESSAGE_DELAY       1000     /* SOL_MAX_DELAY and INF_MAX_DELAY */
#define REFRESH_DEFAULT           86400u   /* IRT_DEFAULT */
#define REFRESH_MINIMUM           600u     /* IRT_MINIMUM */
#define INFINITE_LIFETIME         0xFFFFFFFFu
#define DOMAIN_TEXT_MAXIMUM       64

typedef enum {
    DHCPV6_STOPPED, DHCPV6_SOLICITING, DHCPV6_REQUESTING, DHCPV6_BOUND, DHCPV6_RENEWING, DHCPV6_REBINDING,
    DHCPV6_INFORMING, DHCPV6_INFORMED,
} dhcpv6_state_t;

/* What a server offers or grants: its identifier, one address of the IA_NA and the name servers. */
typedef struct {
    uint8_t  server_identifier[DUID_MAXIMUM];
    uint16_t server_identifier_length;
    uint8_t  preference;
    int      has_address;
    ip6_t    address;
    uint32_t preferred_lifetime, valid_lifetime, renew_time, rebind_time, refresh_time;
    ip6_t    name_servers[RESOLVER_SERVERS_MAXIMUM];
    int      name_server_count;
    char     domain[DOMAIN_TEXT_MAXIMUM];
    uint16_t status;
} dhcpv6_offer_t;

typedef struct dhcpv6_client {
    network_interface_t *interface;
    udp_socket_t        *socket;
    dhcpv6_state_t       state;
    uint32_t             transaction_id;
    uint64_t             exchange_started;     // 0 = the first message of the exchange is not sent yet
    uint32_t             retransmit_timeout;
    uint32_t             transmissions;
    network_timer_t      timer;
    dhcpv6_offer_t       offer;                // the best Advertise, then the lease
    int                  has_offer, has_lease;
    uint64_t             lease_obtained;
    void               (*observer)(struct dhcpv6_client *client, uint8_t type);   /* self-test: sees messages instead of the network */
} dhcpv6_client_t;

/* ── Messages ────────────────────────────────────────────────────────── */

typedef struct { uint8_t *bytes; uint32_t length; } message_writer_t;

static void put_option(message_writer_t *writer, uint16_t code, const void *data, uint16_t length) {
    if (writer->length + OPTION_HEADER_LENGTH + length > MESSAGE_MAXIMUM) return;
    uint8_t *option = writer->bytes + writer->length;
    option[0] = (uint8_t)(code >> 8); option[1] = (uint8_t)code; option[2] = (uint8_t)(length >> 8); option[3] = (uint8_t)length;
    memory_copy(option + OPTION_HEADER_LENGTH, data, length);
    writer->length += OPTION_HEADER_LENGTH + length;
}

static uint32_t read_u32(const uint8_t *bytes) { return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3]; }
static uint16_t read_u16(const uint8_t *bytes) { return (uint16_t)(bytes[0] << 8 | bytes[1]); }
static void write_u32(uint8_t *bytes, uint32_t value) { bytes[0] = (uint8_t)(value >> 24); bytes[1] = (uint8_t)(value >> 16); bytes[2] = (uint8_t)(value >> 8); bytes[3] = (uint8_t)value; }

/* RFC 8415 11.4: DUID-LL from the interface's link-layer address. */
static uint16_t client_identifier(const dhcpv6_client_t *client, uint8_t *duid) {
    duid[0] = 0; duid[1] = DUID_LINK_LAYER; duid[2] = 0; duid[3] = ARPHRD_ETHER;
    memory_copy(duid + 4, client->interface->mac_address, MAC_ADDRESS_LENGTH);
    return 4 + MAC_ADDRESS_LENGTH;
}

/* RFC 8415 21.4: the IA_NA, with the leased address as a hint when renewing. */
static void put_identity_association(message_writer_t *writer, const dhcpv6_client_t *client, int with_address) {
    uint8_t body[IA_NA_HEADER_LENGTH + OPTION_HEADER_LENGTH + IA_ADDRESS_LENGTH] = { 0 };
    memory_copy(body, client->interface->mac_address + 2, 4);   // IAID: stable per interface
    uint16_t length = IA_NA_HEADER_LENGTH;
    if (with_address) {
        uint8_t *option = body + IA_NA_HEADER_LENGTH;
        option[1] = OPTION_IA_ADDRESS;
        option[3] = IA_ADDRESS_LENGTH;
        memory_copy(option + OPTION_HEADER_LENGTH, &client->offer.address, sizeof(ip6_t));
        length += OPTION_HEADER_LENGTH + IA_ADDRESS_LENGTH;
    }
    put_option(writer, OPTION_IA_NA, body, length);
}

static uint32_t build_message(const dhcpv6_client_t *client, uint8_t type, uint8_t *bytes) {
    message_writer_t writer = { bytes, 4 };
    bytes[0] = type;
    bytes[1] = (uint8_t)(client->transaction_id >> 16); bytes[2] = (uint8_t)(client->transaction_id >> 8); bytes[3] = (uint8_t)client->transaction_id;
    uint8_t duid[DUID_MAXIMUM];
    put_option(&writer, OPTION_CLIENT_IDENTIFIER, duid, client_identifier(client, duid));
    if (type == REQUEST || type == RENEW || type == RELEASE)
        put_option(&writer, OPTION_SERVER_IDENTIFIER, client->offer.server_identifier, client->offer.server_identifier_length);
    uint64_t hundredths = client->exchange_started ? (network_milliseconds() - client->exchange_started) / 10 : 0;
    uint8_t elapsed[2] = { (uint8_t)((hundredths > 0xFFFF ? 0xFFFF : hundredths) >> 8), (uint8_t)(hundredths > 0xFFFF ? 0xFF : hundredths) };
    put_option(&writer, OPTION_ELAPSED_TIME, elapsed, sizeof(elapsed));
    if (type != INFORMATION_REQUEST) put_identity_association(&writer, client, type != SOLICIT);
    if (type != RELEASE) {
        uint8_t requested[] = { 0, OPTION_DNS_SERVERS, 0, OPTION_DOMAIN_LIST, 0, OPTION_REFRESH_TIME };
        put_option(&writer, OPTION_REQUEST, requested, type == INFORMATION_REQUEST ? 6 : 4);
    }
    return writer.length;
}

static void send_message(dhcpv6_client_t *client, uint8_t type) {
    if (client->observer) { client->observer(client, type); return; }
    uint8_t bytes[MESSAGE_MAXIMUM];
    uint32_t length = build_message(client, type, bytes);
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, length);
    if (!packet) return;
    memory_copy(packet->data, bytes, length);
    packet->destination_address = (ip6_t){ .bytes = { 0xFF, 0x02, [13] = 1, [15] = 2 } };   // All_DHCP_Relay_Agents_and_Servers
    packet->destination_port = DHCPV6_SERVER_PORT;
    ip_send_options_t options = { .interface = client->interface };
    udp_socket_send(client->socket, packet, &options);
}

/* ── Transmission and retransmission (RFC 8415 15) ───────────────────── */

/* RT = 2 * RTprev + RAND * RTprev, RAND in -0.1..0.1, capped at maximum (and RAND > 0 for the first Solicit). */
static uint32_t next_timeout(uint32_t previous, uint32_t initial, uint32_t maximum, int first_solicit) {
    uint32_t base = previous ? previous * 2 : initial;
    uint32_t spread = base / 10;
    uint32_t random = spread ? network_random() % (2 * spread + 1) : 0;
    uint32_t timeout = first_solicit ? base + 1 + random / 2 : base - spread + random;
    if (maximum && timeout > maximum) timeout = maximum - spread + (spread ? network_random() % (2 * spread + 1) : 0);
    return timeout;
}

static void exchange_start(dhcpv6_client_t *client, dhcpv6_state_t state, uint32_t delay) {
    client->state = state;
    client->transaction_id = network_random() & 0xFFFFFF;
    client->exchange_started = 0;
    client->retransmit_timeout = 0;
    client->transmissions = 0;
    network_timer_arm_in(&client->timer, delay);
}

static void transmit(dhcpv6_client_t *client) {
    static const struct { uint8_t type; uint32_t initial, maximum; } parameters[] = {
        [DHCPV6_SOLICITING] = { SOLICIT, SOLICIT_TIMEOUT, SOLICIT_MAXIMUM_TIMEOUT },
        [DHCPV6_REQUESTING] = { REQUEST, REQUEST_TIMEOUT, REQUEST_MAXIMUM_TIMEOUT },
        [DHCPV6_RENEWING]   = { RENEW, RENEW_TIMEOUT, RENEW_MAXIMUM_TIMEOUT },
        [DHCPV6_REBINDING]  = { REBIND, RENEW_TIMEOUT, RENEW_MAXIMUM_TIMEOUT },
        [DHCPV6_INFORMING]  = { INFORMATION_REQUEST, INFORMATION_TIMEOUT, INFORMATION_MAXIMUM_TIMEOUT },
    };
    if (!client->exchange_started) client->exchange_started = network_milliseconds();
    send_message(client, parameters[client->state].type);
    client->transmissions++;
    client->retransmit_timeout = next_timeout(client->retransmit_timeout, parameters[client->state].initial, parameters[client->state].maximum,
                                              client->state == DHCPV6_SOLICITING && client->transmissions == 1);
    network_timer_arm_in(&client->timer, client->retransmit_timeout);
}

/* ── Lease ───────────────────────────────────────────────────────────── */

static int interface_is_registered(const network_interface_t *interface) { return network_interface_find(interface->index) == interface; }

static void apply_name_servers(dhcpv6_client_t *client) {
    if (!interface_is_registered(client->interface)) return;
    resolver_contribution_t contribution = { client->offer.name_servers, client->offer.name_server_count, client->offer.domain, 0 };
    resolver_set(client->interface, RESOLVER_SOURCE_DHCPV6, &contribution);
}

static void drop_lease(dhcpv6_client_t *client) {
    if (client->has_lease && client->offer.has_address) ipv6_address_remove(client->interface, &client->offer.address);
    client->has_lease = 0;
    if (interface_is_registered(client->interface))
        resolver_set(client->interface, RESOLVER_SOURCE_DHCPV6, &(resolver_contribution_t){ NULL, 0, NULL, 0 });
}

/* RFC 8415 21.4: T1 and T2 of zero leave the choice to the client: 0.5 and 0.8 of the preferred lifetime. */
static void enter_bound(dhcpv6_client_t *client) {
    dhcpv6_offer_t *lease = &client->offer;
    client->state = DHCPV6_BOUND;
    client->has_lease = 1;
    client->lease_obtained = network_milliseconds();
    if (!lease->renew_time) lease->renew_time = lease->preferred_lifetime == INFINITE_LIFETIME ? INFINITE_LIFETIME : lease->preferred_lifetime / 2;
    if (!lease->rebind_time) lease->rebind_time = lease->preferred_lifetime == INFINITE_LIFETIME ? INFINITE_LIFETIME : lease->preferred_lifetime / 10 * 8;
    ipv6_address_request_t request = { lease->address, 128, IPV6_ORIGIN_DHCPV6, 0, lease->valid_lifetime, lease->preferred_lifetime };
    if (ipv6_address_update(client->interface, &request) < 0) ipv6_address_add(client->interface, &request);
    apply_name_servers(client);
    if (lease->renew_time == INFINITE_LIFETIME) network_timer_cancel(&client->timer);
    else network_timer_arm_in(&client->timer, (uint64_t)lease->renew_time * 1000);
    serial_puts("[DHCPv6] "); serial_puts(client->interface->name); serial_puts(": leased ");
    char text[48];
    ipv6_address_to_text(&lease->address, text, sizeof(text));
    serial_puts(text); serial_puts("\n");
}

static void enter_informed(dhcpv6_client_t *client) {
    client->state = DHCPV6_INFORMED;
    apply_name_servers(client);
    uint32_t refresh = client->offer.refresh_time ? client->offer.refresh_time : REFRESH_DEFAULT;
    network_timer_arm_in(&client->timer, (uint64_t)(refresh < REFRESH_MINIMUM ? REFRESH_MINIMUM : refresh) * 1000);
}

static void client_timer_expired(network_timer_t *timer) {
    dhcpv6_client_t *client = NETWORK_CONTAINER(timer, dhcpv6_client_t, timer);
    uint64_t since_lease = (network_milliseconds() - client->lease_obtained) / 1000;
    switch (client->state) {
    case DHCPV6_SOLICITING:
        if (client->has_offer) { exchange_start(client, DHCPV6_REQUESTING, 0); return; }   // the first RT collected advertisements
        break;
    case DHCPV6_REQUESTING:
        if (client->transmissions >= REQUEST_MAXIMUM_COUNT) { client->has_offer = 0; exchange_start(client, DHCPV6_SOLICITING, 0); return; }
        break;
    case DHCPV6_BOUND:      exchange_start(client, DHCPV6_RENEWING, 0); return;
    case DHCPV6_INFORMED:   exchange_start(client, DHCPV6_INFORMING, 0); return;
    case DHCPV6_RENEWING:
        if (since_lease >= client->offer.rebind_time) { exchange_start(client, DHCPV6_REBINDING, 0); return; }
        break;
    case DHCPV6_REBINDING:
        if (client->offer.valid_lifetime != INFINITE_LIFETIME && since_lease >= client->offer.valid_lifetime) {
            drop_lease(client);
            client->has_offer = 0;
            exchange_start(client, DHCPV6_SOLICITING, 0);
            return;
        }
        break;
    default:
        return;
    }
    transmit(client);
}

/* ── Received messages ───────────────────────────────────────────────── */

/* RFC 1035 3.1 labels of the first domain in a domain list, as dotted text. */
static void domain_text(const uint8_t *wire, uint32_t length, char *text) {
    uint32_t position = 0, used = 0;
    while (position < length && wire[position] && used + 1 < DOMAIN_TEXT_MAXIMUM) {
        uint8_t label = wire[position++];
        if (position + label > length) break;
        if (used) text[used++] = '.';
        for (uint8_t character = 0; character < label && used + 1 < DOMAIN_TEXT_MAXIMUM; character++) text[used++] = (char)wire[position + character];
        position += label;
    }
    text[used] = '\0';
}

static void parse_identity_association(dhcpv6_offer_t *offer, const uint8_t *body, uint32_t length) {
    if (length < IA_NA_HEADER_LENGTH) return;
    offer->renew_time = read_u32(body + 4);
    offer->rebind_time = read_u32(body + 8);
    for (uint32_t position = IA_NA_HEADER_LENGTH; position + OPTION_HEADER_LENGTH <= length;) {
        uint16_t code = read_u16(body + position), option_length = read_u16(body + position + 2);
        const uint8_t *value = body + position + OPTION_HEADER_LENGTH;
        if (position + OPTION_HEADER_LENGTH + option_length > length) return;
        if (code == OPTION_STATUS_CODE && option_length >= 2) offer->status = read_u16(value);
        if (code == OPTION_IA_ADDRESS && option_length >= IA_ADDRESS_LENGTH && !offer->has_address && read_u32(value + 20)) {
            memory_copy(&offer->address, value, sizeof(ip6_t));
            offer->preferred_lifetime = read_u32(value + 16);
            offer->valid_lifetime = read_u32(value + 20);
            offer->has_address = offer->preferred_lifetime <= offer->valid_lifetime;   // RFC 8415 21.6
        }
        position += OPTION_HEADER_LENGTH + option_length;
    }
}

static void parse_option(dhcpv6_offer_t *offer, uint16_t code, const uint8_t *value, uint16_t length) {
    switch (code) {
    case OPTION_SERVER_IDENTIFIER:
        if (length > DUID_MAXIMUM) return;
        memory_copy(offer->server_identifier, value, length);
        offer->server_identifier_length = length;
        break;
    case OPTION_PREFERENCE:   if (length == 1) offer->preference = value[0]; break;
    case OPTION_STATUS_CODE:  if (length >= 2) offer->status = read_u16(value); break;
    case OPTION_IA_NA:        parse_identity_association(offer, value, length); break;
    case OPTION_REFRESH_TIME: if (length == 4) offer->refresh_time = read_u32(value); break;
    case OPTION_DOMAIN_LIST:  domain_text(value, length, offer->domain); break;
    case OPTION_DNS_SERVERS:
        for (uint16_t offset = 0; offset + sizeof(ip6_t) <= length && offer->name_server_count < RESOLVER_SERVERS_MAXIMUM; offset += sizeof(ip6_t))
            memory_copy(&offer->name_servers[offer->name_server_count++], value + offset, sizeof(ip6_t));
        break;
    default: break;
    }
}

/* 0 when the message is malformed or not for this client (its transaction and DUID). */
static int parse_message(const dhcpv6_client_t *client, const uint8_t *bytes, uint32_t length, dhcpv6_offer_t *offer) {
    if (length < 4 || (uint32_t)(bytes[1] << 16 | bytes[2] << 8 | bytes[3]) != client->transaction_id) return 0;
    memory_set(offer, 0, sizeof(*offer));
    uint8_t duid[DUID_MAXIMUM];
    uint16_t duid_length = client_identifier(client, duid);
    int ours = 0;
    for (uint32_t position = 4; position + OPTION_HEADER_LENGTH <= length;) {
        uint16_t code = read_u16(bytes + position), option_length = read_u16(bytes + position + 2);
        const uint8_t *value = bytes + position + OPTION_HEADER_LENGTH;
        if (position + OPTION_HEADER_LENGTH + option_length > length) return 0;
        if (code == OPTION_CLIENT_IDENTIFIER) ours = option_length == duid_length && !memory_compare(value, duid, duid_length);
        else parse_option(offer, code, value, option_length);
        position += OPTION_HEADER_LENGTH + option_length;
    }
    return ours && offer->server_identifier_length;   // RFC 8415 16.3 and 16.10
}

static void advertise_receive(dhcpv6_client_t *client, const dhcpv6_offer_t *offer) {
    if (client->state != DHCPV6_SOLICITING || !offer->has_address || offer->status != STATUS_SUCCESS) return;
    if (!client->has_offer || offer->preference > client->offer.preference) {
        client->offer = *offer;
        client->has_offer = 1;
    }
    // RFC 8415 18.2.1: preference 255, or an advertisement after the first RT, is taken at once.
    if (offer->preference == PREFERENCE_MAXIMUM || client->transmissions > 1) exchange_start(client, DHCPV6_REQUESTING, 0);
}

static void reply_receive(dhcpv6_client_t *client, const dhcpv6_offer_t *offer) {
    if (client->state == DHCPV6_INFORMING) {
        client->offer = *offer;
        enter_informed(client);
        return;
    }
    if (client->state != DHCPV6_REQUESTING && client->state != DHCPV6_RENEWING && client->state != DHCPV6_REBINDING) return;
    if (!offer->has_address || offer->status != STATUS_SUCCESS) {
        drop_lease(client);
        client->has_offer = 0;
        exchange_start(client, DHCPV6_SOLICITING, 0);
        return;
    }
    if (client->has_lease && !ip6_equal(&client->offer.address, &offer->address)) ipv6_address_remove(client->interface, &client->offer.address);
    client->offer = *offer;
    enter_bound(client);
}

static void message_receive(dhcpv6_client_t *client, const uint8_t *bytes, uint32_t length) {
    dhcpv6_offer_t offer;
    if (!parse_message(client, bytes, length, &offer)) return;
    if (bytes[0] == ADVERTISE) advertise_receive(client, &offer);
    else if (bytes[0] == REPLY) reply_receive(client, &offer);
}

static void socket_receive(udp_socket_t *socket, const network_packet_t *packet) {
    message_receive(socket->kernel_context, packet->data, packet->length);
}

/* ── Clients ─────────────────────────────────────────────────────────── */

static dhcpv6_client_t *client_create(network_interface_t *interface, int with_socket) {
    dhcpv6_client_t *client = kmalloc(sizeof(dhcpv6_client_t));
    if (!client) return NULL;
    memory_set(client, 0, sizeof(dhcpv6_client_t));
    client->interface = interface;
    network_timer_initialize(&client->timer, client_timer_expired);
    if (with_socket) {
        ip6_t wildcard = { .bytes = { 0 } };
        client->socket = udp_socket_create(1);
        if (client->socket) {
            client->socket->v6only = 1;
            client->socket->bound_interface_index = interface->index;
            client->socket->kernel_receive = socket_receive;
            client->socket->kernel_context = client;
        }
        if (!client->socket || udp_socket_bind(client->socket, &wildcard, DHCPV6_CLIENT_PORT) < 0) {
            if (client->socket) udp_socket_destroy(client->socket);
            kfree(client);
            return NULL;
        }
    }
    interface->ipv6->dhcpv6 = client;
    return client;
}

static void client_destroy(dhcpv6_client_t *client) {
    network_timer_cancel(&client->timer);
    if (client->socket) udp_socket_destroy(client->socket);
    client->interface->ipv6->dhcpv6 = NULL;
    kfree(client);
}

void dhcpv6_configure(network_interface_t *interface, int managed, int other_configuration) {
    dhcpv6_client_t *client = interface->ipv6->dhcpv6;
    dhcpv6_state_t wanted = managed ? DHCPV6_SOLICITING : other_configuration ? DHCPV6_INFORMING : DHCPV6_STOPPED;
    int running_stateful = client && client->state >= DHCPV6_SOLICITING && client->state <= DHCPV6_REBINDING;
    int running_stateless = client && (client->state == DHCPV6_INFORMING || client->state == DHCPV6_INFORMED);
    if ((wanted == DHCPV6_SOLICITING && running_stateful) || (wanted == DHCPV6_INFORMING && running_stateless)) return;
    if (client) { drop_lease(client); client_destroy(client); }
    if (wanted == DHCPV6_STOPPED || !(client = client_create(interface, 1))) return;
    exchange_start(client, wanted, network_random() % FIRST_MESSAGE_DELAY);
}

void dhcpv6_interface_stopped(network_interface_t *interface) {
    dhcpv6_client_t *client = interface->ipv6 ? interface->ipv6->dhcpv6 : NULL;
    if (!client) return;
    client->has_lease = 0;   // the address went with the link
    drop_lease(client);
    client_destroy(client);
}

static void client_release(dhcpv6_client_t *client) {
    if (!client->has_lease) return;
    client->transaction_id = network_random() & 0xFFFFFF;
    client->exchange_started = network_milliseconds();
    send_message(client, RELEASE);
    drop_lease(client);
    client->state = DHCPV6_STOPPED;
    network_timer_cancel(&client->timer);
}

void dhcpv6_interface_release(network_interface_t *interface) {
    if (interface->ipv6 && interface->ipv6->dhcpv6) client_release(interface->ipv6->dhcpv6);
}

/* ── Self-test: a private interface and a scripted server (see docs/testing.md) ── */

#define SELF_TEST_INTERFACE_INDEX  1001
#define SELF_TEST_PREFERRED        2       /* seconds: T1 is one second */
#define SELF_TEST_DEADLINE         10000   /* milliseconds */

static network_interface_t self_test_interface;
static network_timer_t self_test_server_timer, self_test_deadline_timer;
static uint8_t self_test_last_sent;
static int self_test_renewed;
static const ip6_t self_test_address = { .bytes = { 0x20, 0x01, 0x0D, 0xB8, [15] = 0x10 } };
static const ip6_t self_test_name_server = { .bytes = { 0x20, 0x01, 0x0D, 0xB8, [15] = 0x53 } };

static uint32_t self_test_server_message(const dhcpv6_client_t *client, uint8_t type, uint8_t *bytes) {
    message_writer_t writer = { bytes, 4 };
    bytes[0] = type;
    bytes[1] = (uint8_t)(client->transaction_id >> 16); bytes[2] = (uint8_t)(client->transaction_id >> 8); bytes[3] = (uint8_t)client->transaction_id;
    uint8_t duid[DUID_MAXIMUM], server[] = { 0, DUID_LINK_LAYER, 0, ARPHRD_ETHER, 2, 0, 0, 0, 0, 0xFE }, preference = 0;
    put_option(&writer, OPTION_CLIENT_IDENTIFIER, duid, client_identifier(client, duid));
    put_option(&writer, OPTION_SERVER_IDENTIFIER, server, sizeof(server));
    put_option(&writer, OPTION_PREFERENCE, &preference, 1);
    put_option(&writer, OPTION_DNS_SERVERS, &self_test_name_server, sizeof(ip6_t));
    uint8_t association[IA_NA_HEADER_LENGTH + OPTION_HEADER_LENGTH + IA_ADDRESS_LENGTH] = { 0 };
    write_u32(association + 4, SELF_TEST_PREFERRED / 2);
    write_u32(association + 8, SELF_TEST_PREFERRED);
    uint8_t *address = association + IA_NA_HEADER_LENGTH;
    address[1] = OPTION_IA_ADDRESS;
    address[3] = IA_ADDRESS_LENGTH;
    memory_copy(address + OPTION_HEADER_LENGTH, &self_test_address, sizeof(ip6_t));
    write_u32(address + OPTION_HEADER_LENGTH + 16, SELF_TEST_PREFERRED);
    write_u32(address + OPTION_HEADER_LENGTH + 20, SELF_TEST_PREFERRED * 2);
    put_option(&writer, OPTION_IA_NA, association, sizeof(association));
    return writer.length;
}

static void self_test_finish(const char *result) {
    network_timer_cancel(&self_test_server_timer);
    network_timer_cancel(&self_test_deadline_timer);
    serial_puts(result);
    addrconf_interface_removed(&self_test_interface);
}

static void self_test_answer(dhcpv6_client_t *client, uint8_t type) {
    uint8_t bytes[MESSAGE_MAXIMUM];
    message_receive(client, bytes, self_test_server_message(client, type, bytes));
}

/* The scripted server: Advertise to Solicit, Reply to Request and Renew; after the renewal the lease is released. */
static void self_test_server_step(network_timer_t *timer) {
    (void)timer;
    dhcpv6_client_t *client = self_test_interface.ipv6->dhcpv6;
    int leased = client->state == DHCPV6_BOUND && ipv6_address_find(&self_test_interface, &self_test_address);
    switch (self_test_last_sent) {
    case SOLICIT: self_test_answer(client, ADVERTISE); break;
    case REQUEST: self_test_answer(client, REPLY); break;
    case RENEW:
        self_test_answer(client, REPLY);
        self_test_renewed = client->state == DHCPV6_BOUND && ipv6_address_find(&self_test_interface, &self_test_address) &&
                            client->offer.name_server_count == 1 && ip6_equal(&client->offer.name_servers[0], &self_test_name_server);
        if (self_test_renewed) client_release(client);
        break;
    case RELEASE:
        if (self_test_renewed && !leased && !ipv6_address_find(&self_test_interface, &self_test_address))
            self_test_finish("[DHCPv6] self-test: leased with a name server, renewed at T1, released\n");
        else self_test_finish("[DHCPv6] self-test FAILED: the released address stayed\n");
        break;
    default: break;
    }
}

static void self_test_observe(dhcpv6_client_t *client, uint8_t type) {
    (void)client;
    self_test_last_sent = type;
    network_timer_arm_in(&self_test_server_timer, 0);   // answer from a timer, never inside the client's send path
}

static void self_test_deadline(network_timer_t *timer) {
    (void)timer;
    self_test_finish("[DHCPv6] self-test FAILED: no lease, renewal at T1 or release\n");
}

void dhcpv6_self_test_start(void) {
    static const uint8_t mac_address[MAC_ADDRESS_LENGTH] = { 0x02, 0, 0, 0, 0, 0x02 };
    static const char name[] = "dhcpv6test";
    self_test_interface.index = SELF_TEST_INTERFACE_INDEX;
    memory_copy(self_test_interface.name, name, sizeof(name));
    self_test_interface.driver_name = "scripted";
    memory_copy(self_test_interface.mac_address, mac_address, MAC_ADDRESS_LENGTH);
    self_test_interface.hardware_type = ARPHRD_ETHER;
    self_test_interface.mtu = ETHERNET_MTU;
    network_timer_initialize(&self_test_server_timer, self_test_server_step);
    network_timer_initialize(&self_test_deadline_timer, self_test_deadline);
    ipv6_address_request_t link_local = { { .bytes = { 0xFE, 0x80, [15] = 2 } }, 64, IPV6_ORIGIN_STATIC, IFA_F_NODAD, INFINITE_LIFETIME, INFINITE_LIFETIME };
    dhcpv6_client_t *client = ipv6_address_add(&self_test_interface, &link_local) < 0 ? NULL : client_create(&self_test_interface, 0);
    if (!client) { serial_puts("[DHCPv6] self-test FAILED: no memory\n"); return; }
    client->observer = self_test_observe;
    exchange_start(client, DHCPV6_SOLICITING, 0);
    network_timer_arm_in(&self_test_deadline_timer, SELF_TEST_DEADLINE);
}
