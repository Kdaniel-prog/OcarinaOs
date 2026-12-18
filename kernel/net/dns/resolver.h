/* kernel/net/dns/resolver.h — /etc/resolv.conf from every source of name servers: DHCP, router advertisements (RFC 8106), DHCPv6 (see docs/kernel/network-stack.md, "DHCP and name resolution"). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"

#define RESOLVER_SERVERS_MAXIMUM 3   /* per source and interface, as glibc's MAXNS */

typedef enum {
    RESOLVER_SOURCE_DHCP,                  // listed first: the IPv4 lease
    RESOLVER_SOURCE_DHCPV6,
    RESOLVER_SOURCE_ROUTER_ADVERTISEMENT,
    RESOLVER_SOURCES,
} resolver_source_t;

/* What one source of one interface contributes; it replaces the source's earlier contribution. */
typedef struct {
    const ip6_t *servers;          // IPv4 servers mapped
    int          server_count;     // 0 removes the contribution
    const char  *search_domain;    // NULL = none
    uint32_t     lifetime_seconds; // 0 or 0xFFFFFFFF = until replaced
} resolver_contribution_t;

void resolver_set(network_interface_t *interface, resolver_source_t source, const resolver_contribution_t *contribution);
/* The interface is going away: everything it contributed goes. */
void resolver_interface_removed(network_interface_t *interface);
/* Replaces path with text through a temporary file and rename, so readers never see half a file. */
void network_write_file_atomically(const char *path, const char *temporary_path, const char *text, uint32_t length);
