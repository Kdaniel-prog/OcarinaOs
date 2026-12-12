/* kernel/net/core/net.h — network stack types and protocol entry points (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>

/* ── Endian helpers ──────────────────────────────────────────────────────── */
static inline uint16_t htons(uint16_t v){return(uint16_t)((v>>8)|(v<<8));}
static inline uint16_t ntohs(uint16_t v){return htons(v);}
static inline uint32_t htonl(uint32_t v){return(v>>24)|((v>>8)&0xFF00)|((v&0xFF00)<<8)|(v<<24);}
static inline uint32_t ntohl(uint32_t v){return htonl(v);}

/* ── MAC / IP ────────────────────────────────────────────────────────────── */
typedef uint8_t  mac_t[6];
typedef uint32_t ip4_t;   /* network byte order */

#define IP4(a,b,c,d) htonl(((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(d))
#define IP4_ANY       0u
#define IP4_BROADCAST 0xFFFFFFFFu

/* QEMU user-mode network gateway */
#define QEMU_GW      IP4(10,0,2,2)

/* ── Ethernet frame ─────────────────────────────────────────────────────── */
#define ETH_P_IP   0x0800
#define ETH_P_ARP  0x0806
#define ETH_HDR_LEN 14

typedef struct __attribute__((packed)) {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;  /* network byte order */
} eth_hdr_t;

/* ── Global network state (one IPv4 configuration, on the bound interface) ── */
extern ip4_t  g_my_ip;
extern ip4_t  g_my_mask;
extern ip4_t  g_my_gw;
extern mac_t  g_my_mac;

/* ── Checksum ────────────────────────────────────────────────────────────── */
static inline uint16_t inet_cksum(const void *data, size_t len){
    const uint16_t *p=(const uint16_t*)data;
    uint32_t s=0;
    while(len>1){s+=*p++;len-=2;}
    if(len) s+=*(const uint8_t*)p;
    while(s>>16) s=(s&0xFFFF)+(s>>16);
    return (uint16_t)~s;
}

/* ── IP protocols ────────────────────────────────────────────────────────── */
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

/* ── Stack entry points ───────────────────────────────────────────────────── */
void net_init(void);   /* after the NIC drivers registered their interfaces; starts the network thread */
/* Interrupt-safe: wakes the network thread to poll the interfaces (NIC interrupts, queued TCP data). */
void network_request_service(void);

/* ── Protocol APIs ────────────────────────────────────────────────────────── */
void arp_init(void);
int  arp_resolve(ip4_t ip, uint8_t mac_address[6]);  /* 0 = resolved, -1 = no reply */
void arp_announce(void);

void ip4_init(void);
void ip4_rx(const uint8_t *pkt, uint16_t len);
int  ip4_send(ip4_t dst, uint8_t proto, const uint8_t *payload, uint16_t plen);

void udp_init(void);
void udp_rx(ip4_t src, const uint8_t *seg, uint16_t len);
int  udp_send(ip4_t dst, uint16_t sport, uint16_t dport,
              const uint8_t *data, uint16_t dlen);

void tcp_init(void);
void tcp_rx(ip4_t src, const uint8_t *seg, uint16_t len);

void dhcp_start(void);
void dhcp_tick(void);
