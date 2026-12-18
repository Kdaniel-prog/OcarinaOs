/* kernel/net/ip/ip.c — dual-stack dispatch: transports hand mapped IPv4 or IPv6 addresses to the right IP version (see docs/kernel/network-stack.md, "Dual stack"). */
#include "ip.h"
#include "net/ipv4/icmp/icmp.h"
#include "net/ipv6/icmpv6/icmpv6.h"
#include "compatibility/linux/linux_uapi.h"

int ip_send(network_packet_t *packet, const ip_flow_t *flow, const ip_send_options_t *options) {
    if (ip6_is_v4_mapped(&flow->destination)) {
        ipv4_flow_t ipv4_flow = { ip6_is_any(&flow->source) ? IP4_ANY : ip6_to_ip4(&flow->source), ip6_to_ip4(&flow->destination),
                                  flow->protocol };
        return ipv4_send(packet, &ipv4_flow, options);
    }
    if (ip6_is_v4_mapped(&flow->source) && !ip6_is_any(&flow->source)) { network_packet_free(packet); return -EAFNOSUPPORT; }
    return ipv6_send(packet, flow, options);
}

int ip_route_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source, uint32_t *mtu) {
    if (!ip6_is_v4_mapped(destination)) return ipv6_route_source(destination, interface, source, mtu);
    ip4_t ipv4_source;
    int result = ipv4_route_source(ip6_to_ip4(destination), interface, &ipv4_source, mtu);
    if (result == 0) *source = ip6_from_ip4(ipv4_source);
    return result;
}

int ip_address_is_local(const ip6_t *address) {
    return ip6_is_v4_mapped(address) ? ipv4_address_is_local(ip6_to_ip4(address)) : ipv6_address_is_local(address);
}

int ip_address_is_broadcast(const ip6_t *address) {
    return ip6_is_v4_mapped(address) ? ipv4_address_is_broadcast(ip6_to_ip4(address)) || ip4_is_multicast(ip6_to_ip4(address))
                                     : ip6_is_multicast(address);
}

uint32_t ip_header_length(const ip6_t *destination) {
    return ip6_is_v4_mapped(destination) ? IPV4_HEADER_LENGTH : IPV6_HEADER_LENGTH;
}

void ip_send_port_unreachable(const ip_receive_information_t *information) {
    if (information->broadcast) return;
    if (information->ipv4) icmp_send_error(information->ipv4, ICMP_DESTINATION_UNREACHABLE, ICMP_PORT_UNREACHABLE, 0);
    else icmpv6_send_error(information->ipv6, ICMPV6_DESTINATION_UNREACHABLE, ICMPV6_PORT_UNREACHABLE, 0);
}

void ip_count_bad_transport(const ip_receive_information_t *information) {
    if (information->ipv4) ipv4_drops.bad_transport++;
    else ipv6_drops.bad_transport++;
}

int ip_socket_versions(const ip6_t *local, int ipv6_socket, int v6only) {
    if (ip6_is_v4_mapped(local)) return IP_VERSION_4;
    if (!ipv6_socket) return IP_VERSION_4;
    if (ip6_is_unspecified(local) && !v6only) return IP_VERSION_4 | IP_VERSION_6;
    return IP_VERSION_6;
}

int ip_bind_overlaps(const ip6_t *first, int first_versions, const ip6_t *second, int second_versions) {
    if (!(first_versions & second_versions)) return 0;
    return ip6_is_any(first) || ip6_is_any(second) || ip6_equal(first, second);
}

uint32_t ip_address_to_text(const ip6_t *address, char *text, uint32_t capacity) {
    if (!ip6_is_v4_mapped(address)) return ipv6_address_to_text(address, text, capacity);
    uint32_t host = ntohl(ip6_to_ip4(address)), used = 0;
    for (int octet = 3; octet >= 0; octet--) {
        char digits[3];
        uint32_t value = (host >> (octet * 8)) & 0xFF, count = 0;
        do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
        while (count && used + 1 < capacity) text[used++] = digits[--count];
        if (octet && used + 1 < capacity) text[used++] = '.';
    }
    if (capacity) text[used] = '\0';
    return used;
}
