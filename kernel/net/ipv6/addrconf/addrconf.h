/* kernel/net/ipv6/addrconf/addrconf.h — IPv6 addresses per interface: SLAAC (RFC 4862) with RFC 7217 stable and RFC 8981 temporary addresses, DAD, source selection (RFC 6724) (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"
#include "net/core/network_timer.h"

#define IPV6_ADDRESSES_MAXIMUM   8      /* per interface: link-local, stable, temporaries, DHCPv6, static */
#define IPV6_STABLE_SECRET_BYTES 16
/* Linux IFA_F_* flags (linux/if_addr.h). */
#define IFA_F_TEMPORARY       0x01
#define IFA_F_NODAD           0x02
#define IFA_F_DADFAILED       0x08
#define IFA_F_DEPRECATED      0x20
#define IFA_F_TENTATIVE       0x40
#define IFA_F_PERMANENT       0x80
#define IFA_F_MANAGETEMPADDR  0x100
#define IFA_F_NOPREFIXROUTE   0x200
#define IFA_F_STABLE_PRIVACY  0x800

typedef enum {
    IPV6_ORIGIN_STATIC,          // netlink requests and ::1
    IPV6_ORIGIN_LINK_LOCAL,
    IPV6_ORIGIN_AUTOCONFIGURED,  // SLAAC, RFC 7217 stable
    IPV6_ORIGIN_TEMPORARY,       // RFC 8981
    IPV6_ORIGIN_DHCPV6,
} ipv6_address_origin_t;

typedef struct {
    ip6_t    address;
    uint8_t  prefix_length;
    uint8_t  scope;               // Linux RT_SCOPE_*
    uint8_t  origin;              // ipv6_address_origin_t
    uint8_t  dad_counter;         // RFC 7217 DAD_Counter, or RFC 8981 TEMP_IDGEN_RETRIES used
    uint8_t  dad_probes_sent;
    uint32_t flags;               // IFA_F_*
    uint64_t valid_until, preferred_until;   // network_milliseconds(), 0 = forever
    uint64_t created, updated;
    uint64_t dad_deadline;        // tentative: when the probe counts as unanswered, 0 = not sent yet
    uint64_t regenerate_at;       // temporary: when its successor is made (RFC 8981 3.4), 0 = never
} ipv6_address_t;

struct dhcpv6_client;

typedef struct ipv6_interface {
    int                   interface_index;
    int                   running;                  // autoconfiguration runs: the interface is up with carrier
    ipv6_address_t        addresses[IPV6_ADDRESSES_MAXIMUM];
    int                   address_count;
    network_timer_t       timer;                    // the earliest DAD, lifetime, solicitation or report event
    int                   router_solicitations_left;
    uint64_t              router_solicitation_at;   // 0 = none planned
    uint64_t              report_at;                // MLDv2 report, 0 = none planned
    int                   report_answers_query;
    uint8_t               hop_limit;                // from router advertisements, 0 = IPV6_DEFAULT_HOP_LIMIT
    uint32_t              mtu;                      // advertised link MTU, 0 = the interface MTU
    uint32_t              retransmit_milliseconds;  // RetransTimer
    int                   managed, other_configuration;   // the M and O flags of the last advertisement
    uint32_t              desync_milliseconds;      // RFC 8981 DESYNC_FACTOR
    struct dhcpv6_client *dhcpv6;
} ipv6_interface_t;

/* An address to set; lifetimes in seconds, 0xFFFFFFFF = forever (a preferred lifetime of 0 makes it deprecated). */
typedef struct {
    ip6_t    address;
    uint8_t  prefix_length;
    uint8_t  origin;
    uint32_t flags;
    uint32_t valid_lifetime;
    uint32_t preferred_lifetime;
} ipv6_address_request_t;

/* What a router advertisement says about the link (RFC 4861 4.2); zero fields are unspecified. */
typedef struct {
    ip6_t    router;
    uint32_t router_lifetime;           // seconds
    uint8_t  hop_limit;
    int      managed, other_configuration;
    uint32_t retransmit_milliseconds;
    uint32_t mtu;
} addrconf_advertisement_t;

/* One prefix information option (RFC 4861 4.6.2). */
typedef struct {
    ip6_t    prefix;
    uint8_t  prefix_length;
    int      on_link, autonomous;
    uint32_t valid_lifetime, preferred_lifetime;   // seconds, 0xFFFFFFFF = infinity
} addrconf_prefix_t;

void addrconf_initialize(void);   /* ::1 on lo */
/* The interface went up or down, or got its carrier: starts or stops autoconfiguration. */
void addrconf_interface_changed(network_interface_t *interface);
void addrconf_interface_removed(network_interface_t *interface);
/* A new MAC address: a running interface forgets its addresses and configures them again (Linux NETDEV_CHANGEADDR). */
void addrconf_hardware_address_changed(network_interface_t *interface);
void addrconf_router_advertisement(network_interface_t *interface, const addrconf_advertisement_t *advertisement);
void addrconf_prefix(network_interface_t *interface, const addrconf_prefix_t *prefix);
/* Someone else uses (or probes for) an address that is still tentative here. */
void addrconf_duplicate_detected(network_interface_t *interface, const ip6_t *address);
/* An MLD query asks for a report within maximum_delay milliseconds. */
void addrconf_schedule_report(network_interface_t *interface, uint32_t maximum_delay);

int  ipv6_address_add(network_interface_t *interface, const ipv6_address_request_t *request);
/* New lifetimes for an existing address (RTM_NEWADDR with NLM_F_REPLACE, a renewed lease); 0 or -EADDRNOTAVAIL. */
int  ipv6_address_update(network_interface_t *interface, const ipv6_address_request_t *request);
int  ipv6_address_remove(network_interface_t *interface, const ip6_t *address);
const ipv6_address_t *ipv6_address_find(const network_interface_t *interface, const ip6_t *address);
/* The interface holding address as a usable (not tentative) address, NULL if none. */
network_interface_t *ipv6_address_owner(const ip6_t *address);
/* A usable link-local address of the interface, NULL if none. */
const ipv6_address_t *ipv6_link_local_address(const network_interface_t *interface);
/* The interface receives this multicast group (all-nodes, a solicited-node group of its addresses). */
int  ipv6_interface_listens(const network_interface_t *interface, const ip6_t *group);
/* RFC 6724 source address selection on the outgoing interface; 0 or -EADDRNOTAVAIL. */
int  ipv6_select_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source);
/* ff02::1:ffXX:XXXX for an address (RFC 4291 2.7.1). */
ip6_t ipv6_solicited_node(const ip6_t *address);

/* Address changes for rtnetlink (RTM_NEWADDR and RTM_DELADDR); NULL removes the observer. */
typedef void (*ipv6_address_observer_t)(network_interface_t *interface, const ipv6_address_t *address, int added);
void ipv6_set_address_observer(ipv6_address_observer_t observer);

/* /proc/sys/net/ipv6/conf/default: stable_secret (RFC 7217) and use_tempaddr (RFC 8981: 0 off, 1 make, 2 make and prefer). */
void addrconf_set_stable_secret(const uint8_t secret[IPV6_STABLE_SECRET_BYTES]);
int  addrconf_get_stable_secret(uint8_t secret[IPV6_STABLE_SECRET_BYTES]);   /* 0, or -EIO before one is written */
void addrconf_set_use_temporary(int mode);
int  addrconf_use_temporary(void);
