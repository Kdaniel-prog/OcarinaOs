/* kernel/net/ip/reassembly.c — fragment queues with a 30 s timeout and a memory limit; overlaps drop the datagram (see docs/kernel/network-stack.md). */
#include "reassembly.h"
#include "net/core/network_timer.h"
#include "mm/heap/heap.h"

#define REASSEMBLY_TIMEOUT          30000
#define REASSEMBLY_QUEUES_MAXIMUM   64     /* bounded: lookups scan at most this many queues */
#define REASSEMBLY_MEMORY_MAXIMUM   (256 * 1024)

struct reassembly_queue {
    struct reassembly_queue    *next;
    reassembly_key_t            key;
    int                         interface_index;
    const reassembly_version_t *version;
    network_packet_t           *fragments;          /* sorted by offset; packet->sequence = byte offset */
    uint32_t                    total_length;       /* payload bytes, known once the last fragment arrived */
    uint32_t                    received_bytes;
    uint32_t                    first_length;
    uint8_t                     first_fragment[REASSEMBLY_SAVED_HEADER];
    network_timer_t             timer;
};

static reassembly_queue_t *queues;
static int queue_count;
static uint32_t fragment_memory;

void reassembly_queue_free(reassembly_queue_t *queue) {
    reassembly_queue_t **link = &queues;
    while (*link != queue) link = &(*link)->next;
    *link = queue->next;
    network_timer_cancel(&queue->timer);
    while (queue->fragments) {
        network_packet_t *fragment = queue->fragments;
        queue->fragments = fragment->next;
        fragment_memory -= fragment->length;
        network_packet_free(fragment);
    }
    queue_count--;
    kfree(queue);
}

static void queue_timer_expired(network_timer_t *timer) {
    reassembly_queue_t *queue = NETWORK_CONTAINER(timer, reassembly_queue_t, timer);
    (*queue->version->failures)++;
    network_interface_t *interface = network_interface_find(queue->interface_index);
    if (queue->first_length && interface) queue->version->timed_out(interface, queue->first_fragment, queue->first_length);
    reassembly_queue_free(queue);
}

static int key_equal(const reassembly_key_t *first, const reassembly_key_t *second) {
    return ip6_equal(&first->source, &second->source) && ip6_equal(&first->destination, &second->destination) &&
           first->identification == second->identification && first->protocol == second->protocol;
}

reassembly_queue_t *reassembly_queue_find(const reassembly_key_t *key, network_interface_t *interface, const reassembly_version_t *version) {
    for (reassembly_queue_t *queue = queues; queue; queue = queue->next)
        if (queue->version == version && key_equal(&queue->key, key)) return queue;
    if (queue_count >= REASSEMBLY_QUEUES_MAXIMUM) return NULL;
    reassembly_queue_t *queue = kmalloc(sizeof(reassembly_queue_t));
    if (!queue) return NULL;
    memory_set(queue, 0, sizeof(reassembly_queue_t));
    queue->key = *key;
    queue->interface_index = interface->index;
    queue->version = version;
    network_timer_initialize(&queue->timer, queue_timer_expired);
    network_timer_arm_in(&queue->timer, REASSEMBLY_TIMEOUT);
    queue->next = queues;
    queues = queue;
    queue_count++;
    return queue;
}

const uint8_t *reassembly_first_fragment(const reassembly_queue_t *queue, uint32_t *length) {
    *length = queue->first_length;
    return queue->first_fragment;
}

static void save_first_fragment(reassembly_queue_t *queue, const reassembly_fragment_t *incoming) {
    uint32_t header_length = incoming->header_length < REASSEMBLY_SAVED_HEADER ? incoming->header_length : REASSEMBLY_SAVED_HEADER;
    uint32_t payload_length = REASSEMBLY_SAVED_HEADER - header_length;
    if (payload_length > incoming->length) payload_length = incoming->length;
    memory_copy(queue->first_fragment, incoming->header, header_length);
    memory_copy(queue->first_fragment + header_length, incoming->payload, payload_length);
    queue->first_length = header_length + payload_length;
}

/* Overlapping fragments are an attack pattern (RFC 5722); Linux drops the whole queue too. */
static int fragment_overlaps(const reassembly_queue_t *queue, network_packet_t *const *link, const network_packet_t *previous,
                             const reassembly_fragment_t *incoming) {
    uint32_t end = incoming->offset + incoming->length;
    return (*link && end > (*link)->sequence) || (previous && previous->sequence + previous->length > incoming->offset) ||
           (queue->total_length && end > queue->total_length);
}

network_packet_t *reassembly_insert(reassembly_queue_t *queue, const reassembly_fragment_t *incoming) {
    uint32_t length = incoming->length, offset = incoming->offset;
    if (!incoming->more) {
        if (queue->total_length && queue->total_length != offset + length) return NULL;
        queue->total_length = offset + length;
    }
    network_packet_t **link = &queue->fragments, *previous = NULL;
    while (*link && (*link)->sequence < offset) { previous = *link; link = &(*link)->next; }
    if (*link && (*link)->sequence == offset && (*link)->length == length) return NULL;   // exact duplicate
    if (fragment_overlaps(queue, link, previous, incoming) || fragment_memory + length > REASSEMBLY_MEMORY_MAXIMUM) {
        (*queue->version->failures)++;
        reassembly_queue_free(queue);
        return NULL;
    }
    network_packet_t *fragment = network_packet_allocate(0, length);
    if (!fragment) return NULL;
    memory_copy(fragment->data, incoming->payload, length);
    fragment->sequence = offset;
    fragment->next = *link;
    *link = fragment;
    fragment_memory += length;
    queue->received_bytes += length;
    if (offset == 0) save_first_fragment(queue, incoming);
    if (!queue->total_length || queue->received_bytes != queue->total_length) return NULL;
    network_packet_t *whole = network_packet_allocate(0, queue->total_length);
    if (whole) for (network_packet_t *part = queue->fragments; part; part = part->next)
        memory_copy(whole->data + part->sequence, part->data, part->length);
    return whole;
}
