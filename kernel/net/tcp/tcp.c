/* kernel/net/tcp/tcp.c — TCP per RFC 9293: RFC 7323 scaling and timestamps, RFC 2018/6675 SACK, RFC 8985 RACK-TLP, CUBIC, RFC 6298 RTO, RFC 5961, RFC 6528 (see docs/kernel/network-stack.md, "TCP"). */
#include "tcp.h"
#include "net/tcp/congestion/tcp_cubic.h"
#include "tcp_ranges.h"
#include "net/tcp/recovery/tcp_rack.h"
#include "net/core/network_timer.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/time/system_timer.h"
#include "mm/heap/heap.h"

#define TCP_FLAG_FIN  0x01
#define TCP_FLAG_SYN  0x02
#define TCP_FLAG_RST  0x04
#define TCP_FLAG_PSH  0x08
#define TCP_FLAG_ACK  0x10
#define TCP_HEADER_LENGTH        20
#define TCP_OPTION_END           0
#define TCP_OPTION_NOP           1
#define TCP_OPTION_MSS           2
#define TCP_OPTION_WINDOW_SCALE  3
#define TCP_OPTION_SACK_PERMITTED 4
#define TCP_OPTION_SACK          5
#define TCP_OPTION_TIMESTAMP     8
#define TCP_TIMESTAMP_SPACE      12   // NOP, NOP, kind, length, TSval, TSecr
#define TCP_OPTION_SPACE         40
#define TCP_SACK_BLOCKS_MAXIMUM  4
#define TCP_MAXIMUM_WINDOW_SHIFT 14
#define TCP_DUPLICATE_THRESHOLD  3
#define TCP_INITIAL_WINDOW_SEGMENTS 10
#define TCP_RECEIVE_BUFFER_MAXIMUM 6291456   // Linux tcp_rmem[2]
#define TCP_SEND_BUFFER_MAXIMUM  4194304     // Linux tcp_wmem[2]
#define TCP_PAWS_IDLE_LIMIT      (24ULL * 24 * 3600 * 1000)   // RFC 7323 5.5: 24 days
#define TCP_DEFAULT_PEER_MSS     536
#define TCP_MAXIMUM_WINDOW       65535
#define TCP_MAXIMUM_MSS          (IPV4_MAXIMUM_LENGTH - IPV4_HEADER_LENGTH - TCP_HEADER_LENGTH)
#define TCP_RTO_INITIAL          1000
#define TCP_RTO_MINIMUM          200
#define TCP_RTO_MAXIMUM          120000
#define TCP_LOSS_PROBE_MINIMUM   10       // Linux TCP_TIMEOUT_MIN for the probe timeout
#define TCP_DELAYED_ACK_MAXIMUM  200      // Linux TCP_DELACK_MAX: a peer may hold the ACK of a lone segment this long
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

/* A byte queue that grows on demand up to limit and frees its memory when it empties; out-of-order data waits past length. */
typedef struct {
    uint8_t *data;
    uint32_t capacity, start, length, limit;
    uint32_t extent;   // bytes from start that hold data, out-of-order data included
} tcp_ring_t;

/* TCP_INFO counters (RFC 4898 names in Linux struct tcp_info). */
typedef struct {
    uint64_t bytes_sent, bytes_retransmitted, bytes_acknowledged, bytes_received;
    uint32_t segments_out, segments_in, data_segments_out, data_segments_in;
    uint32_t total_retransmits, timeouts;
    uint64_t last_data_sent, last_data_received, last_ack_received;
} tcp_statistics_t;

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
    uint32_t                initial_receive_sequence, receive_next;
    /* RFC 7323 window scaling and timestamps, RFC 2018 SACK; negotiated on the SYN. */
    int                     window_scaling, timestamps, selective_acknowledgments;
    uint8_t                 send_window_shift, receive_window_shift;
    uint32_t                timestamp_offset, timestamp_recent, last_acknowledgment_sent;
    tcp_ring_t              receive_queue;
    uint32_t                receive_window_edge;       // RCV.NXT + RCV.WND as last advertised: never moves left
    tcp_range_set_t        *received_ranges;           // out-of-order data held in the receive ring
    uint32_t                recent_range_start;        // RFC 2018 4: the range of the latest segment is reported first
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
    int                     in_recovery, congestion_limited;
    tcp_cubic_t             cubic;
    /* RFC 6675 scoreboard; the end is exclusive (HighRxt + 1). */
    tcp_range_set_t        *sacked_ranges;
    uint32_t                high_retransmitted;
    /* RFC 8985 RACK-TLP: time-based loss detection, a reordering timer and tail loss probes share loss_timer. */
    tcp_rack_t              rack;
    network_timer_t         loss_timer;
    int                     loss_timer_probe;                       // the armed loss_timer is a probe timeout, not a reordering wait
    int                     probe_outstanding, probe_retransmitted;
    uint32_t                probe_end;                              // TLP.end_seq
    /* Receive buffer auto-tuning (Linux tcp_rcv_space_adjust); times in microseconds. */
    uint32_t                receive_rtt, receive_rtt_sequence, receive_space, receive_space_copied;
    uint32_t                receive_window_announced;   /* window size in the last ACK (Linux rcv_wnd) */
    uint64_t                receive_rtt_start, receive_space_start;
    tcp_statistics_t        statistics;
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

/* Makes room for needed bytes from start; every byte of the old ring moves, out-of-order data included. */
static int ring_reserve(tcp_ring_t *ring, uint32_t needed) {
    if (needed <= ring->capacity) return 0;
    uint32_t capacity = ring->capacity ? ring->capacity : TCP_RING_MINIMUM;
    while (capacity < needed) capacity *= 2;
    if (capacity > ring->limit && needed <= ring->limit) capacity = ring->limit;
    uint8_t *data = kmalloc(capacity);
    if (!data) return -1;
    uint32_t first_piece = ring->capacity - ring->start;
    if (ring->capacity) {
        memory_copy(data, ring->data + ring->start, first_piece);
        memory_copy(data + first_piece, ring->data, ring->start);
    }
    kfree(ring->data);
    ring->data = data;
    ring->capacity = capacity;
    ring->start = 0;
    return 0;
}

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
    if (ring_reserve(ring, ring->length + length) < 0) return -1;
    uint32_t offset = ring->length;
    ring->length += length;
    ring_transfer(ring, offset, length, &(tcp_buffer_t){ copy_from_kernel, (void *)data, 0, length });
    return 0;
}

static void ring_consume(tcp_ring_t *ring, uint32_t length) {
    if (length > ring->length) length = ring->length;
    ring->length -= length;
    ring->extent = ring->extent > length ? ring->extent - length : 0;
    ring->start = ring->length || ring->extent ? (ring->start + length) % ring->capacity : 0;
    if (!ring->length && !ring->extent) {
        // An idle connection keeps no buffer memory.
        kfree(ring->data);
        ring->data = NULL;
        ring->capacity = 0;
    }
}

static void ring_free(tcp_ring_t *ring) {
    kfree(ring->data);
    ring->data = NULL;
    ring->capacity = ring->length = ring->start = ring->extent = 0;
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
static void connection_timer_expired_loss(network_timer_t *timer);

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
    network_timer_initialize(&connection->loss_timer, connection_timer_expired_loss);
    return connection;
}

tcp_connection_t *tcp_connection_create(const tcp_settings_t *settings) { return connection_allocate(settings); }

static void connection_put(tcp_connection_t *connection) {
    if (--connection->reference_count) return;
    ring_free(&connection->send_queue);
    ring_free(&connection->receive_queue);
    tcp_range_clear(&connection->received_ranges);
    tcp_range_clear(&connection->sacked_ranges);
    tcp_rack_free(&connection->rack);
    kfree(connection);
}

void tcp_connection_release(tcp_connection_t *connection) { connection_put(connection); }
tcp_settings_t *tcp_connection_settings(tcp_connection_t *connection) { return &connection->settings; }

static void cancel_timers(tcp_connection_t *connection) {
    network_timer_cancel(&connection->retransmit_timer);
    network_timer_cancel(&connection->persist_timer);
    network_timer_cancel(&connection->keepalive_timer);
    network_timer_cancel(&connection->state_timer);
    network_timer_cancel(&connection->loss_timer);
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
    tcp_range_clear(&connection->sacked_ranges);
    tcp_rack_free(&connection->rack);
    connection_wakeup(connection);
    connection_put(connection);
}

static void receive_queue_free(tcp_connection_t *connection) {
    ring_free(&connection->receive_queue);
    tcp_range_clear(&connection->received_ranges);
}

static void connection_fail(tcp_connection_t *connection, int error) {
    connection->error = error;
    receive_queue_free(connection);
    tcp_done(connection);
}

/* ── Output ──────────────────────────────────────────────────────────── */

static uint64_t clock_microseconds(void) { return system_timer_nanoseconds() / 1000; }

static uint32_t receive_window(const tcp_connection_t *connection) {
    uint32_t space = connection->read_shut_down ? TCP_MAXIMUM_WINDOW : ring_space(&connection->receive_queue);
    return minimum(space, (uint32_t)TCP_MAXIMUM_WINDOW << connection->receive_window_shift);
}

/* RCV.WND: what the last ACK offered beyond RCV.NXT. */
static uint32_t advertised_window(const tcp_connection_t *connection) {
    return sequence_less(connection->receive_next, connection->receive_window_edge) ? connection->receive_window_edge - connection->receive_next : 0;
}

/* RFC 7323 2.3: the scaled window is rounded, but the right edge never moves left (Linux tcp_select_window). */
static uint32_t window_to_announce(const tcp_connection_t *connection) {
    uint32_t shift = connection->receive_window_shift, unit = 1u << shift;
    uint32_t window = receive_window(connection) >> shift << shift;
    uint32_t offered = (advertised_window(connection) + unit - 1) >> shift << shift;
    return maximum(window, minimum(offered, (uint32_t)TCP_MAXIMUM_WINDOW << shift));
}

/* RFC 7323 2.3: the shift that lets the largest receive buffer be offered (Linux tcp_select_initial_window). */
static uint8_t own_window_shift(const tcp_connection_t *connection) {
    uint32_t space = connection->settings.receive_buffer_locked ? connection->settings.receive_buffer
                                                                : maximum(connection->settings.receive_buffer, TCP_RECEIVE_BUFFER_MAXIMUM);
    uint8_t shift = 0;
    while (shift < TCP_MAXIMUM_WINDOW_SHIFT && ((uint32_t)TCP_MAXIMUM_WINDOW << shift) < space) shift++;
    return shift;
}

static uint32_t timestamp_now(const tcp_connection_t *connection) {
    return (uint32_t)network_milliseconds() + connection->timestamp_offset;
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

static void put_be32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)(value >> 24); bytes[1] = (uint8_t)(value >> 16); bytes[2] = (uint8_t)(value >> 8); bytes[3] = (uint8_t)value;
}

static uint32_t get_be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

/* RFC 7323 3.2: TSval from our clock, TSecr = TS.Recent. */
static uint32_t put_timestamp(const tcp_connection_t *connection, uint8_t *options) {
    options[0] = TCP_OPTION_TIMESTAMP;
    options[1] = 10;
    put_be32(options + 2, timestamp_now(connection));
    put_be32(options + 6, connection->timestamp_recent);
    return 10;
}

/* SYN options in Linux order (MSS, SACK permitted, timestamps, window scale); an active open offers them all. */
static uint32_t syn_options(const tcp_connection_t *connection, uint8_t *options) {
    int offer = connection->state == TCP_SYN_SENT;
    int sack = offer || connection->selective_acknowledgments, stamps = offer || connection->timestamps;
    uint16_t mss = own_mss(connection);
    uint32_t length = 0;
    options[length++] = TCP_OPTION_MSS; options[length++] = 4; options[length++] = (uint8_t)(mss >> 8); options[length++] = (uint8_t)mss;
    if (sack != stamps) { options[length++] = TCP_OPTION_NOP; options[length++] = TCP_OPTION_NOP; }
    if (sack) { options[length++] = TCP_OPTION_SACK_PERMITTED; options[length++] = 2; }
    if (stamps) length += put_timestamp(connection, options + length);
    if (offer || connection->window_scaling) {
        options[length++] = TCP_OPTION_NOP; options[length++] = TCP_OPTION_WINDOW_SCALE; options[length++] = 3;
        options[length++] = connection->receive_window_shift;
    }
    return length;
}

static uint32_t sack_block_count(const tcp_connection_t *connection) {
    if (!connection->selective_acknowledgments) return 0;
    uint32_t space = TCP_OPTION_SPACE - (connection->timestamps ? TCP_TIMESTAMP_SPACE : 0);
    return minimum(tcp_range_count(connection->received_ranges), (space - 4) / 8);
}

static uint32_t put_sack_block(uint8_t *options, const tcp_range_t *range) {
    put_be32(options, range->start);
    put_be32(options + 4, range->end);
    return 8;
}

/* RFC 2018 4: the block of the latest segment first, then the others from the highest down. */
static uint32_t put_sack_blocks(const tcp_connection_t *connection, uint8_t *options) {
    uint32_t count = sack_block_count(connection), length = 4, written = 0;
    if (!count) return 0;
    const tcp_range_set_t *set = connection->received_ranges;
    const tcp_range_t *recent = tcp_range_find(set, connection->recent_range_start);
    options[0] = TCP_OPTION_NOP; options[1] = TCP_OPTION_NOP; options[2] = TCP_OPTION_SACK; options[3] = (uint8_t)(2 + 8 * count);
    if (recent) { length += put_sack_block(options + length, recent); written++; }
    for (uint32_t index = set->count; index > 0 && written < count; index--) {
        if (&set->ranges[index - 1] == recent) continue;
        length += put_sack_block(options + length, &set->ranges[index - 1]);
        written++;
    }
    return length;
}

static uint32_t segment_options(const tcp_connection_t *connection, uint8_t flags, uint8_t *options) {
    if (flags & TCP_FLAG_SYN) return syn_options(connection, options);
    if (flags & TCP_FLAG_RST) return 0;
    uint32_t length = 0;
    if (connection->timestamps) {
        options[0] = TCP_OPTION_NOP; options[1] = TCP_OPTION_NOP;
        length = 2 + put_timestamp(connection, options + 2);
    }
    return length + put_sack_blocks(connection, options + length);
}

/* Payload bytes per segment: the MSS less the options every data segment carries (RFC 6691). */
static uint32_t segment_size(const tcp_connection_t *connection) {
    uint32_t blocks = sack_block_count(connection);
    return connection->send_mss - (connection->timestamps ? TCP_TIMESTAMP_SPACE : 0) - (blocks ? 4 + 8 * blocks : 0);
}

static void count_sent(tcp_connection_t *connection, const tcp_segment_t *segment) {
    tcp_statistics_t *statistics = &connection->statistics;
    statistics->segments_out++;
    if (!segment->length) return;
    statistics->data_segments_out++;
    statistics->bytes_sent += segment->length;
    statistics->last_data_sent = network_milliseconds();
    if (sequence_less(segment->sequence, connection->send_maximum)) {
        statistics->bytes_retransmitted += segment->length;
        statistics->total_retransmits++;
    }
}

static void send_segment(tcp_connection_t *connection, const tcp_segment_t *segment) {
    uint8_t options[TCP_OPTION_SPACE], flags = segment->flags;
    uint32_t option_length = segment_options(connection, flags, options);
    uint32_t sequence = segment->sequence, length = segment->length, header_length = TCP_HEADER_LENGTH + option_length;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, header_length + length);
    if (!packet) return;
    tcp_header_t *header = (tcp_header_t *)packet->data;
    int syn = (flags & TCP_FLAG_SYN) != 0;
    uint32_t window = syn ? minimum(receive_window(connection), TCP_MAXIMUM_WINDOW) : window_to_announce(connection);
    header->source_port = htons(connection->local_port);
    header->destination_port = htons(connection->remote_port);
    header->sequence = htonl(sequence);
    header->acknowledgment = (flags & TCP_FLAG_ACK) ? htonl(connection->receive_next) : 0;
    header->data_offset = (uint8_t)((header_length / 4) << 4);
    header->flags = flags;
    header->window = htons((uint16_t)(syn ? window : window >> connection->receive_window_shift));
    header->checksum = 0;
    header->urgent = 0;
    memory_copy(packet->data + TCP_HEADER_LENGTH, options, option_length);
    if (length) ring_transfer(&connection->send_queue, segment->queue_offset, length,
                              &(tcp_buffer_t){ copy_to_kernel, packet->data + header_length, 0, length });
    ip_flow_t flow = { connection->local_address, connection->remote_address, IP_PROTOCOL_TCP };
    header->checksum = transport_checksum(&flow, packet->data, packet->length);
    if (flags & TCP_FLAG_ACK) {
        connection->receive_window_edge = connection->receive_next + window;
        connection->receive_window_announced = window;
        connection->last_acknowledgment_sent = connection->receive_next;
    }
    count_sent(connection, segment);
    uint32_t end = sequence + length + (syn ? 1 : 0) + ((flags & TCP_FLAG_FIN) ? 1 : 0);
    if (connection->selective_acknowledgments && !syn && end != sequence) tcp_rack_transmitted(&connection->rack, sequence, end, clock_microseconds());
    if (sequence_less(connection->send_maximum, end)) connection->send_maximum = end;
    ip_send_options_t options_for_ip = send_options(connection);
    ip_send(packet, &flow, &options_for_ip);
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

static void start_rtt_measurement(tcp_connection_t *connection) {
    if (connection->rtt_measuring) return;
    connection->rtt_measuring = 1;
    connection->rtt_sequence = connection->send_next;
    connection->rtt_start = network_milliseconds();
}

/* RFC 8985 7.2: two smoothed RTTs after the last send a probe asks the peer to SACK a silent tail; the RTO stays armed behind it. */
static void schedule_loss_probe(tcp_connection_t *connection) {
    if (connection->loss_timer.armed && !connection->loss_timer_probe) return;   // a reordering wait decides first
    uint32_t in_flight = connection->send_next - connection->send_unacknowledged;
    uint32_t timeout = connection->smoothed_rtt ? 2 * connection->smoothed_rtt : TCP_RTO_INITIAL;
    if (in_flight <= connection->send_mss) timeout = maximum(timeout, connection->smoothed_rtt * 3 / 2 + TCP_DELAYED_ACK_MAXIMUM);
    timeout = maximum(timeout, TCP_LOSS_PROBE_MINIMUM);
    int eligible = connection->selective_acknowledgments && in_flight && !connection->in_recovery && !connection->probe_outstanding &&
                   !sequence_less(connection->send_unacknowledged, connection->recovery_point) && timeout < connection->retransmission_timeout;
    if (!eligible) {
        if (connection->loss_timer_probe) network_timer_cancel(&connection->loss_timer);
        return;
    }
    connection->loss_timer_probe = 1;
    network_timer_arm_in(&connection->loss_timer, timeout);
}

/* After a timeout SND.NXT walks back over sent data: SACKed ranges are skipped, and a segment stops before the next one. */
static uint32_t skip_sacked(tcp_connection_t *connection, uint32_t data_end, uint32_t length) {
    if (!sequence_less(connection->send_next, connection->send_maximum)) return length;
    const tcp_range_t *range = tcp_range_after(connection->sacked_ranges, connection->send_next);
    if (!range) return length;
    if (sequence_less_equal(range->start, connection->send_next)) {
        connection->send_next = range->end;
        if (connection->fin_requested && sequence_less(data_end, range->end)) connection->fin_sent = 1;
        return 0;
    }
    return minimum(length, range->start - connection->send_next);
}

/* Sends queued data the windows allow (Nagle unless TCP_NODELAY), then a FIN once the queue is out. */
static void tcp_output(tcp_connection_t *connection) {
    if (!may_send_data(connection->state)) return;
    uint32_t data_end = connection->send_base + connection->send_queue.length, size = segment_size(connection);
    for (;;) {
        uint32_t unsent = sequence_less(connection->send_next, data_end) ? data_end - connection->send_next : 0;
        uint32_t in_flight = connection->send_next - connection->send_unacknowledged;
        uint32_t window = minimum(connection->send_window, connection->congestion_window);
        uint32_t usable = window > in_flight ? window - in_flight : 0;
        uint32_t length = skip_sacked(connection, data_end, minimum(minimum(unsent, usable), size));
        if (!length && unsent && usable && sequence_less(connection->send_next, data_end)) continue;
        if (!length) break;
        int last_piece = length == unsent;
        if (length < size && in_flight && (!connection->settings.no_delay || connection->settings.cork) &&
            !(last_piece && connection->fin_requested)) break;
        if (length < size && connection->settings.cork && !connection->fin_requested) break;
        send_segment(connection, &(tcp_segment_t){ connection->send_next, TCP_FLAG_ACK | (last_piece ? TCP_FLAG_PSH : 0),
                                                   connection->send_next - connection->send_base, length });
        start_rtt_measurement(connection);
        connection->send_next += length;
        if (!connection->retransmit_timer.armed) arm_retransmit(connection);
    }
    // RFC 7661: cwnd only grows while at least half of it is in use.
    connection->congestion_limited = 2ull * (connection->send_next - connection->send_unacknowledged) >= connection->congestion_window;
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
    schedule_loss_probe(connection);
}

/* ── Timers ──────────────────────────────────────────────────────────── */

/* Timeout: one segment, beta ssthresh once (RFC 5681 3.1, RFC 9438 4.8), scoreboard dropped (RFC 2018 8), go-back-N (RFC 6675 5.1). */
static void timeout_recovery(tcp_connection_t *connection) {
    connection->statistics.timeouts++;
    if (connection->retries == 1) {
        uint32_t in_flight = connection->send_maximum - connection->send_unacknowledged;
        connection->slow_start_threshold = tcp_cubic_reduce(&connection->cubic, connection->congestion_window, in_flight, connection->send_mss);
        tcp_cubic_timeout(&connection->cubic);
    }
    connection->congestion_window = connection->send_mss;
    connection->in_recovery = 0;
    connection->duplicate_acks = 0;
    connection->recovery_point = connection->send_maximum;
    connection->high_retransmitted = connection->send_unacknowledged;
    tcp_range_clear(&connection->sacked_ranges);
    connection->send_next = connection->send_unacknowledged;
    connection->probe_outstanding = 0;
    network_timer_cancel(&connection->loss_timer);
}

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
    timeout_recovery(connection);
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
    connection->congestion_window = TCP_INITIAL_WINDOW_SEGMENTS * connection->send_mss;   // RFC 6928 initial window, recomputed once the peer MSS is known
    connection->slow_start_threshold = UINT32_MAX;
    connection->initial_send_sequence = initial_sequence_number(connection);
    connection->send_unacknowledged = connection->initial_send_sequence;
    connection->send_next = connection->initial_send_sequence + 1;
    connection->send_base = connection->initial_send_sequence + 1;
    connection->send_maximum = connection->initial_send_sequence;
    connection->recovery_point = connection->high_retransmitted = connection->initial_send_sequence;
    connection->receive_window_shift = own_window_shift(connection);
    connection->timestamp_offset = network_random();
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
    if (ring_reserve(&connection->send_queue, connection->send_queue.length + taken) < 0) return -ENOBUFS;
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

/* Receive buffer auto-tuning: once per receiver RTT, grow the buffer to twice what the reader took (Linux tcp_rcv_space_adjust). */
static void receive_space_adjust(tcp_connection_t *connection, uint32_t copied) {
    uint64_t now = clock_microseconds();
    connection->receive_space_copied += copied;
    if (!connection->receive_rtt || now - connection->receive_space_start < connection->receive_rtt) return;
    uint32_t taken = connection->receive_space_copied, space = maximum(connection->receive_space, 1);
    if (taken > space) {
        if (!connection->settings.receive_buffer_locked) {
            uint64_t window = 2ull * taken + 16ull * connection->send_mss;
            window += 2 * (window * (taken - space) / space);
            uint32_t limit = (uint32_t)minimum(clamp_length(window), TCP_RECEIVE_BUFFER_MAXIMUM);
            if (limit > connection->receive_queue.limit) connection->receive_queue.limit = limit;
        }
        connection->receive_space = taken;
    }
    connection->receive_space_copied = 0;
    connection->receive_space_start = now;
}

uint64_t tcp_receive_data(tcp_connection_t *connection, const tcp_buffer_t *buffer, int peek) {
    tcp_ring_t *queue = &connection->receive_queue;
    uint32_t wanted = (uint32_t)minimum(clamp_length(buffer->length), queue->length);
    if (!wanted) return 0;
    uint64_t copied = ring_transfer(queue, 0, wanted, buffer);
    if (peek) return copied;
    uint32_t before = receive_window(connection);
    ring_consume(queue, (uint32_t)copied);
    receive_space_adjust(connection, (uint32_t)copied);
    uint32_t after = receive_window(connection), offered = advertised_window(connection);
    // RFC 9293 3.8.6.2.2: announce the opened window once it grew by an MSS or half the buffer.
    uint32_t threshold = minimum(connection->send_mss, queue->limit / 2);
    if (connection->hashed && receives_data(connection->state) && after > offered && after - offered >= threshold && after > before)
        send_ack(connection);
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
        receive_queue_free(connection);
        tcp_done(connection);
        return;
    }
    if (!connection->fin_requested) {
        connection->fin_requested = 1;
        tcp_output(connection);
    }
    if (connection->state == TCP_FIN_WAIT_2) network_timer_arm_in(&connection->state_timer, TCP_FIN_TIMEOUT);
}

/* A buffer the application sized stays at that size; otherwise auto-tuning may have grown it past the setting. */
static uint32_t buffer_limit(uint32_t current, uint32_t setting, int locked) { return locked ? setting : maximum(current, setting); }

void tcp_settings_changed(tcp_connection_t *connection) {
    const tcp_settings_t *settings = &connection->settings;
    connection->send_queue.limit = buffer_limit(connection->send_queue.limit, settings->send_buffer, settings->send_buffer_locked);
    connection->receive_queue.limit = buffer_limit(connection->receive_queue.limit, settings->receive_buffer, settings->receive_buffer_locked);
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
uint32_t tcp_send_buffer(const tcp_connection_t *connection) { return connection->send_queue.limit; }
uint32_t tcp_receive_buffer(const tcp_connection_t *connection) { return connection->receive_queue.limit; }
int tcp_send_shut_down(const tcp_connection_t *connection) { return connection->fin_requested; }
int tcp_accept_pending(const tcp_connection_t *connection) { return connection->accept_head != NULL; }
int tcp_error(const tcp_connection_t *connection) { return connection->error; }
int tcp_was_connected(const tcp_connection_t *connection) { return connection->was_connected; }
uint32_t tcp_maximum_segment_size(const tcp_connection_t *connection) {
    return connection->was_connected ? connection->send_mss : (connection->settings.user_mss ? connection->settings.user_mss : 536);
}

/* Linux TCP_* state numbers (include/net/tcp_states.h) by tcp_state_t. */
static const uint8_t linux_states[] = {
    [TCP_CLOSED] = 7, [TCP_LISTEN] = 10, [TCP_SYN_SENT] = 2, [TCP_SYN_RECEIVED] = 3, [TCP_ESTABLISHED] = 1, [TCP_FIN_WAIT_1] = 4,
    [TCP_FIN_WAIT_2] = 5, [TCP_CLOSE_WAIT] = 8, [TCP_CLOSING] = 11, [TCP_LAST_ACK] = 9, [TCP_TIME_WAIT] = 6,
};

static uint32_t milliseconds_since(uint64_t moment) { return moment ? (uint32_t)(network_milliseconds() - moment) : 0; }
static uint32_t segments_of(uint32_t bytes, uint32_t mss) { return (bytes + mss - 1) / mss; }

static void fill_info_windows(const tcp_connection_t *connection, struct tcp_info *info) {
    uint32_t mss = connection->send_mss;
    info->tcpi_snd_mss = mss;
    info->tcpi_rcv_mss = connection->peer_mss;
    info->tcpi_advmss = own_mss(connection);
    info->tcpi_pmtu = mss + TCP_HEADER_LENGTH + ip_header_length(&connection->remote_address);
    info->tcpi_unacked = segments_of(connection->send_maximum - connection->send_unacknowledged, mss);
    info->tcpi_sacked = segments_of(tcp_range_covered(connection->sacked_ranges, connection->send_unacknowledged, connection->send_maximum), mss);
    info->tcpi_snd_cwnd = segments_of(connection->congestion_window, mss);
    info->tcpi_snd_ssthresh = connection->slow_start_threshold == UINT32_MAX ? 0x7FFFFFFF : segments_of(connection->slow_start_threshold, mss);
    info->tcpi_reordering = TCP_DUPLICATE_THRESHOLD;
    info->tcpi_rcv_space = connection->receive_space;
    info->tcpi_rcv_ssthresh = receive_window(connection);
    info->tcpi_snd_wnd = connection->send_window;
    info->tcpi_rcv_wnd = advertised_window(connection);
    info->tcpi_notsent_bytes = connection->send_base + connection->send_queue.length - connection->send_next;
    info->tcpi_snd_wscale = connection->send_window_shift;
    info->tcpi_rcv_wscale = connection->receive_window_shift;
}

void tcp_get_info(const tcp_connection_t *connection, struct tcp_info *info) {
    const tcp_statistics_t *statistics = &connection->statistics;
    memory_set(info, 0, sizeof(*info));
    info->tcpi_state = linux_states[connection->state];
    info->tcpi_ca_state = connection->in_recovery ? 3 : connection->retries ? 4 : 0;   // TCP_CA_Recovery, TCP_CA_Loss, TCP_CA_Open
    info->tcpi_retransmits = info->tcpi_backoff = (uint8_t)minimum(connection->retries, 255);
    info->tcpi_options = (connection->timestamps ? TCPI_OPT_TIMESTAMPS : 0) | (connection->selective_acknowledgments ? TCPI_OPT_SACK : 0) |
                         (connection->window_scaling ? TCPI_OPT_WSCALE : 0);
    info->tcpi_rto = connection->retransmission_timeout * 1000;
    info->tcpi_rtt = connection->smoothed_rtt * 1000;
    info->tcpi_rttvar = connection->rtt_variance * 1000;
    info->tcpi_rcv_rtt = connection->receive_rtt;
    info->tcpi_last_data_sent = milliseconds_since(statistics->last_data_sent);
    info->tcpi_last_data_recv = milliseconds_since(statistics->last_data_received);
    info->tcpi_last_ack_recv = milliseconds_since(statistics->last_ack_received);
    info->tcpi_total_retrans = statistics->total_retransmits;
    info->tcpi_bytes_sent = statistics->bytes_sent;
    info->tcpi_bytes_retrans = statistics->bytes_retransmitted;
    info->tcpi_bytes_acked = statistics->bytes_acknowledged;
    info->tcpi_bytes_received = statistics->bytes_received;
    info->tcpi_segs_out = statistics->segments_out;
    info->tcpi_segs_in = statistics->segments_in;
    info->tcpi_data_segs_out = statistics->data_segments_out;
    info->tcpi_data_segs_in = statistics->data_segments_in;
    info->tcpi_total_rto = (uint16_t)minimum(statistics->timeouts, UINT16_MAX);
    fill_info_windows(connection, info);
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
    uint32_t window;                             // scaled once the connection is known (never on a SYN)
    uint8_t  flags;
    uint16_t mss;                                // 0 = no MSS option
    int      window_shift;                       // -1 = no window scale option
    int      sack_permitted, has_timestamp;
    uint32_t timestamp_value, timestamp_echo;
    uint32_t sack_count;
    tcp_range_t sack[TCP_SACK_BLOCKS_MAXIMUM];
} segment_t;

static void parse_option(segment_t *segment, const uint8_t *option, uint8_t length) {
    switch (option[0]) {
    case TCP_OPTION_MSS:
        if (length == 4) segment->mss = (uint16_t)(option[2] << 8 | option[3]);
        break;
    case TCP_OPTION_WINDOW_SCALE:
        if (length == 3) segment->window_shift = minimum(option[2], TCP_MAXIMUM_WINDOW_SHIFT);   // RFC 7323 2.3
        break;
    case TCP_OPTION_SACK_PERMITTED:
        if (length == 2) segment->sack_permitted = 1;
        break;
    case TCP_OPTION_TIMESTAMP:
        if (length != 10) break;
        segment->has_timestamp = 1;
        segment->timestamp_value = get_be32(option + 2);
        segment->timestamp_echo = get_be32(option + 6);
        break;
    case TCP_OPTION_SACK:
        if (length < 10 || (length - 2) % 8) break;
        for (uint32_t index = 0; index < (uint32_t)(length - 2) / 8 && index < TCP_SACK_BLOCKS_MAXIMUM; index++)
            segment->sack[segment->sack_count++] = (tcp_range_t){ get_be32(option + 2 + 8 * index), get_be32(option + 6 + 8 * index) };
        break;
    default:
        break;
    }
}

static void parse_options(segment_t *segment, const uint8_t *options, uint32_t length) {
    uint32_t offset = 0;
    segment->window_shift = -1;
    while (offset < length) {
        uint8_t kind = options[offset];
        if (kind == TCP_OPTION_END) return;
        if (kind == TCP_OPTION_NOP) { offset++; continue; }
        if (offset + 1 >= length || options[offset + 1] < 2 || offset + options[offset + 1] > length) return;
        parse_option(segment, options + offset, options[offset + 1]);
        offset += options[offset + 1];
    }
}

/* RFC 7323 2.2, 3.2 and RFC 2018 2: an option is used only when both SYNs carried it. */
static void negotiate_options(tcp_connection_t *connection, const segment_t *segment) {
    connection->timestamps = segment->has_timestamp;
    connection->timestamp_recent = segment->timestamp_value;
    connection->selective_acknowledgments = segment->sack_permitted;
    connection->window_scaling = segment->window_shift >= 0;
    connection->send_window_shift = connection->window_scaling ? (uint8_t)segment->window_shift : 0;
    if (!connection->window_scaling) connection->receive_window_shift = 0;
    connection->receive_window_edge = connection->receive_next;
}

static void sample_rtt(tcp_connection_t *connection, const segment_t *segment) {
    if (!connection->rtt_measuring || sequence_less_equal(segment->acknowledgment, connection->rtt_sequence)) return;
    connection->rtt_measuring = 0;
    // RFC 7323 4.1: with timestamps the echoed TSval times the acknowledged segment.
    uint32_t sample = connection->timestamps && segment->timestamp_echo ? timestamp_now(connection) - segment->timestamp_echo
                                                                         : (uint32_t)(network_milliseconds() - connection->rtt_start);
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
    connection->congestion_window = minimum(TCP_INITIAL_WINDOW_SEGMENTS * connection->send_mss, maximum(2u * connection->send_mss, 14600));
    /* Linux starts from the window it advertises, half the buffer (tcp_adv_win_scale 1): a reader taking a whole window per RTT then grows it. */
    connection->receive_space = minimum(receive_window(connection) / 2, TCP_INITIAL_WINDOW_SEGMENTS * connection->send_mss);
    connection->receive_space_start = clock_microseconds();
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
    negotiate_options(child, segment);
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
    negotiate_options(connection, segment);
    if (segment->mss) connection->peer_mss = segment->mss;
    update_send_mss(connection);
    if (has_ack) {
        connection->send_unacknowledged = segment->acknowledgment;
        sample_rtt(connection, segment);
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
    uint32_t window = advertised_window(connection) ? advertised_window(connection) : receive_window(connection);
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
    uint32_t window = maximum(advertised_window(connection), receive_window(connection));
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

/* Out-of-order data already sits in the ring: a range that now continues the stream just extends it. */
static void drain_out_of_order(tcp_connection_t *connection) {
    tcp_range_remove_below(&connection->received_ranges, connection->receive_next);
    const tcp_range_set_t *set = connection->received_ranges;
    if (set && set->ranges[0].start == connection->receive_next) {
        connection->receive_queue.length += set->ranges[0].end - connection->receive_next;
        connection->receive_next = set->ranges[0].end;
        tcp_range_remove_below(&connection->received_ranges, connection->receive_next);
    }
    if (connection->out_of_order_fin && connection->out_of_order_fin_sequence == connection->receive_next) process_fin(connection);
}

/* Data past a hole goes straight to its place in the ring; the range set remembers what arrived (and feeds SACK). */
static void store_out_of_order(tcp_connection_t *connection, const segment_t *segment) {
    tcp_ring_t *ring = &connection->receive_queue;
    uint32_t offset = ring->length + (segment->sequence - connection->receive_next), end = offset + segment->data_length;
    if (ring_reserve(ring, end) < 0) return;
    const tcp_range_t *range = tcp_range_insert(&connection->received_ranges, segment->sequence, segment->sequence + segment->data_length);
    if (!range) return;
    connection->recent_range_start = range->start;
    ring_transfer(ring, offset, segment->data_length, &(tcp_buffer_t){ copy_from_kernel, (void *)segment->data, 0, segment->data_length });
    ring->extent = maximum(ring->extent, end);
}

/* The receiver's RTT for auto-tuning: the time to receive one whole announced window (Linux tcp_rcv_rtt_measure). */
static void measure_receive_rtt(tcp_connection_t *connection) {
    uint64_t now = clock_microseconds();
    if (connection->receive_rtt_start) {
        if (sequence_less(connection->receive_next, connection->receive_rtt_sequence)) return;
        uint32_t sample = maximum((uint32_t)(now - connection->receive_rtt_start), 1);
        connection->receive_rtt = connection->receive_rtt ? minimum(connection->receive_rtt, sample) : sample;
    }
    connection->receive_rtt_sequence = connection->receive_next + connection->receive_window_announced;
    connection->receive_rtt_start = now;
}

static void receive_in_order(tcp_connection_t *connection, const segment_t *segment) {
    uint32_t before = connection->receive_next;
    if (ring_append(&connection->receive_queue, segment->data, segment->data_length) < 0) return;
    connection->receive_next += segment->data_length;
    drain_out_of_order(connection);
    connection->statistics.bytes_received += connection->receive_next - before;
    measure_receive_rtt(connection);
    connection_wakeup(connection);
}

static void process_data(tcp_connection_t *connection, const segment_t *segment) {
    if (segment->data_length) {
        if (connection->orphaned) {
            // Nobody will ever read it: Linux answers with RST.
            send_reset(connection);
            connection_fail(connection, ECONNRESET);
            return;
        }
        connection->statistics.data_segments_in++;
        connection->statistics.last_data_received = network_milliseconds();
        if (connection->read_shut_down && segment->sequence == connection->receive_next) {
            connection->receive_next += segment->data_length;   // shut down for reading: acknowledged and discarded
        } else if (segment->sequence == connection->receive_next) {
            receive_in_order(connection, segment);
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

/* Linux tcp_sndbuf_expand: the send buffer follows cwnd so that a full window can stay queued. */
static void expand_send_buffer(tcp_connection_t *connection) {
    if (connection->settings.send_buffer_locked) return;
    uint64_t wanted = 2ull * maximum(connection->congestion_window, TCP_INITIAL_WINDOW_SEGMENTS * connection->send_mss);
    uint32_t limit = (uint32_t)minimum(clamp_length(wanted), TCP_SEND_BUFFER_MAXIMUM);
    if (limit > connection->send_queue.limit) connection->send_queue.limit = limit;
}

/* RFC 5681 slow start, then CUBIC; neither grows a window the sender does not use (RFC 7661). */
static void grow_congestion_window(tcp_connection_t *connection, uint32_t acknowledged) {
    if (!connection->congestion_limited) { tcp_cubic_restart(&connection->cubic); return; }
    if (connection->congestion_window < connection->slow_start_threshold) {
        connection->congestion_window += minimum(acknowledged, connection->send_mss);
        return;
    }
    tcp_cubic_state_t state = { connection->congestion_window, connection->send_mss, connection->smoothed_rtt, network_milliseconds() };
    connection->congestion_window = tcp_cubic_avoid(&connection->cubic, &state, acknowledged);
}

/* RFC 9438 4.6: ssthresh = beta * flight size on entering loss recovery; recovery lasts until everything sent is acknowledged. */
static void reduce_slow_start_threshold(tcp_connection_t *connection) {
    uint32_t in_flight = connection->send_maximum - connection->send_unacknowledged;
    connection->slow_start_threshold = tcp_cubic_reduce(&connection->cubic, connection->congestion_window, in_flight, connection->send_mss);
}

static void enter_congestion_recovery(tcp_connection_t *connection) {
    reduce_slow_start_threshold(connection);
    connection->recovery_point = connection->send_maximum;
    connection->in_recovery = 1;
    connection->rtt_measuring = 0;
}

/* Resends from sequence: the FIN alone at its place, else up to length data bytes; returns the sequence space sent. */
static uint32_t retransmit(tcp_connection_t *connection, uint32_t sequence, uint32_t length) {
    uint32_t data_end = connection->send_base + connection->send_queue.length;
    if (!sequence_less(sequence, data_end)) {
        if (!connection->fin_sent) return 0;
        send_segment(connection, &(tcp_segment_t){ connection->fin_sequence, TCP_FLAG_FIN | TCP_FLAG_ACK, 0, 0 });
        return 1;
    }
    length = minimum(length, data_end - sequence);
    uint8_t flags = TCP_FLAG_ACK | (sequence + length == data_end ? TCP_FLAG_PSH : 0);
    send_segment(connection, &(tcp_segment_t){ sequence, flags, sequence - connection->send_base, length });
    return length;
}

/* ── NewReno for peers without SACK (RFC 5681 3.2, RFC 6582) ── */

static void newreno_on_new_ack(tcp_connection_t *connection, uint32_t acknowledged) {
    uint32_t mss = connection->send_mss;
    connection->duplicate_acks = 0;
    if (!connection->in_recovery) { grow_congestion_window(connection, acknowledged); return; }
    if (sequence_less_equal(connection->recovery_point, connection->send_unacknowledged)) {
        connection->in_recovery = 0;
        connection->congestion_window = connection->slow_start_threshold;
        return;
    }
    // RFC 6582 partial acknowledgment: resend the next hole and deflate the window.
    retransmit(connection, connection->send_unacknowledged, segment_size(connection));
    connection->congestion_window = connection->congestion_window > acknowledged ? connection->congestion_window - acknowledged + mss : mss;
}

static void newreno_on_duplicate_ack(tcp_connection_t *connection) {
    connection->duplicate_acks++;
    if (connection->in_recovery) {
        connection->congestion_window += connection->send_mss;
        tcp_output(connection);
        return;
    }
    if (connection->duplicate_acks != TCP_DUPLICATE_THRESHOLD) return;
    if (sequence_less(connection->send_unacknowledged, connection->recovery_point)) return;   // RFC 6582 3.2 step 2
    enter_congestion_recovery(connection);
    connection->congestion_window = connection->slow_start_threshold + TCP_DUPLICATE_THRESHOLD * connection->send_mss;
    retransmit(connection, connection->send_unacknowledged, segment_size(connection));
}

/* ── SACK loss recovery (RFC 6675) ── */

/* Update(): returns whether the ACK SACKed bytes not SACKed before (an RFC 6675 duplicate acknowledgment). */
static int update_scoreboard(tcp_connection_t *connection, const segment_t *segment) {
    uint32_t unacknowledged = connection->send_unacknowledged;
    int newly_sacked = 0;
    tcp_range_remove_below(&connection->sacked_ranges, unacknowledged);
    for (uint32_t index = 0; index < segment->sack_count; index++) {
        uint32_t start = segment->sack[index].start, end = segment->sack[index].end;
        if (!sequence_less(start, end) || !sequence_less(unacknowledged, end) || sequence_less(connection->send_maximum, end)) continue;
        if (sequence_less(start, unacknowledged)) start = unacknowledged;
        uint32_t known = tcp_range_covered(connection->sacked_ranges, start, end);
        if (tcp_range_insert(&connection->sacked_ranges, start, end) && known < end - start) newly_sacked = 1;
    }
    return newly_sacked;
}

static uint32_t highest_sacked(const tcp_connection_t *connection) {
    uint32_t count = tcp_range_count(connection->sacked_ranges);
    return count ? connection->sacked_ranges->ranges[count - 1].end : connection->send_unacknowledged;
}

/* IsLost(): unSACKed bytes below the result have DupThresh ranges or more than (DupThresh - 1) * SMSS SACKed bytes above them. */
static uint32_t duplicate_threshold_boundary(const tcp_connection_t *connection) {
    const tcp_range_set_t *set = connection->sacked_ranges;
    uint32_t count = tcp_range_count(set), sacked = 0, limit = (TCP_DUPLICATE_THRESHOLD - 1) * segment_size(connection);
    for (uint32_t above = 1; above <= count; above++) {
        const tcp_range_t *range = &set->ranges[count - above];
        sacked += range->end - range->start;
        if (above >= TCP_DUPLICATE_THRESHOLD || sacked > limit) return range->start;
    }
    return connection->send_unacknowledged;
}

/* Bytes below the result that are not SACKed are lost: by IsLost(), or because RACK timed out their first transmission. */
static uint32_t lost_boundary(const tcp_connection_t *connection) {
    uint32_t boundary = duplicate_threshold_boundary(connection), rack_lost = connection->rack.lost_end;
    if (rack_lost && sequence_less(boundary, rack_lost) && sequence_less_equal(rack_lost, connection->send_maximum)) return rack_lost;
    return boundary;
}

/* SetPipe(): unSACKed bytes not lost, plus unSACKed bytes retransmitted (below HighRxt). */
static uint32_t pipe_size(const tcp_connection_t *connection) {
    uint32_t unacknowledged = connection->send_unacknowledged, high = connection->send_maximum, lost = lost_boundary(connection);
    uint32_t retransmitted = sequence_less(unacknowledged, connection->high_retransmitted) ? connection->high_retransmitted : unacknowledged;
    return (high - lost) - tcp_range_covered(connection->sacked_ranges, lost, high) +
           (retransmitted - unacknowledged) - tcp_range_covered(connection->sacked_ranges, unacknowledged, retransmitted);
}

/* NextSeg() rules 1 and 3 start at the first unSACKed byte above HighRxt. */
static uint32_t hole_start(const tcp_connection_t *connection) {
    uint32_t unacknowledged = connection->send_unacknowledged;
    uint32_t candidate = sequence_less(unacknowledged, connection->high_retransmitted) ? connection->high_retransmitted : unacknowledged;
    const tcp_range_t *range = tcp_range_find(connection->sacked_ranges, candidate);
    return range ? range->end : candidate;
}

static uint32_t retransmit_hole(tcp_connection_t *connection, uint32_t start) {
    const tcp_range_t *next = tcp_range_after(connection->sacked_ranges, start);
    uint32_t end = next ? next->start : connection->send_maximum;
    uint32_t sent = retransmit(connection, start, minimum(end - start, segment_size(connection)));
    connection->high_retransmitted = start + sent;
    return sent;
}

/* NextSeg() rule 2: one segment of new data the receive window allows. */
static uint32_t send_new_data(tcp_connection_t *connection) {
    uint32_t next = connection->send_next, data_end = connection->send_base + connection->send_queue.length;
    uint32_t window_end = connection->send_unacknowledged + connection->send_window;
    if (!sequence_less(next, data_end) || !sequence_less(next, window_end)) return 0;
    uint32_t length = minimum(minimum(data_end - next, window_end - next), segment_size(connection));
    uint8_t flags = TCP_FLAG_ACK | (next + length == data_end ? TCP_FLAG_PSH : 0);
    send_segment(connection, &(tcp_segment_t){ next, flags, next - connection->send_base, length });
    start_rtt_measurement(connection);
    connection->send_next += length;
    return length;
}

/* A retransmission RACK found lost again goes first: HighRxt has already passed it (RFC 8985 6.2). */
static uint32_t resend_lost_retransmission(tcp_connection_t *connection) {
    tcp_range_t lost;
    if (!tcp_rack_lost_retransmission(&connection->rack, &lost) || !sequence_less(connection->send_unacknowledged, lost.end)) return 0;
    uint32_t start = sequence_less(lost.start, connection->send_unacknowledged) ? connection->send_unacknowledged : lost.start;
    return retransmit(connection, start, minimum(lost.end - start, segment_size(connection)));
}

static uint32_t send_next_segment(tcp_connection_t *connection) {
    uint32_t resent = resend_lost_retransmission(connection);
    if (resent) return resent;
    uint32_t start = hole_start(connection), sacked_end = highest_sacked(connection);
    if (sequence_less(start, lost_boundary(connection)) && sequence_less(start, sacked_end)) return retransmit_hole(connection, start);
    uint32_t sent = send_new_data(connection);
    if (sent) return sent;
    if (sequence_less(start, sacked_end)) return retransmit_hole(connection, start);
    return 0;
}

/* Step (C): send while cwnd - pipe >= 1 SMSS. */
static void sack_transmit(tcp_connection_t *connection) {
    uint32_t pipe = pipe_size(connection);
    while (pipe + segment_size(connection) <= connection->congestion_window) {
        uint32_t sent = send_next_segment(connection);
        if (!sent) break;
        pipe += sent;
    }
    if (!connection->retransmit_timer.armed) arm_retransmit(connection);
}

/* Step 4: cwnd = ssthresh, resend the segment at HighACK + 1, then fill the pipe. */
static void enter_sack_recovery(tcp_connection_t *connection) {
    enter_congestion_recovery(connection);
    connection->congestion_window = connection->slow_start_threshold;
    connection->high_retransmitted = connection->send_unacknowledged;
    retransmit_hole(connection, connection->send_unacknowledged);
    sack_transmit(connection);
}

static void sack_on_ack(tcp_connection_t *connection, uint32_t acknowledged, int newly_sacked) {
    if (acknowledged) connection->duplicate_acks = 0;
    if (connection->in_recovery) {
        if (sequence_less(connection->send_unacknowledged, connection->recovery_point)) sack_transmit(connection);   // (B), (C)
        else connection->in_recovery = 0;   // (A)
        return;
    }
    if (acknowledged) grow_congestion_window(connection, acknowledged);
    if (newly_sacked) connection->duplicate_acks++;
    if (sequence_less(connection->send_unacknowledged, connection->recovery_point)) return;   // RFC 6675 5.1: after a timeout
    if (connection->duplicate_acks >= TCP_DUPLICATE_THRESHOLD || sequence_less(connection->send_unacknowledged, lost_boundary(connection)))
        enter_sack_recovery(connection);
}

/* ── RACK-TLP (RFC 8985) ── */

/* A reordering wait is rounded up to the network timer's milliseconds. */
static void rack_detect_losses(tcp_connection_t *connection, uint64_t now) {
    uint32_t window = tcp_rack_reorder_window(&connection->rack, connection->in_recovery, connection->smoothed_rtt * 1000);
    uint32_t wait = tcp_rack_detect_losses(&connection->rack, now, window);
    if (wait) {
        connection->loss_timer_probe = 0;
        network_timer_arm_in(&connection->loss_timer, (wait + 999) / 1000);
    } else if (connection->loss_timer.armed && !connection->loss_timer_probe) {
        network_timer_cancel(&connection->loss_timer);
    }
}

/* RFC 8985 6.2: the ACK's deliveries move RACK forward, then segments sent long enough before the newest delivered one are lost. */
static void rack_on_ack(tcp_connection_t *connection, const segment_t *segment) {
    uint64_t now = clock_microseconds();
    tcp_rack_acknowledged(&connection->rack, connection->send_unacknowledged, now);
    for (uint32_t index = 0; index < segment->sack_count; index++)
        tcp_rack_sacked(&connection->rack, segment->sack[index].start, segment->sack[index].end, now);
    rack_detect_losses(connection, now);
}

/* RFC 8985 7.4 as Linux tcp_process_tlp_ack: an ACK past a resent probe means the original was lost; a pure duplicate means both arrived. */
static void loss_probe_acknowledged(tcp_connection_t *connection, const segment_t *segment, int progress) {
    if (!connection->probe_outstanding || sequence_less(segment->acknowledgment, connection->probe_end)) return;
    if (connection->probe_retransmitted && sequence_less(connection->probe_end, segment->acknowledgment)) {
        reduce_slow_start_threshold(connection);
        connection->congestion_window = connection->slow_start_threshold;
    } else if (connection->probe_retransmitted && (progress || segment->data_length)) {
        return;
    }
    connection->probe_outstanding = 0;
}

/* RFC 8985 7.3: new data if the peer's window takes it, else the highest segment again; its SACK lets RACK find the lost tail. */
static void send_loss_probe(tcp_connection_t *connection) {
    uint32_t sent = send_new_data(connection);
    connection->probe_retransmitted = !sent;
    tcp_range_t last;
    if (!sent && tcp_rack_last_transmission(&connection->rack, &last))
        sent = retransmit(connection, last.start, minimum(last.end - last.start, segment_size(connection)));
    if (!sent) return;
    connection->probe_outstanding = 1;
    connection->probe_end = connection->send_next;
    arm_retransmit(connection);
}

static void connection_timer_expired_loss(network_timer_t *timer) {
    tcp_connection_t *connection = NETWORK_CONTAINER(timer, tcp_connection_t, loss_timer);
    if (!may_send_data(connection->state) || connection->send_next == connection->send_unacknowledged) return;
    if (connection->loss_timer_probe) {
        if (!connection->in_recovery && !connection->probe_outstanding) send_loss_probe(connection);
        return;
    }
    rack_detect_losses(connection, clock_microseconds());
    if (connection->in_recovery) sack_transmit(connection);
    else if (!sequence_less(connection->send_unacknowledged, connection->recovery_point) &&
             sequence_less(connection->send_unacknowledged, lost_boundary(connection))) enter_sack_recovery(connection);
}

/* A cumulative acknowledgment: data leaves the send queue; returns the bytes newly acknowledged. */
static uint32_t acknowledge_data(tcp_connection_t *connection, const segment_t *segment) {
    uint32_t acknowledgment = segment->acknowledgment, acknowledged = acknowledgment - connection->send_unacknowledged;
    // Only data bytes leave the send queue: not the SYN before send_base, not the FIN after the data.
    uint32_t data_end = connection->fin_sent && sequence_less(connection->fin_sequence, acknowledgment) ? connection->fin_sequence : acknowledgment;
    uint32_t consumed = sequence_less(connection->send_base, data_end) ? data_end - connection->send_base : 0;
    consumed = minimum(consumed, connection->send_queue.length);
    ring_consume(&connection->send_queue, consumed);
    connection->send_base += consumed;
    connection->statistics.bytes_acknowledged += consumed;
    connection->send_unacknowledged = acknowledgment;
    if (sequence_less(connection->send_next, acknowledgment)) connection->send_next = acknowledgment;
    sample_rtt(connection, segment);
    connection->retries = 0;
    if (connection->send_unacknowledged == connection->send_maximum) network_timer_cancel(&connection->retransmit_timer);
    else arm_retransmit(connection);
    connection_wakeup(connection);
    return acknowledged;
}

static void update_send_window(tcp_connection_t *connection, const segment_t *segment) {
    if (!sequence_less(connection->send_window_sequence, segment->sequence) &&
        !(connection->send_window_sequence == segment->sequence &&
          sequence_less_equal(connection->send_window_acknowledgment, segment->acknowledgment))) return;
    int opened = !connection->send_window && segment->window;
    connection->send_window = segment->window;
    connection->maximum_send_window = maximum(connection->maximum_send_window, segment->window);
    connection->send_window_sequence = segment->sequence;
    connection->send_window_acknowledgment = segment->acknowledgment;
    if (opened) network_timer_cancel(&connection->persist_timer);
}

/* Returns 0 when the segment must be dropped. */
static int process_ack(tcp_connection_t *connection, const segment_t *segment) {
    uint32_t acknowledgment = segment->acknowledgment, acknowledged = 0;
    if (sequence_less(connection->send_maximum, acknowledgment)) { send_ack(connection); return 0; }
    uint32_t window_floor = connection->send_unacknowledged - maximum(connection->maximum_send_window, TCP_MAXIMUM_WINDOW);
    if (sequence_less(acknowledgment, window_floor)) { send_ack(connection); return 0; }   // RFC 5961 5.2
    connection->statistics.last_ack_received = network_milliseconds();
    int duplicate = acknowledgment == connection->send_unacknowledged && !segment->data_length &&
                    !(segment->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) && segment->window == connection->send_window &&
                    connection->send_maximum != connection->send_unacknowledged;
    if (sequence_less(connection->send_unacknowledged, acknowledgment)) acknowledged = acknowledge_data(connection, segment);
    update_send_window(connection, segment);
    if (connection->selective_acknowledgments) {
        int newly_sacked = update_scoreboard(connection, segment);
        rack_on_ack(connection, segment);
        loss_probe_acknowledged(connection, segment, acknowledged || newly_sacked);
        sack_on_ack(connection, acknowledged, newly_sacked);
    } else if (acknowledged) newreno_on_new_ack(connection, acknowledged);
    else if (duplicate) newreno_on_duplicate_ack(connection);
    if (acknowledged) expand_send_buffer(connection);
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

/* RFC 7323 5.3 PAWS, and 3.2: once negotiated, a non-RST segment without timestamps is dropped. */
static int timestamps_acceptable(tcp_connection_t *connection, const segment_t *segment, uint64_t idle) {
    if (!connection->timestamps || (segment->flags & TCP_FLAG_RST)) return 1;
    if (!segment->has_timestamp) return 0;
    if (!sequence_less(segment->timestamp_value, connection->timestamp_recent)) return 1;
    if (idle > TCP_PAWS_IDLE_LIMIT) { connection->timestamp_recent = segment->timestamp_value; return 1; }
    send_ack(connection);
    return 0;
}

/* RFC 7323 4.3: TS.Recent follows segments that cover Last.ACK.sent. */
static void update_timestamp_recent(tcp_connection_t *connection, const segment_t *segment) {
    if (connection->timestamps && segment->has_timestamp && !sequence_less(segment->timestamp_value, connection->timestamp_recent) &&
        sequence_less_equal(segment->sequence, connection->last_acknowledgment_sent))
        connection->timestamp_recent = segment->timestamp_value;
}

static void connection_receive(tcp_connection_t *connection, const ip_receive_information_t *information,
                               const tcp_header_t *header, segment_t *segment) {
    uint64_t now = network_milliseconds(), idle = now - connection->last_received;
    connection->last_received = now;
    connection->keepalive_probes_sent = 0;
    connection->statistics.segments_in++;
    if (connection->state == TCP_SYN_SENT) { syn_sent_receive(connection, information, header, segment); return; }
    if (!(segment->flags & TCP_FLAG_SYN)) segment->window <<= connection->send_window_shift;   // RFC 7323 2.2: never on a SYN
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
    if (!timestamps_acceptable(connection, segment, idle)) return;
    if (!segment_acceptable(connection, segment)) {
        if (!(segment->flags & TCP_FLAG_RST)) send_ack(connection);
        return;
    }
    update_timestamp_recent(connection, segment);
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
        sample_rtt(connection, segment);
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
