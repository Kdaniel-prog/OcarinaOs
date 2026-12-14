/* kernel/net/tcp/tcp.c — TCP per RFC 9293 with RFC 6298 RTO, RFC 5681 congestion control, RFC 5961 checks, RFC 6528 ISNs (see docs/drivers/network.md, "TCP"). */
#include "tcp.h"
#include "core/network_timer.h"
#include "linux/linux_uapi.h"
#include "platform/system_timer.h"
#include "../../kernel/mm/heap.h"

#define TCP_FLAG_FIN  0x01
#define TCP_FLAG_SYN  0x02
#define TCP_FLAG_RST  0x04
#define TCP_FLAG_PSH  0x08
#define TCP_FLAG_ACK  0x10
#define TCP_HEADER_LENGTH        20
#define TCP_OPTION_END           0
#define TCP_OPTION_NOP           1
#define TCP_OPTION_MSS           2
#define TCP_DEFAULT_PEER_MSS     536
#define TCP_MAXIMUM_WINDOW       65535
#define TCP_MAXIMUM_MSS          (IPV4_MAXIMUM_LENGTH - IPV4_HEADER_LENGTH - TCP_HEADER_LENGTH)
#define TCP_RTO_INITIAL          1000
#define TCP_RTO_MINIMUM          200
#define TCP_RTO_MAXIMUM          120000
#define TCP_SYN_RETRIES          6
#define TCP_SYN_ACK_RETRIES      5
#define TCP_DATA_RETRIES         15
#define TCP_TIME_WAIT_LENGTH     60000
#define TCP_FIN_TIMEOUT          60000
#define TCP_RING_MINIMUM         4096
#define TCP_CONNECTION_BUCKETS   256
#define TCP_BIND_BUCKETS         64
#define EPHEMERAL_PORT_FIRST     32768
#define EPHEMERAL_PORT_LAST      60999

typedef struct __attribute__((packed)) {
    uint16_t source_port, destination_port;
    uint32_t sequence, acknowledgment;
    uint8_t  data_offset;
    uint8_t  flags;
    uint16_t window, checksum, urgent;
} tcp_header_t;

/* A byte queue that grows on demand up to limit and frees its memory when it empties. */
typedef struct {
    uint8_t *data;
    uint32_t capacity, start, length, limit;
} tcp_ring_t;

struct tcp_connection {
    int                     reference_count;
    tcp_state_t             state;
    tcp_settings_t          settings;
    ip6_t                   local_address, remote_address;   // IPv4 mapped
    uint16_t                local_port, remote_port;
    struct tcp_connection  *hash_next, *bind_next;
    int                     hashed, bound;
    /* Send sequence space: send_base is the sequence number of send_queue byte 0. */
    uint32_t                initial_send_sequence, send_unacknowledged, send_next, send_window, send_base;
    uint32_t                send_maximum;   // highest sequence sent (BSD snd_max): ACKs up to it stay valid after a go-back-N retransmit
    uint32_t                send_window_sequence, send_window_acknowledgment, maximum_send_window;
    tcp_ring_t              send_queue;
    int                     fin_requested, fin_sent;
    uint32_t                fin_sequence;
    uint16_t                send_mss, peer_mss;
    /* Receive sequence space. */
    uint32_t                initial_receive_sequence, receive_next, advertised_window;
    tcp_ring_t              receive_queue;
    network_packet_t       *out_of_order;              // sorted by packet->sequence, no overlaps
    uint32_t                out_of_order_bytes;
    int                     out_of_order_fin;
    uint32_t                out_of_order_fin_sequence;
    int                     fin_received, read_shut_down;
    /* RFC 6298 and RFC 5681 state; times in milliseconds. */
    uint32_t                smoothed_rtt, rtt_variance, retransmission_timeout;
    int                     rtt_measuring;
    uint32_t                rtt_sequence;
    uint64_t                rtt_start;
    uint32_t                retries;
    uint32_t                congestion_window, slow_start_threshold;
    uint32_t                duplicate_acks, recovery_point;
    int                     in_recovery;
    network_timer_t         retransmit_timer, persist_timer, keepalive_timer, state_timer;
    uint32_t                persist_backoff, keepalive_probes_sent;
    uint64_t                last_received;
    int                     error, soft_error;
    int                     was_connected, orphaned;
    int                     stack_reference;          // the tables hold a reference until tcp_done
    struct linux_wait_queue *wait_queue;   // the owning socket's waiters, NULL until accepted and after release
    /* Listening sockets: children in SYN-RECEIVED and the accept queue; children point back. */
    struct tcp_connection  *parent;
    struct tcp_connection  *accept_head, *accept_tail, *accept_next;
    int                     backlog, accept_count, child_count;
};

uint32_t tcp_debug_drop_percent;
static slab_cache_t connection_cache = SLAB_CACHE(tcp_connection_t);
static tcp_connection_t *connection_buckets[TCP_CONNECTION_BUCKETS];
static tcp_connection_t *bind_buckets[TCP_BIND_BUCKETS];

static void tcp_output(tcp_connection_t *connection);
static void tcp_done(tcp_connection_t *connection);

static int sequence_less(uint32_t first, uint32_t second)       { return (int32_t)(first - second) < 0; }
static int sequence_less_equal(uint32_t first, uint32_t second) { return (int32_t)(first - second) <= 0; }
static uint32_t minimum(uint32_t first, uint32_t second)        { return first < second ? first : second; }
static uint32_t maximum(uint32_t first, uint32_t second)        { return first > second ? first : second; }
static uint32_t clamp_length(uint64_t length)                   { return length > UINT32_MAX ? UINT32_MAX : (uint32_t)length; }
static int receives_data(tcp_state_t state) {
    return state == TCP_ESTABLISHED || state == TCP_FIN_WAIT_1 || state == TCP_FIN_WAIT_2;
}

/* ── Byte rings ──────────────────────────────────────────────────────── */

static uint32_t ring_space(const tcp_ring_t *ring) { return ring->limit > ring->length ? ring->limit - ring->length : 0; }

static int ring_reserve(tcp_ring_t *ring, uint32_t extra) {
    uint32_t needed = ring->length + extra;
    if (needed <= ring->capacity) return 0;
    uint32_t capacity = ring->capacity ? ring->capacity : TCP_RING_MINIMUM;
    while (capacity < needed) capacity *= 2;
    uint8_t *data = kmalloc(capacity);
    if (!data) return -1;
    for (uint32_t index = 0; index < ring->length; index++) data[index] = ring->data[(ring->start + index) % ring->capacity];
    kfree(ring->data);
    ring->data = data;
    ring->capacity = capacity;
    ring->start = 0;
    return 0;
}

/* Copies between the ring (at logical offset) and a caller buffer, in at most two contiguous pieces. */
/* Copies length bytes between the ring (at logical offset) and the buffer, in at most two contiguous pieces. */
static uint64_t ring_transfer(tcp_ring_t *ring, uint32_t offset, uint32_t length, const tcp_buffer_t *buffer) {
    uint64_t done = 0;
    while (done < length) {
        uint32_t position = (ring->start + offset + (uint32_t)done) % ring->capacity;
        uint32_t piece = minimum(length - (uint32_t)done, ring->capacity - position);
        uint64_t copied = buffer->copy(buffer->context, buffer->offset + done, ring->data + position, piece);
        done += copied;
        if (copied < piece) break;
    }
    return done;
}

static uint64_t copy_from_kernel(void *context, uint64_t offset, void *kernel_memory, uint64_t length) {
    memory_copy(kernel_memory, (const uint8_t *)context + offset, length);
    return length;
}

static uint64_t copy_to_kernel(void *context, uint64_t offset, void *kernel_memory, uint64_t length) {
    memory_copy((uint8_t *)context + offset, kernel_memory, length);
    return length;
}

static int ring_append(tcp_ring_t *ring, const uint8_t *data, uint32_t length) {
    if (ring_reserve(ring, length) < 0) return -1;
    uint32_t offset = ring->length;
    ring->length += length;
    ring_transfer(ring, offset, length, &(tcp_buffer_t){ copy_from_kernel, (void *)data, 0, length });
    return 0;
}

static void ring_consume(tcp_ring_t *ring, uint32_t length) {
    if (length > ring->length) length = ring->length;
    ring->length -= length;
    ring->start = ring->length ? (ring->start + length) % ring->capacity : 0;
    if (!ring->length) {
        // An idle connection keeps no buffer memory.
        kfree(ring->data);
        ring->data = NULL;
        ring->capacity = 0;
    }
}

static void ring_free(tcp_ring_t *ring) {
    kfree(ring->data);
    ring->data = NULL;
    ring->capacity = ring->length = ring->start = 0;
}

/* ── Tables ──────────────────────────────────────────────────────────── */

/* The 4-tuple as hashed for the table and for RFC 6528 initial sequence numbers. */
typedef struct { ip6_t local, remote; uint32_t ports; } tcp_tuple_t;

static uint64_t tuple_hash(const ip6_t *local, uint16_t local_port, const ip6_t *remote, uint16_t remote_port) {
    tcp_tuple_t tuple = { *local, *remote, ((uint32_t)local_port << 16) | remote_port };
    return network_keyed_hash(&tuple, sizeof(tuple));
}

static uint32_t connection_bucket(const ip6_t *local, uint16_t local_port, const ip6_t *remote, uint16_t remote_port) {
    return (uint32_t)tuple_hash(local, local_port, remote, remote_port) % TCP_CONNECTION_BUCKETS;
}

static void hash_insert(tcp_connection_t *connection) {
    uint32_t bucket = connection_bucket(&connection->local_address, connection->local_port, &connection->remote_address,
                                        connection->remote_port);
    connection->hash_next = connection_buckets[bucket];
    connection_buckets[bucket] = connection;
    connection->hashed = 1;
}

static void hash_remove(tcp_connection_t *connection) {
    if (!connection->hashed) return;
    uint32_t bucket = connection_bucket(&connection->local_address, connection->local_port, &connection->remote_address,
                                        connection->remote_port);
    tcp_connection_t **link = &connection_buckets[bucket];
    while (*link != connection) link = &(*link)->hash_next;
    *link = connection->hash_next;
    connection->hashed = 0;
}

static tcp_connection_t *hash_find(const ip6_t *local, uint16_t local_port, const ip6_t *remote, uint16_t remote_port) {
    for (tcp_connection_t *connection = connection_buckets[connection_bucket(local, local_port, remote, remote_port)]; connection;
         connection = connection->hash_next)
        if (connection->local_port == local_port && connection->remote_port == remote_port &&
            ip6_equal(&connection->local_address, local) && ip6_equal(&connection->remote_address, remote)) return connection;
    return NULL;
}

static void bind_insert(tcp_connection_t *connection) {
    tcp_connection_t **bucket = &bind_buckets[connection->local_port % TCP_BIND_BUCKETS];
    connection->bind_next = *bucket;
    *bucket = connection;
    connection->bound = 1;
}

static void bind_remove(tcp_connection_t *connection) {
    if (!connection->bound) return;
    tcp_connection_t **link = &bind_buckets[connection->local_port % TCP_BIND_BUCKETS];
    while (*link != connection) link = &(*link)->bind_next;
    *link = connection->bind_next;
    connection->bound = 0;
}

/* Linux bind rules: overlapping addresses conflict unless both set SO_REUSEPORT, or both SO_REUSEADDR and the other is not listening. */
static int versions_of(const tcp_connection_t *connection, const ip6_t *local) {
    return ip_socket_versions(local, connection->settings.ipv6, connection->settings.v6only);
}

static int addresses_overlap(const tcp_connection_t *connection, const ip6_t *address, const tcp_connection_t *other) {
    return ip_bind_overlaps(&other->local_address, versions_of(other, &other->local_address), address, versions_of(connection, address));
}

static int port_conflicts(const tcp_connection_t *connection, const ip6_t *address, uint16_t port) {
    for (tcp_connection_t *other = bind_buckets[port % TCP_BIND_BUCKETS]; other; other = other->bind_next) {
        if (other == connection || other->local_port != port) continue;
        if (!addresses_overlap(connection, address, other)) continue;
        if (other->settings.reuse_port && connection->settings.reuse_port) continue;
        if (other->settings.reuse_address && connection->settings.reuse_address && other->state != TCP_LISTEN) continue;
        return 1;
    }
    return 0;
}

/* The exact listener first, then a wildcard one of the datagram's own family, then a dual-stack one (Linux compute_score). */
static tcp_connection_t *listener_find(const ip_receive_information_t *information, uint16_t port) {
    tcp_connection_t *best = NULL;
    int best_score = 0, version = ip_version_of(&information->destination);
    for (tcp_connection_t *connection = bind_buckets[port % TCP_BIND_BUCKETS]; connection; connection = connection->bind_next) {
        if (connection->state != TCP_LISTEN || connection->local_port != port) continue;
        int bound = connection->settings.bound_interface_index;
        if (bound && bound != information->interface->index) continue;
        if (!(versions_of(connection, &connection->local_address) & version)) continue;
        int score = 1 + (connection->settings.ipv6 == (information->ipv6 != NULL));
        if (!ip6_is_any(&connection->local_address)) {
            if (!ip6_equal(&connection->local_address, &information->destination)) continue;
            score += 4;
        }
        if (score > best_score) { best = connection; best_score = score; }
    }
    return best;
}

/* ── Lifetime ────────────────────────────────────────────────────────── */

static void connection_timer_expired_retransmit(network_timer_t *timer);
static void connection_timer_expired_persist(network_timer_t *timer);
static void connection_timer_expired_keepalive(network_timer_t *timer);
static void connection_timer_expired_state(network_timer_t *timer);

static tcp_connection_t *connection_allocate(const tcp_settings_t *settings) {
    tcp_connection_t *connection = slab_allocate(&connection_cache);
    if (!connection) return NULL;
    memory_set(connection, 0, sizeof(tcp_connection_t));
    connection->reference_count = 1;
    connection->settings = *settings;
    connection->send_queue.limit = settings->send_buffer;
    connection->receive_queue.limit = settings->receive_buffer;
    connection->retransmission_timeout = TCP_RTO_INITIAL;
    connection->peer_mss = TCP_DEFAULT_PEER_MSS;
    connection->send_mss = TCP_DEFAULT_PEER_MSS;
    network_timer_initialize(&connection->retransmit_timer, connection_timer_expired_retransmit);
    network_timer_initialize(&connection->persist_timer, connection_timer_expired_persist);
    network_timer_initialize(&connection->keepalive_timer, connection_timer_expired_keepalive);
    network_timer_initialize(&connection->state_timer, connection_timer_expired_state);
    return connection;
}

tcp_connection_t *tcp_connection_create(const tcp_settings_t *settings) { return connection_allocate(settings); }

static void connection_put(tcp_connection_t *connection) {
    if (--connection->reference_count) return;
    ring_free(&connection->send_queue);
    ring_free(&connection->receive_queue);
    while (connection->out_of_order) {
        network_packet_t *packet = connection->out_of_order;
        connection->out_of_order = packet->next;
        network_packet_free(packet);
    }
    kfree(connection);
}

void tcp_connection_release(tcp_connection_t *connection) { connection_put(connection); }
tcp_settings_t *tcp_connection_settings(tcp_connection_t *connection) { return &connection->settings; }

static void cancel_timers(tcp_connection_t *connection) {
    network_timer_cancel(&connection->retransmit_timer);
    network_timer_cancel(&connection->persist_timer);
    network_timer_cancel(&connection->keepalive_timer);
    network_timer_cancel(&connection->state_timer);
}

static void accept_queue_remove(tcp_connection_t *listener, tcp_connection_t *child) {
    tcp_connection_t **link = &listener->accept_head, *previous = NULL;
    while (*link && *link != child) { previous = *link; link = &(*link)->accept_next; }
    if (!*link) return;
    *link = child->accept_next;
    if (listener->accept_tail == child) listener->accept_tail = previous;
    child->accept_next = NULL;
    listener->accept_count--;
}

/* Wakes the socket of the connection and, for a connection not accepted yet, its listener's socket. */
static void connection_wakeup(tcp_connection_t *connection) {
    network_socket_wakeup(connection->wait_queue);
    if (connection->parent) network_socket_wakeup(connection->parent->wait_queue);
}

void tcp_set_wait_queue(tcp_connection_t *connection, struct linux_wait_queue *queue) { connection->wait_queue = queue; }

static void detach_from_parent(tcp_connection_t *connection) {
    tcp_connection_t *parent = connection->parent;
    if (!parent) return;
    if (connection->state == TCP_SYN_RECEIVED) parent->child_count--;
    else accept_queue_remove(parent, connection);
    connection->parent = NULL;
    connection_put(parent);
}

/* The connection leaves every table and drops the stack's reference; the owner may still hold one. */
static void tcp_done(tcp_connection_t *connection) {
    if (!connection->stack_reference) return;
    connection->stack_reference = 0;
    detach_from_parent(connection);
    connection->state = TCP_CLOSED;
    cancel_timers(connection);
    hash_remove(connection);
    bind_remove(connection);
    ring_free(&connection->send_queue);
    connection_wakeup(connection);
    connection_put(connection);
}

static void connection_fail(tcp_connection_t *connection, int error) {
    connection->error = error;
    ring_free(&connection->receive_queue);
    tcp_done(connection);
}

/* ── Output ──────────────────────────────────────────────────────────── */

static uint32_t receive_window(const tcp_connection_t *connection) {
    uint32_t space = connection->read_shut_down ? TCP_MAXIMUM_WINDOW : ring_space(&connection->receive_queue);
    return minimum(space, TCP_MAXIMUM_WINDOW);
}

static uint16_t own_mss(const tcp_connection_t *connection) {
    ip6_t source;
    uint32_t mtu = ETHERNET_MTU;
    ip_route_source(&connection->remote_address, network_interface_find(connection->settings.bound_interface_index), &source, &mtu);
    uint32_t mss = minimum(mtu - ip_header_length(&connection->remote_address) - TCP_HEADER_LENGTH, TCP_MAXIMUM_MSS);
    if (connection->settings.user_mss && connection->settings.user_mss < mss) mss = connection->settings.user_mss;
    return (uint16_t)mss;
}

static void update_send_mss(tcp_connection_t *connection) {
    uint32_t mss = minimum(connection->peer_mss, own_mss(connection));
    connection->send_mss = (uint16_t)maximum(mss, 64);
}

static ip_send_options_t send_options(const tcp_connection_t *connection) {
    ip_send_options_t options = {
        .hop_limit = connection->settings.time_to_live, .traffic_class = connection->settings.type_of_service,
        .dont_fragment = 1, .interface = network_interface_find(connection->settings.bound_interface_index),
    };
    return options;
}

/* One outgoing segment; its data comes from the send queue at queue_offset. */
typedef struct {
    uint32_t sequence;
    uint8_t  flags;
    uint32_t queue_offset;
    uint32_t length;
} tcp_segment_t;

static void send_segment(tcp_connection_t *connection, const tcp_segment_t *segment) {
    uint32_t sequence = segment->sequence, queue_offset = segment->queue_offset, length = segment->length;
    uint8_t flags = segment->flags;
    int with_mss = (flags & TCP_FLAG_SYN) != 0;
    uint32_t header_length = TCP_HEADER_LENGTH + (with_mss ? 4 : 0);
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, header_length + length);
    if (!packet) return;
    tcp_header_t *header = (tcp_header_t *)packet->data;
    uint32_t window = receive_window(connection);
    header->source_port = htons(connection->local_port);
    header->destination_port = htons(connection->remote_port);
    header->sequence = htonl(sequence);
    header->acknowledgment = (flags & TCP_FLAG_ACK) ? htonl(connection->receive_next) : 0;
    header->data_offset = (uint8_t)((header_length / 4) << 4);
    header->flags = flags;
    header->window = htons((uint16_t)window);
    header->checksum = 0;
    header->urgent = 0;
    if (with_mss) {
        uint16_t mss = own_mss(connection);
        uint8_t *option = packet->data + TCP_HEADER_LENGTH;
        option[0] = TCP_OPTION_MSS; option[1] = 4; option[2] = (uint8_t)(mss >> 8); option[3] = (uint8_t)mss;
    }
    if (length) ring_transfer(&connection->send_queue, queue_offset, length,
                              &(tcp_buffer_t){ copy_to_kernel, packet->data + header_length, 0, length });
    ip_flow_t flow = { connection->local_address, connection->remote_address, IP_PROTOCOL_TCP };
    header->checksum = transport_checksum(&flow, packet->data, packet->length);
    if (flags & TCP_FLAG_ACK) connection->advertised_window = window;
    uint32_t end = sequence + length + ((flags & TCP_FLAG_SYN) ? 1 : 0) + ((flags & TCP_FLAG_FIN) ? 1 : 0);
    if (sequence_less(connection->send_maximum, end)) connection->send_maximum = end;
    ip_send_options_t options = send_options(connection);
    ip_send(packet, &flow, &options);
}

static void send_ack(tcp_connection_t *connection) {
    send_segment(connection, &(tcp_segment_t){ connection->send_next, TCP_FLAG_ACK, 0, 0 });
}

static void send_syn(tcp_connection_t *connection) {
    uint8_t flags = connection->state == TCP_SYN_RECEIVED ? (TCP_FLAG_SYN | TCP_FLAG_ACK) : TCP_FLAG_SYN;
    send_segment(connection, &(tcp_segment_t){ connection->initial_send_sequence, flags, 0, 0 });
}

/* RST for a segment no connection wants (RFC 9293 3.10.7.1). */
static void send_reset_reply(const ip_receive_information_t *information, const tcp_header_t *header, uint32_t segment_length) {
    if (header->flags & TCP_FLAG_RST || information->broadcast) return;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, TCP_HEADER_LENGTH);
    if (!packet) return;
    tcp_header_t *reply = (tcp_header_t *)packet->data;
    memory_set(reply, 0, TCP_HEADER_LENGTH);
    reply->source_port = header->destination_port;
    reply->destination_port = header->source_port;
    reply->data_offset = (TCP_HEADER_LENGTH / 4) << 4;
    if (header->flags & TCP_FLAG_ACK) {
        reply->sequence = header->acknowledgment;
        reply->flags = TCP_FLAG_RST;
    } else {
        reply->acknowledgment = htonl(ntohl(header->sequence) + segment_length);
        reply->flags = TCP_FLAG_RST | TCP_FLAG_ACK;
    }
    ip_flow_t flow = { information->destination, information->source, IP_PROTOCOL_TCP };
    reply->checksum = transport_checksum(&flow, reply, TCP_HEADER_LENGTH);
    ip_send(packet, &flow, NULL);
}

static void send_reset(tcp_connection_t *connection) {
    send_segment(connection, &(tcp_segment_t){ connection->send_next, TCP_FLAG_RST | TCP_FLAG_ACK, 0, 0 });
}

static void arm_retransmit(tcp_connection_t *connection) {
    network_timer_arm_in(&connection->retransmit_timer, connection->retransmission_timeout);
}

static int may_send_data(tcp_state_t state) {
    return state == TCP_ESTABLISHED || state == TCP_CLOSE_WAIT || state == TCP_FIN_WAIT_1 || state == TCP_CLOSING ||
           state == TCP_LAST_ACK;
}

/* Sends queued data the windows allow (Nagle unless TCP_NODELAY), then a FIN once the queue is out. */
static void tcp_output(tcp_connection_t *connection) {
    if (!may_send_data(connection->state)) return;
    uint32_t data_end = connection->send_base + connection->send_queue.length;
    for (;;) {
        uint32_t offset = connection->send_next - connection->send_base;
        uint32_t unsent = sequence_less(connection->send_next, data_end) ? data_end - connection->send_next : 0;
        uint32_t in_flight = connection->send_next - connection->send_unacknowledged;
        uint32_t window = minimum(connection->send_window, connection->congestion_window);
        uint32_t usable = window > in_flight ? window - in_flight : 0;
        uint32_t length = minimum(minimum(unsent, usable), connection->send_mss);
        if (!length) break;
        int last_piece = length == unsent;
        if (length < connection->send_mss && in_flight && (!connection->settings.no_delay || connection->settings.cork) &&
            !(last_piece && connection->fin_requested)) break;
        if (length < connection->send_mss && connection->settings.cork && !connection->fin_requested) break;
        send_segment(connection, &(tcp_segment_t){ connection->send_next, TCP_FLAG_ACK | (last_piece ? TCP_FLAG_PSH : 0), offset, length });
        if (!connection->rtt_measuring) {
            connection->rtt_measuring = 1;
            connection->rtt_sequence = connection->send_next;
            connection->rtt_start = network_milliseconds();
        }
        connection->send_next += length;
        if (!connection->retransmit_timer.armed) arm_retransmit(connection);
    }
    if (connection->fin_requested && !connection->fin_sent && connection->send_next == data_end) {
        connection->fin_sequence = connection->send_next;
        send_segment(connection, &(tcp_segment_t){ connection->send_next, TCP_FLAG_FIN | TCP_FLAG_ACK, 0, 0 });
        connection->send_next++;
        connection->fin_sent = 1;
        if (connection->state == TCP_ESTABLISHED) connection->state = TCP_FIN_WAIT_1;
        else if (connection->state == TCP_CLOSE_WAIT) connection->state = TCP_LAST_ACK;
        if (!connection->retransmit_timer.armed) arm_retransmit(connection);
    }
    int data_waiting = sequence_less(connection->send_next, data_end);
    if (data_waiting && !connection->send_window && connection->send_next == connection->send_unacknowledged &&
        !connection->persist_timer.armed) {
        // RFC 9293 3.8.6.1: probe a zero window until it opens.
        connection->persist_backoff = connection->retransmission_timeout;
        network_timer_arm_in(&connection->persist_timer, connection->persist_backoff);
    }
}

/* ── Timers ──────────────────────────────────────────────────────────── */

static void connection_timer_expired_retransmit(network_timer_t *timer) {
    tcp_connection_t *connection = NETWORK_CONTAINER(timer, tcp_connection_t, retransmit_timer);
    if (connection->send_unacknowledged == connection->send_maximum && connection->state != TCP_SYN_SENT &&
        connection->state != TCP_SYN_RECEIVED) return;
    connection->retries++;
    connection->retransmission_timeout = minimum(connection->retransmission_timeout * 2, TCP_RTO_MAXIMUM);
    connection->rtt_measuring = 0;   // Karn: never time a retransmitted segment
    if (connection->state == TCP_SYN_SENT || connection->state == TCP_SYN_RECEIVED) {
        uint32_t limit = connection->state == TCP_SYN_SENT ? TCP_SYN_RETRIES : TCP_SYN_ACK_RETRIES;
        if (connection->retries > limit) {
            connection_fail(connection, connection->soft_error ? connection->soft_error : ETIMEDOUT);
            return;
        }
        send_syn(connection);
        arm_retransmit(connection);
        return;
    }
    if (connection->retries > TCP_DATA_RETRIES) {
        connection_fail(connection, connection->soft_error ? connection->soft_error : ETIMEDOUT);
        return;
    }
    // RFC 5681 3.1: after a timeout restart from one segment and resend everything from SND.UNA (go-back-N).
    uint32_t in_flight = connection->send_maximum - connection->send_unacknowledged;
    connection->slow_start_threshold = maximum(in_flight / 2, 2u * connection->send_mss);
    connection->congestion_window = connection->send_mss;
    connection->in_recovery = 0;
    connection->duplicate_acks = 0;
    connection->send_next = connection->send_unacknowledged;
    if (connection->fin_sent && sequence_less_equal(connection->send_next, connection->fin_sequence)) connection->fin_sent = 0;
    // A zero window is probed by the persist timer (with SND.UNA - 1, as Linux): pushing SND.NXT into a closed
    // window would put every later ACK outside the peer's window, and the peer would ignore them.
    tcp_output(connection);
    if (connection->send_next != connection->send_unacknowledged) arm_retransmit(connection);
}

static void connection_timer_expired_persist(network_timer_t *timer) {
    tcp_connection_t *connection = NETWORK_CONTAINER(timer, tcp_connection_t, persist_timer);
    if (connection->send_window || !may_send_data(connection->state)) return;
    send_segment(connection, &(tcp_segment_t){ connection->send_unacknowledged - 1, TCP_FLAG_ACK, 0, 0 });
    connection->persist_backoff = minimum(connection->persist_backoff * 2, TCP_RTO_MAXIMUM);
    network_timer_arm_in(&connection->persist_timer, connection->persist_backoff);
}

static void arm_keepalive(tcp_connection_t *connection) {
    if (!connection->settings.keepalive || connection->state != TCP_ESTABLISHED) {
        network_timer_cancel(&connection->keepalive_timer);
        return;
    }
    network_timer_arm(&connection->keepalive_timer,
                      connection->last_received + (uint64_t)connection->settings.keepalive_idle_seconds * 1000);
}

static void connection_timer_expired_keepalive(network_timer_t *timer) {
    tcp_connection_t *connection = NETWORK_CONTAINER(timer, tcp_connection_t, keepalive_timer);
    if (!connection->settings.keepalive || connection->state != TCP_ESTABLISHED) return;
    uint64_t now = network_milliseconds(), idle = (uint64_t)connection->settings.keepalive_idle_seconds * 1000;
    if (now - connection->last_received < idle && !connection->keepalive_probes_sent) { arm_keepalive(connection); return; }
    if (connection->keepalive_probes_sent >= connection->settings.keepalive_probes) {
        connection_fail(connection, ETIMEDOUT);
        return;
    }
    send_segment(connection, &(tcp_segment_t){ connection->send_unacknowledged - 1, TCP_FLAG_ACK, 0, 0 });
    connection->keepalive_probes_sent++;
    network_timer_arm_in(timer, (uint64_t)connection->settings.keepalive_interval_seconds * 1000);
}

/* TIME-WAIT and the orphaned FIN-WAIT-2 timeout both end the connection. */
static void connection_timer_expired_state(network_timer_t *timer) {
    tcp_connection_t *connection = NETWORK_CONTAINER(timer, tcp_connection_t, state_timer);
    tcp_done(connection);
}

static void enter_time_wait(tcp_connection_t *connection) {
    connection->state = TCP_TIME_WAIT;
    network_timer_cancel(&connection->retransmit_timer);
    network_timer_cancel(&connection->persist_timer);
    network_timer_cancel(&connection->keepalive_timer);
    ring_free(&connection->send_queue);
    network_timer_arm_in(&connection->state_timer, TCP_TIME_WAIT_LENGTH);
    connection_wakeup(connection);
}

/* ── Application side ────────────────────────────────────────────────── */

static uint32_t initial_sequence_number(const tcp_connection_t *connection) {
    // RFC 6528: a 4-microsecond clock plus a keyed hash of the connection's addresses.
    return (uint32_t)(system_timer_nanoseconds() / 4000) +
           (uint32_t)tuple_hash(&connection->local_address, connection->local_port, &connection->remote_address, connection->remote_port);
}

int tcp_bind(tcp_connection_t *connection, const ip6_t *address, uint16_t port) {
    if (connection->bound || connection->state != TCP_CLOSED) return -EINVAL;
    if (!ip6_is_any(address) && !ip_address_is_local(address)) return -EADDRNOTAVAIL;
    if (!port) {
        uint32_t range = EPHEMERAL_PORT_LAST - EPHEMERAL_PORT_FIRST + 1, start = network_random() % range;
        for (uint32_t attempt = 0; attempt < range && !port; attempt++) {
            uint16_t candidate = (uint16_t)(EPHEMERAL_PORT_FIRST + (start + attempt) % range);
            if (!port_conflicts(connection, address, candidate)) port = candidate;
        }
        if (!port) return -EADDRINUSE;
    } else if (port_conflicts(connection, address, port)) {
        return -EADDRINUSE;
    }
    connection->local_address = *address;
    connection->local_port = port;
    bind_insert(connection);
    return 0;
}

/* The wildcard of the socket's own kind: :: for IPv6 sockets, the mapped 0.0.0.0 for IPv4 ones. */
static ip6_t wildcard_of(const tcp_connection_t *connection) {
    return connection->settings.ipv6 ? ip6_unspecified() : ip6_from_ip4(IP4_ANY);
}

/* RFC 6056 style: an ephemeral port whose 4-tuple is unused (a bound socket may share it only when the tuple differs). */
static int pick_connect_port(tcp_connection_t *connection, const ip6_t *remote, uint16_t remote_port) {
    uint32_t range = EPHEMERAL_PORT_LAST - EPHEMERAL_PORT_FIRST + 1, start = network_random() % range;
    for (uint32_t attempt = 0; attempt < range; attempt++) {
        uint16_t candidate = (uint16_t)(EPHEMERAL_PORT_FIRST + (start + attempt) % range);
        if (port_conflicts(connection, &connection->local_address, candidate)) continue;
        if (hash_find(&connection->local_address, candidate, remote, remote_port)) continue;
        connection->local_port = candidate;
        bind_insert(connection);
        return 0;
    }
    return -EADDRNOTAVAIL;
}

static void start_connection(tcp_connection_t *connection) {
    update_send_mss(connection);
    connection->congestion_window = 10u * connection->send_mss;   // RFC 6928 initial window, recomputed once the peer MSS is known
    connection->slow_start_threshold = UINT32_MAX;
    connection->initial_send_sequence = initial_sequence_number(connection);
    connection->send_unacknowledged = connection->initial_send_sequence;
    connection->send_next = connection->initial_send_sequence + 1;
    connection->send_base = connection->initial_send_sequence + 1;
    connection->send_maximum = connection->initial_send_sequence;
    connection->last_received = network_milliseconds();
}

/* Linux connects a wildcard to the local host; an IPv6-only socket cannot reach mapped IPv4 peers (tcp_v6_connect). */
static int connect_destination(const tcp_connection_t *connection, const ip6_t *requested, ip6_t *destination) {
    *destination = *requested;
    if (ip6_is_any(requested)) *destination = ip6_is_v4_mapped(requested) ? ip6_from_ip4(IP4_LOOPBACK) : ip6_loopback();
    if (!(versions_of(connection, &connection->local_address) & ip_version_of(destination))) return -ENETUNREACH;
    if (ip_address_is_broadcast(destination)) return -ENETUNREACH;
    return 0;
}

int tcp_connect(tcp_connection_t *connection, const ip6_t *requested, uint16_t port) {
    if (connection->state == TCP_SYN_SENT || connection->state == TCP_SYN_RECEIVED) return -EALREADY;
    if (connection->state != TCP_CLOSED) return -EISCONN;
    if (connection->was_connected || connection->error) return -EISCONN;
    if (!port) return -ECONNREFUSED;
    ip6_t address;
    int result = connect_destination(connection, requested, &address);
    if (result < 0) return result;
    ip6_t source = connection->local_address;
    if (ip6_is_any(&source)) {
        result = ip_route_source(&address, network_interface_find(connection->settings.bound_interface_index), &source, NULL);
        if (result < 0) return result;
        if (ip6_is_any(&source)) return -EADDRNOTAVAIL;
    }
    if (connection->bound && hash_find(&source, connection->local_port, &address, port)) return -EADDRNOTAVAIL;
    int was_bound = connection->bound;
    ip6_t bound_address = connection->local_address;
    connection->local_address = source;
    if (!was_bound) {
        result = pick_connect_port(connection, &address, port);
        if (result < 0) { connection->local_address = bound_address; return result; }
    }
    connection->remote_address = address;
    connection->remote_port = port;
    start_connection(connection);
    connection->state = TCP_SYN_SENT;
    connection->reference_count++;
    connection->stack_reference = 1;
    hash_insert(connection);
    connection->rtt_measuring = 1;
    connection->rtt_sequence = connection->initial_send_sequence;
    connection->rtt_start = network_milliseconds();
    send_syn(connection);
    arm_retransmit(connection);
    return 0;
}

int tcp_listen(tcp_connection_t *connection, int backlog) {
    if (connection->state == TCP_LISTEN) { connection->backlog = backlog; return 0; }
    if (connection->state != TCP_CLOSED || connection->was_connected) return -EINVAL;
    if (!connection->bound) {
        ip6_t wildcard = wildcard_of(connection);
        int result = tcp_bind(connection, &wildcard, 0);
        if (result < 0) return result;
    }
    for (tcp_connection_t *other = bind_buckets[connection->local_port % TCP_BIND_BUCKETS]; other; other = other->bind_next)
        if (other != connection && other->state == TCP_LISTEN && other->local_port == connection->local_port &&
            addresses_overlap(connection, &connection->local_address, other) &&
            !(other->settings.reuse_port && connection->settings.reuse_port)) return -EADDRINUSE;
    connection->state = TCP_LISTEN;
    connection->backlog = backlog < 1 ? 1 : backlog;
    connection->reference_count++;
    connection->stack_reference = 1;
    return 0;
}

tcp_connection_t *tcp_accept(tcp_connection_t *listener) {
    tcp_connection_t *child = listener->accept_head;
    if (!child) return NULL;
    accept_queue_remove(listener, child);
    child->parent = NULL;
    connection_put(listener);
    child->reference_count++;   // the accepting socket's reference
    return child;
}

int64_t tcp_send(tcp_connection_t *connection, const tcp_buffer_t *buffer) {
    if (connection->error) return -tcp_take_error(connection);
    if (connection->fin_requested) return -EPIPE;
    if (connection->state == TCP_SYN_SENT || connection->state == TCP_SYN_RECEIVED) return 0;
    if (connection->state != TCP_ESTABLISHED && connection->state != TCP_CLOSE_WAIT)
        return connection->was_connected ? -EPIPE : -ENOTCONN;
    uint32_t space = ring_space(&connection->send_queue);
    uint32_t taken = (uint32_t)minimum(clamp_length(buffer->length), space);
    if (!taken) return 0;
    if (ring_reserve(&connection->send_queue, taken) < 0) return -ENOBUFS;
    uint32_t start = connection->send_queue.length;
    connection->send_queue.length += taken;
    uint64_t copied = ring_transfer(&connection->send_queue, start, taken, buffer);
    if (copied < taken) {
        connection->send_queue.length = start + (uint32_t)copied;
        if (!copied) return -EFAULT;
    }
    tcp_output(connection);
    return (int64_t)copied;
}

uint64_t tcp_receive_data(tcp_connection_t *connection, const tcp_buffer_t *buffer, int peek) {
    tcp_ring_t *queue = &connection->receive_queue;
    uint32_t wanted = (uint32_t)minimum(clamp_length(buffer->length), queue->length);
    if (!wanted) return 0;
    uint64_t copied = ring_transfer(queue, 0, wanted, buffer);
    if (peek) return copied;
    uint32_t before = receive_window(connection);
    ring_consume(queue, (uint32_t)copied);
    uint32_t after = receive_window(connection);
    // RFC 9293 3.8.6.2.2: announce the opened window once it grew by an MSS or half the buffer.
    uint32_t threshold = minimum(connection->send_mss, queue->limit / 2);
    if (connection->hashed && receives_data(connection->state) && after > connection->advertised_window &&
        after - connection->advertised_window >= threshold && after > before) send_ack(connection);
    return copied;
}

int tcp_shutdown(tcp_connection_t *connection, int read, int write) {
    if (connection->state == TCP_LISTEN) {
        if (read) tcp_close(connection);
        return 0;
    }
    if (connection->state == TCP_CLOSED || connection->state == TCP_SYN_SENT) return -ENOTCONN;
    if (read) {
        connection->read_shut_down = 1;
        connection_wakeup(connection);
    }
    if (write && !connection->fin_requested) {
        connection->fin_requested = 1;
        tcp_output(connection);
        connection_wakeup(connection);
    }
    return 0;
}

static void abort_children(tcp_connection_t *listener) {
    for (int position = 0; position < TCP_CONNECTION_BUCKETS; position++) {
        tcp_connection_t *connection = connection_buckets[position];
        while (connection) {
            tcp_connection_t *next = connection->hash_next;
            if (connection->parent == listener) {
                if (connection->state != TCP_SYN_RECEIVED) send_reset(connection);
                tcp_done(connection);
            }
            connection = next;
        }
    }
}

void tcp_close(tcp_connection_t *connection) {
    connection->orphaned = 1;
    switch (connection->state) {
    case TCP_LISTEN:
        abort_children(connection);
        tcp_done(connection);
        return;
    case TCP_CLOSED:
        bind_remove(connection);
        return;
    case TCP_SYN_SENT:
        tcp_done(connection);
        return;
    case TCP_TIME_WAIT:
    case TCP_LAST_ACK:
    case TCP_CLOSING:
        return;
    default:
        break;
    }
    if (connection->receive_queue.length || connection->settings.linger_abort) {
        // RFC 2525 2.17: closing with unread data (or SO_LINGER 0) resets the connection, as Linux does.
        send_reset(connection);
        ring_free(&connection->receive_queue);
        tcp_done(connection);
        return;
    }
    if (!connection->fin_requested) {
        connection->fin_requested = 1;
        tcp_output(connection);
    }
    if (connection->state == TCP_FIN_WAIT_2) network_timer_arm_in(&connection->state_timer, TCP_FIN_TIMEOUT);
}

void tcp_settings_changed(tcp_connection_t *connection) {
    connection->send_queue.limit = connection->settings.send_buffer;
    connection->receive_queue.limit = connection->settings.receive_buffer;
    if (connection->state == TCP_ESTABLISHED) {
        arm_keepalive(connection);
        update_send_mss(connection);
        tcp_output(connection);
    }
}

tcp_state_t tcp_state(const tcp_connection_t *connection) { return connection->state; }
uint32_t tcp_readable_bytes(const tcp_connection_t *connection) { return connection->receive_queue.length; }
int tcp_receive_finished(const tcp_connection_t *connection) { return connection->fin_received || connection->read_shut_down; }
int tcp_send_space(const tcp_connection_t *connection) { return (int)ring_space(&connection->send_queue); }
int tcp_send_shut_down(const tcp_connection_t *connection) { return connection->fin_requested; }
int tcp_accept_pending(const tcp_connection_t *connection) { return connection->accept_head != NULL; }
int tcp_error(const tcp_connection_t *connection) { return connection->error; }
int tcp_was_connected(const tcp_connection_t *connection) { return connection->was_connected; }
uint32_t tcp_maximum_segment_size(const tcp_connection_t *connection) {
    return connection->was_connected ? connection->send_mss : (connection->settings.user_mss ? connection->settings.user_mss : 536);
}

int tcp_take_error(tcp_connection_t *connection) {
    int error = connection->error;
    connection->error = 0;
    return error;
}

void tcp_local_address(const tcp_connection_t *connection, ip6_t *address, uint16_t *port) {
    *address = connection->local_address;
    *port = connection->local_port;
}

void tcp_remote_address(const tcp_connection_t *connection, ip6_t *address, uint16_t *port) {
    *address = connection->remote_address;
    *port = connection->remote_port;
}

/* ── Input ───────────────────────────────────────────────────────────── */

typedef struct {
    uint32_t sequence, acknowledgment, length;   // length counts SYN and FIN
    uint32_t data_length;
    const uint8_t *data;
    uint16_t window;
    uint8_t  flags;
    uint16_t mss;                                // 0 = no MSS option
} segment_t;

static void parse_options(segment_t *segment, const uint8_t *options, uint32_t length) {
    uint32_t offset = 0;
    while (offset < length) {
        uint8_t kind = options[offset];
        if (kind == TCP_OPTION_END) return;
        if (kind == TCP_OPTION_NOP) { offset++; continue; }
        if (offset + 1 >= length || options[offset + 1] < 2 || offset + options[offset + 1] > length) return;
        if (kind == TCP_OPTION_MSS && options[offset + 1] == 4)
            segment->mss = (uint16_t)(options[offset + 2] << 8 | options[offset + 3]);
        offset += options[offset + 1];
    }
}

static void sample_rtt(tcp_connection_t *connection, uint32_t acknowledgment) {
    if (!connection->rtt_measuring || sequence_less_equal(acknowledgment, connection->rtt_sequence)) return;
    connection->rtt_measuring = 0;
    uint32_t sample = (uint32_t)(network_milliseconds() - connection->rtt_start);
    if (!sample) sample = 1;
    if (!connection->smoothed_rtt) {
        connection->smoothed_rtt = sample;
        connection->rtt_variance = sample / 2;
    } else {
        uint32_t difference = connection->smoothed_rtt > sample ? connection->smoothed_rtt - sample : sample - connection->smoothed_rtt;
        connection->rtt_variance = (3 * connection->rtt_variance + difference) / 4;
        connection->smoothed_rtt = (7 * connection->smoothed_rtt + sample) / 8;
    }
    uint32_t timeout = connection->smoothed_rtt + maximum(1, 4 * connection->rtt_variance);
    connection->retransmission_timeout = minimum(maximum(timeout, TCP_RTO_MINIMUM), TCP_RTO_MAXIMUM);
}

static void become_established(tcp_connection_t *connection, const segment_t *segment) {
    connection->state = TCP_ESTABLISHED;
    connection->was_connected = 1;
    connection->send_window = segment->window;
    connection->maximum_send_window = maximum(connection->maximum_send_window, segment->window);
    connection->send_window_sequence = segment->sequence;
    connection->send_window_acknowledgment = segment->acknowledgment;
    connection->retries = 0;
    connection->retransmission_timeout = connection->smoothed_rtt ? connection->retransmission_timeout : TCP_RTO_INITIAL;
    connection->congestion_window = minimum(10u * connection->send_mss, maximum(2u * connection->send_mss, 14600));
    network_timer_cancel(&connection->retransmit_timer);
    arm_keepalive(connection);
    connection_wakeup(connection);
}

static void listen_receive(tcp_connection_t *listener, const ip_receive_information_t *information, const tcp_header_t *header,
                           const segment_t *segment) {
    if (segment->flags & TCP_FLAG_RST) return;
    if (segment->flags & TCP_FLAG_ACK) { send_reset_reply(information, header, segment->length); return; }
    if (!(segment->flags & TCP_FLAG_SYN) || information->broadcast) return;
    if (listener->accept_count + listener->child_count >= listener->backlog) return;   // full: the peer retries its SYN
    tcp_connection_t *child = connection_allocate(&listener->settings);
    if (!child) return;
    child->local_address = information->destination;
    child->local_port = listener->local_port;
    child->remote_address = information->source;
    child->remote_port = ntohs(header->source_port);
    child->peer_mss = segment->mss ? segment->mss : TCP_DEFAULT_PEER_MSS;
    start_connection(child);
    child->initial_receive_sequence = segment->sequence;
    child->receive_next = segment->sequence + 1;
    child->send_window = segment->window;
    child->send_window_sequence = segment->sequence;
    child->state = TCP_SYN_RECEIVED;
    child->parent = listener;
    listener->reference_count++;
    listener->child_count++;
    child->stack_reference = 1;   // the reference from allocation is the stack's
    hash_insert(child);
    child->rtt_measuring = 1;
    child->rtt_sequence = child->initial_send_sequence;
    child->rtt_start = network_milliseconds();
    send_syn(child);
    arm_retransmit(child);
}

static void syn_sent_receive(tcp_connection_t *connection, const ip_receive_information_t *information, const tcp_header_t *header,
                             const segment_t *segment) {
    int has_ack = (segment->flags & TCP_FLAG_ACK) != 0;
    if (has_ack && (sequence_less_equal(segment->acknowledgment, connection->initial_send_sequence) ||
                    sequence_less(connection->send_next, segment->acknowledgment))) {
        send_reset_reply(information, header, segment->length);
        return;
    }
    if (segment->flags & TCP_FLAG_RST) {
        if (has_ack) connection_fail(connection, ECONNREFUSED);
        return;
    }
    if (!(segment->flags & TCP_FLAG_SYN)) return;
    connection->initial_receive_sequence = segment->sequence;
    connection->receive_next = segment->sequence + 1;
    if (segment->mss) connection->peer_mss = segment->mss;
    update_send_mss(connection);
    if (has_ack) {
        connection->send_unacknowledged = segment->acknowledgment;
        sample_rtt(connection, segment->acknowledgment);
        become_established(connection, segment);
        send_ack(connection);
        tcp_output(connection);
        return;
    }
    connection->state = TCP_SYN_RECEIVED;   // simultaneous open (RFC 9293 3.5)
    connection->send_window = segment->window;
    send_syn(connection);
}

static int segment_acceptable(const tcp_connection_t *connection, const segment_t *segment) {
    uint32_t window = connection->advertised_window ? connection->advertised_window : receive_window(connection);
    uint32_t next = connection->receive_next;
    if (!segment->length) {
        if (!window) return segment->sequence == next;
        return sequence_less_equal(next, segment->sequence) && sequence_less(segment->sequence, next + window);
    }
    if (!window) return 0;
    uint32_t last = segment->sequence + segment->length - 1;
    return (sequence_less_equal(next, segment->sequence) && sequence_less(segment->sequence, next + window)) ||
           (sequence_less_equal(next, last) && sequence_less(last, next + window));
}

/* Trims the segment to the receive window; data before RCV.NXT is dropped (it was already received). */
static void trim_segment(tcp_connection_t *connection, segment_t *segment) {
    if (sequence_less(segment->sequence, connection->receive_next)) {
        uint32_t excess = connection->receive_next - segment->sequence;
        if (segment->flags & TCP_FLAG_SYN) { segment->flags &= (uint8_t)~TCP_FLAG_SYN; segment->sequence++; segment->length--; excess--; }
        uint32_t data_trim = minimum(excess, segment->data_length);
        segment->data += data_trim;
        segment->data_length -= data_trim;
        segment->sequence += data_trim;
        segment->length -= data_trim;
    }
    uint32_t window = maximum(connection->advertised_window, receive_window(connection));
    uint32_t right_edge = connection->receive_next + window;
    if (sequence_less(right_edge, segment->sequence + segment->data_length)) {
        uint32_t keep = sequence_less(segment->sequence, right_edge) ? right_edge - segment->sequence : 0;
        segment->length -= segment->data_length - keep;
        segment->data_length = keep;
        if (segment->flags & TCP_FLAG_FIN) { segment->flags &= (uint8_t)~TCP_FLAG_FIN; segment->length--; }
    }
}

static void process_fin(tcp_connection_t *connection) {
    connection->receive_next++;
    connection->fin_received = 1;
    connection->out_of_order_fin = 0;
    send_ack(connection);
    switch (connection->state) {
    case TCP_SYN_RECEIVED:
    case TCP_ESTABLISHED:
        connection->state = TCP_CLOSE_WAIT;
        break;
    case TCP_FIN_WAIT_1:
        connection->state = TCP_CLOSING;
        break;
    case TCP_FIN_WAIT_2:
        enter_time_wait(connection);
        break;
    default:
        break;
    }
    connection_wakeup(connection);
}

/* Moves out-of-order data that now continues the stream into the receive queue. */
static void drain_out_of_order(tcp_connection_t *connection) {
    while (connection->out_of_order && sequence_less_equal(connection->out_of_order->sequence, connection->receive_next)) {
        network_packet_t *packet = connection->out_of_order;
        connection->out_of_order = packet->next;
        connection->out_of_order_bytes -= packet->length;
        uint32_t skip = connection->receive_next - packet->sequence;
        if (skip < packet->length && ring_append(&connection->receive_queue, packet->data + skip, packet->length - skip) == 0)
            connection->receive_next += packet->length - skip;
        network_packet_free(packet);
    }
    if (connection->out_of_order_fin && connection->out_of_order_fin_sequence == connection->receive_next) process_fin(connection);
}

static void store_out_of_order(tcp_connection_t *connection, const segment_t *segment) {
    if (connection->out_of_order_bytes + segment->data_length > connection->receive_queue.limit) return;
    network_packet_t **link = &connection->out_of_order;
    while (*link && sequence_less((*link)->sequence + (*link)->length, segment->sequence + 1)) link = &(*link)->next;
    uint32_t start = segment->sequence, end = segment->sequence + segment->data_length;
    if (*link && sequence_less_equal((*link)->sequence, start) && sequence_less_equal(end, (*link)->sequence + (*link)->length))
        return;   // already held
    if (*link && sequence_less((*link)->sequence, end)) end = (*link)->sequence;   // keep only the part before the next block
    if (!sequence_less(start, end)) return;
    network_packet_t *packet = network_packet_allocate(0, end - start);
    if (!packet) return;
    memory_copy(packet->data, segment->data, end - start);
    packet->sequence = start;
    packet->next = *link;
    *link = packet;
    connection->out_of_order_bytes += packet->length;
}

static void process_data(tcp_connection_t *connection, const segment_t *segment) {
    if (segment->data_length) {
        if (connection->orphaned) {
            // Nobody will ever read it: Linux answers with RST.
            send_reset(connection);
            connection_fail(connection, ECONNRESET);
            return;
        }
        if (connection->read_shut_down && segment->sequence == connection->receive_next) {
            connection->receive_next += segment->data_length;   // shut down for reading: acknowledged and discarded
        } else if (segment->sequence == connection->receive_next) {
            if (ring_append(&connection->receive_queue, segment->data, segment->data_length) < 0) return;
            connection->receive_next += segment->data_length;
            drain_out_of_order(connection);
            connection_wakeup(connection);
        } else {
            store_out_of_order(connection, segment);
        }
    }
    if (segment->flags & TCP_FLAG_FIN) {
        uint32_t fin_sequence = segment->sequence + segment->data_length;
        if (fin_sequence == connection->receive_next) { process_fin(connection); return; }
        connection->out_of_order_fin = 1;
        connection->out_of_order_fin_sequence = fin_sequence;
    }
    if (segment->data_length || (segment->flags & TCP_FLAG_FIN)) send_ack(connection);
}

static void congestion_on_new_ack(tcp_connection_t *connection, uint32_t acknowledged) {
    uint32_t mss = connection->send_mss;
    if (connection->in_recovery) {
        if (sequence_less_equal(connection->recovery_point, connection->send_unacknowledged)) {
            connection->in_recovery = 0;
            connection->congestion_window = connection->slow_start_threshold;
        } else {
            // RFC 6582 partial acknowledgment: resend the next hole and deflate the window.
            send_segment(connection, &(tcp_segment_t){ connection->send_unacknowledged, TCP_FLAG_ACK, 0, minimum(mss, connection->send_queue.length) });
            connection->congestion_window = connection->congestion_window > acknowledged ? connection->congestion_window - acknowledged + mss : mss;
        }
    } else if (connection->congestion_window < connection->slow_start_threshold) {
        connection->congestion_window += minimum(acknowledged, mss);
    } else {
        connection->congestion_window += maximum(1, mss * mss / connection->congestion_window);
    }
    connection->duplicate_acks = 0;
}

static void congestion_on_duplicate_ack(tcp_connection_t *connection) {
    uint32_t mss = connection->send_mss;
    connection->duplicate_acks++;
    if (connection->duplicate_acks == 3 && !connection->in_recovery) {
        // RFC 5681 3.2 fast retransmit and fast recovery.
        uint32_t in_flight = connection->send_next - connection->send_unacknowledged;
        connection->slow_start_threshold = maximum(in_flight / 2, 2 * mss);
        connection->congestion_window = connection->slow_start_threshold + 3 * mss;
        connection->recovery_point = connection->send_next;
        connection->in_recovery = 1;
        connection->rtt_measuring = 0;
        send_segment(connection, &(tcp_segment_t){ connection->send_unacknowledged, TCP_FLAG_ACK, 0, minimum(mss, connection->send_queue.length) });
    } else if (connection->in_recovery) {
        connection->congestion_window += mss;
        tcp_output(connection);
    }
}

/* Returns 0 when the segment must be dropped. */
static int process_ack(tcp_connection_t *connection, const segment_t *segment) {
    uint32_t acknowledgment = segment->acknowledgment;
    if (sequence_less(connection->send_maximum, acknowledgment)) { send_ack(connection); return 0; }
    uint32_t window_floor = connection->send_unacknowledged - maximum(connection->maximum_send_window, TCP_MAXIMUM_WINDOW);
    if (sequence_less(acknowledgment, window_floor)) { send_ack(connection); return 0; }   // RFC 5961 5.2
    if (sequence_less(connection->send_unacknowledged, acknowledgment)) {
        uint32_t acknowledged = acknowledgment - connection->send_unacknowledged;
        // Only data bytes leave the send queue: not the SYN before send_base, not the FIN after the data.
        uint32_t data_end = connection->fin_sent && sequence_less(connection->fin_sequence, acknowledgment) ? connection->fin_sequence
                                                                                                           : acknowledgment;
        uint32_t consumed = sequence_less(connection->send_base, data_end) ? data_end - connection->send_base : 0;
        consumed = minimum(consumed, connection->send_queue.length);
        ring_consume(&connection->send_queue, consumed);
        connection->send_base += consumed;
        connection->send_unacknowledged = acknowledgment;
        if (sequence_less(connection->send_next, acknowledgment)) connection->send_next = acknowledgment;
        sample_rtt(connection, acknowledgment);
        connection->retries = 0;
        congestion_on_new_ack(connection, acknowledged);
        if (connection->send_unacknowledged == connection->send_maximum) network_timer_cancel(&connection->retransmit_timer);
        else arm_retransmit(connection);
        connection_wakeup(connection);
    } else if (acknowledgment == connection->send_unacknowledged && !segment->data_length && !(segment->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) &&
               segment->window == connection->send_window && connection->send_maximum != connection->send_unacknowledged) {
        congestion_on_duplicate_ack(connection);
    }
    if (sequence_less(connection->send_window_sequence, segment->sequence) ||
        (connection->send_window_sequence == segment->sequence &&
         sequence_less_equal(connection->send_window_acknowledgment, acknowledgment))) {
        int opened = !connection->send_window && segment->window;
        connection->send_window = segment->window;
        connection->maximum_send_window = maximum(connection->maximum_send_window, segment->window);
        connection->send_window_sequence = segment->sequence;
        connection->send_window_acknowledgment = acknowledgment;
        if (opened) network_timer_cancel(&connection->persist_timer);
    }
    int fin_acknowledged = connection->fin_sent && sequence_less(connection->fin_sequence, connection->send_unacknowledged);
    switch (connection->state) {
    case TCP_FIN_WAIT_1:
        if (fin_acknowledged) {
            connection->state = TCP_FIN_WAIT_2;
            if (connection->orphaned) network_timer_arm_in(&connection->state_timer, TCP_FIN_TIMEOUT);
        }
        break;
    case TCP_CLOSING:
        if (fin_acknowledged) { enter_time_wait(connection); return 0; }
        break;
    case TCP_LAST_ACK:
        if (fin_acknowledged) { tcp_done(connection); return 0; }
        break;
    default:
        break;
    }
    return 1;
}

static void connection_receive(tcp_connection_t *connection, const ip_receive_information_t *information,
                               const tcp_header_t *header, segment_t *segment) {
    connection->last_received = network_milliseconds();
    connection->keepalive_probes_sent = 0;
    if (connection->state == TCP_SYN_SENT) { syn_sent_receive(connection, information, header, segment); return; }
    if (connection->state == TCP_TIME_WAIT) {
        // A retransmitted FIN means our last ACK was lost: acknowledge again and restart 2 MSL.
        if ((segment->flags & TCP_FLAG_FIN) && !(segment->flags & TCP_FLAG_RST)) {
            send_ack(connection);
            network_timer_arm_in(&connection->state_timer, TCP_TIME_WAIT_LENGTH);
        } else if (segment->flags & TCP_FLAG_RST && segment->sequence == connection->receive_next) {
            tcp_done(connection);
        }
        return;
    }
    if (!segment_acceptable(connection, segment)) {
        if (!(segment->flags & TCP_FLAG_RST)) send_ack(connection);
        return;
    }
    if (segment->flags & TCP_FLAG_RST) {
        if (segment->sequence != connection->receive_next) { send_ack(connection); return; }   // RFC 5961 3.2 challenge ACK
        if (connection->state == TCP_SYN_RECEIVED && connection->parent) { tcp_done(connection); return; }
        int error = connection->state == TCP_SYN_RECEIVED ? ECONNREFUSED
                  : (connection->state == TCP_CLOSING || connection->state == TCP_LAST_ACK) ? 0 : ECONNRESET;
        if (error) connection_fail(connection, error); else tcp_done(connection);
        return;
    }
    trim_segment(connection, segment);
    if (segment->flags & TCP_FLAG_SYN) { send_ack(connection); return; }   // RFC 5961 4.2
    if (!(segment->flags & TCP_FLAG_ACK)) return;
    if (connection->state == TCP_SYN_RECEIVED) {
        if (!sequence_less(connection->send_unacknowledged, segment->acknowledgment) ||
            sequence_less(connection->send_next, segment->acknowledgment)) {
            send_reset_reply(information, header, segment->length);
            return;
        }
        sample_rtt(connection, segment->acknowledgment);
        become_established(connection, segment);
        tcp_connection_t *parent = connection->parent;
        if (parent) {
            parent->child_count--;
            connection->accept_next = NULL;
            if (parent->accept_tail) parent->accept_tail->accept_next = connection; else parent->accept_head = connection;
            parent->accept_tail = connection;
            parent->accept_count++;
        }
    }
    if (!process_ack(connection, segment)) return;
    if (connection->state == TCP_ESTABLISHED || connection->state == TCP_FIN_WAIT_1 || connection->state == TCP_FIN_WAIT_2) {
        process_data(connection, segment);
        if (connection->state == TCP_CLOSED) return;
    }
    tcp_output(connection);
}

void tcp_receive(const ip_receive_information_t *information, const uint8_t *bytes, uint32_t length) {
    if (length < TCP_HEADER_LENGTH) { ip_count_bad_transport(information); return; }
    const tcp_header_t *header = (const tcp_header_t *)bytes;
    uint32_t header_length = (uint32_t)(header->data_offset >> 4) * 4;
    if (header_length < TCP_HEADER_LENGTH || header_length > length) { ip_count_bad_transport(information); return; }
    ip_flow_t flow = { information->source, information->destination, IP_PROTOCOL_TCP };
    if (information->interface->hardware_type != ARPHRD_LOOPBACK && transport_checksum(&flow, bytes, length) != 0) {
        ip_count_bad_transport(information);
        return;
    }
    if (information->broadcast) return;
    if (tcp_debug_drop_percent && network_random() % 100 < tcp_debug_drop_percent) return;
    segment_t segment = {
        .sequence = ntohl(header->sequence), .acknowledgment = ntohl(header->acknowledgment), .flags = header->flags,
        .window = ntohs(header->window), .data = bytes + header_length, .data_length = length - header_length,
    };
    segment.length = segment.data_length + ((segment.flags & TCP_FLAG_SYN) ? 1 : 0) + ((segment.flags & TCP_FLAG_FIN) ? 1 : 0);
    parse_options(&segment, bytes + TCP_HEADER_LENGTH, header_length - TCP_HEADER_LENGTH);
    uint16_t local_port = ntohs(header->destination_port), remote_port = ntohs(header->source_port);
    tcp_connection_t *connection = hash_find(&information->destination, local_port, &information->source, remote_port);
    if (connection) {
        connection->reference_count++;   // the connection may close while its segment is processed
        connection_receive(connection, information, header, &segment);
        connection_put(connection);
        return;
    }
    tcp_connection_t *listener = listener_find(information, local_port);
    if (listener) listen_receive(listener, information, header, &segment);
    else send_reset_reply(information, header, segment.length);
}

void tcp_icmp_error(const icmp_transport_error_t *error) {
    tcp_connection_t *connection = hash_find(&error->source, error->source_port, &error->destination, error->destination_port);
    if (!connection) return;
    if (error->path_mtu) {
        uint32_t old_mss = connection->send_mss;
        update_send_mss(connection);
        if (connection->send_mss < old_mss && connection->send_next != connection->send_unacknowledged) {
            connection->send_next = connection->send_unacknowledged;
            if (connection->fin_sent && sequence_less_equal(connection->send_next, connection->fin_sequence)) connection->fin_sent = 0;
            tcp_output(connection);
        }
        return;
    }
    if (connection->state == TCP_SYN_SENT && error->fatal) {
        connection_fail(connection, error->error);
        return;
    }
    connection->soft_error = error->error;
}
