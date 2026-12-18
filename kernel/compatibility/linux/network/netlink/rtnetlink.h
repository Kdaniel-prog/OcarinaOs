/* kernel/compatibility/linux/network/netlink/rtnetlink.h — NETLINK_ROUTE values and messages shared by the IPv4 and IPv6 handlers (see docs/kernel/linux-abi.md, "Netlink"). */
#pragma once
#include "netlink.h"
#include "net/core/network_interface.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/ipv6/ipv6_route.h"
#include "net/ip/route.h"

/* Linux values (linux/rtnetlink.h, linux/if_link.h, linux/if_addr.h). */
#define RTM_NEWLINK             16
#define RTM_DELLINK             17
#define RTM_GETLINK             18
#define RTM_NEWADDR             20
#define RTM_DELADDR             21
#define RTM_GETADDR             22
#define RTM_NEWROUTE            24
#define RTM_DELROUTE            25
#define RTM_GETROUTE            26
#define RTNLGRP_LINK            1
#define RTNLGRP_IPV4_IFADDR     5
#define IFLA_ADDRESS            1
#define IFLA_BROADCAST          2
#define IFLA_IFNAME             3
#define IFLA_MTU                4
#define IFLA_STATS              7
#define IFLA_TXQLEN             13
#define IFLA_OPERSTATE          16
#define IFLA_LINKMODE           17
#define IFLA_STATS64            23
#define IFLA_CARRIER            33
#define IFLA_PERM_ADDRESS       54
#define IF_OPER_UNKNOWN         0
#define IF_OPER_DOWN            2
#define IF_OPER_UP              6
#define IFA_ADDRESS             1
#define IFA_LOCAL               2
#define IFA_LABEL               3
#define IFA_BROADCAST           4
#define IFA_CACHEINFO           6
#define IFA_FLAGS               8
#define RTA_DST                 1
#define RTA_OIF                 4
#define RTA_GATEWAY             5
#define RTA_PRIORITY            6
#define RTA_PREFSRC             7
#define RTA_TABLE               15
#define RT_TABLE_UNSPEC         0
#define RT_TABLE_LOCAL          255
#define RTN_UNSPEC              0
#define RTN_UNICAST             1
#define RTN_LOCAL               2
#define INFINITY_LIFE_TIME      0xFFFFFFFFu
#define RTNLGRP_IPV6_IFADDR     9

struct ifinfomsg { uint8_t ifi_family; uint8_t pad; uint16_t ifi_type; int32_t ifi_index; uint32_t ifi_flags; uint32_t ifi_change; };
struct ifaddrmsg { uint8_t ifa_family; uint8_t ifa_prefixlen; uint8_t ifa_flags; uint8_t ifa_scope; uint32_t ifa_index; };
struct ifa_cacheinfo { uint32_t ifa_prefered; uint32_t ifa_valid; uint32_t cstamp; uint32_t tstamp; };
struct rtmsg {
    uint8_t rtm_family, rtm_dst_len, rtm_src_len, rtm_tos, rtm_table, rtm_protocol, rtm_scope, rtm_type;
    uint32_t rtm_flags;
};

/* IPv6 addresses and routes as rtnetlink messages (Linux inet6_fill_ifaddr, rt6_fill_node). */
void rtnetlink_ipv6_address_message(netlink_message_t *message, const network_interface_t *interface, const ipv6_address_t *address,
                                    const struct nlmsghdr *header);
void rtnetlink_ipv6_route_message(netlink_message_t *message, const ipv6_route_t *route, const struct nlmsghdr *header);
/* RTM_NEWADDR and RTM_DELADDR (Linux inet6_rtm_newaddr, inet6_rtm_deladdr); 0 or a negative errno. */
int  rtnetlink_ipv6_address_request(const struct nlmsghdr *request);
/* RTM_NEWROUTE and RTM_DELROUTE (Linux inet6_rtm_newroute, inet6_rtm_delroute); 0 or a negative errno. */
int  rtnetlink_ipv6_route_request(const struct nlmsghdr *request);
