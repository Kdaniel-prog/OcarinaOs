/* kernel/net/core/packet.c — packet buffers, packet queues and Internet checksums (see docs/drivers/network.md). */
#include "net.h"
#include "../../kernel/mm/heap.h"

network_packet_t *network_packet_allocate(uint32_t headroom, uint32_t length) {
    network_packet_t *packet = kmalloc(sizeof(network_packet_t) + headroom + length);
    if (!packet) return NULL;
    memory_set(packet, 0, sizeof(network_packet_t));
    packet->capacity = headroom + length;
    packet->data = packet->storage + headroom;
    packet->length = length;
    return packet;
}

void network_packet_free(network_packet_t *packet) { kfree(packet); }

void network_packet_queue_append(network_packet_queue_t *queue, network_packet_t *packet) {
    packet->next = NULL;
    if (queue->tail) queue->tail->next = packet; else queue->head = packet;
    queue->tail = packet;
    queue->count++;
    queue->bytes += packet->length;
}

network_packet_t *network_packet_queue_take(network_packet_queue_t *queue) {
    network_packet_t *packet = queue->head;
    if (!packet) return NULL;
    queue->head = packet->next;
    if (!queue->head) queue->tail = NULL;
    queue->count--;
    queue->bytes -= packet->length;
    packet->next = NULL;
    return packet;
}

void network_packet_queue_free_all(network_packet_queue_t *queue) {
    network_packet_t *packet;
    while ((packet = network_packet_queue_take(queue))) network_packet_free(packet);
}

uint32_t checksum_accumulate(uint32_t sum, const void *data, uint32_t length) {
    const uint8_t *bytes = data;
    uint64_t wide_sum = sum;
    for (; length > 1; length -= 2, bytes += 2) wide_sum += (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8);
    if (length) wide_sum += bytes[0];
    while (wide_sum >> 32) wide_sum = (wide_sum & 0xFFFFFFFFu) + (wide_sum >> 32);
    return (uint32_t)wide_sum;
}

uint16_t checksum_finish(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

uint16_t transport_checksum(const ip_flow_t *flow, const void *segment, uint32_t length) {
    uint32_t sum;
    if (ip6_is_v4_mapped(&flow->destination)) {
        struct __attribute__((packed)) { ip4_t source, destination; uint8_t zero, protocol; uint16_t length; } pseudo_header = {
            ip6_to_ip4(&flow->source), ip6_to_ip4(&flow->destination), 0, flow->protocol, htons((uint16_t)length)
        };
        sum = checksum_accumulate(0, &pseudo_header, sizeof(pseudo_header));
    } else {
        struct __attribute__((packed)) { ip6_t source, destination; uint32_t length; uint8_t zero[3], next_header; } pseudo_header = {
            flow->source, flow->destination, htonl(length), { 0, 0, 0 }, flow->protocol
        };
        sum = checksum_accumulate(0, &pseudo_header, sizeof(pseudo_header));
    }
    return checksum_finish(checksum_accumulate(sum, segment, length));
}
