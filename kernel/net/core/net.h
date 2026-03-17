/*
 * kernel/net/net.h — Common network types and packet pool
 */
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

/* QEMU user-mode default addresses */
#define QEMU_GW      IP4(10,0,2,2)
#define QEMU_DNS     IP4(10,0,2,3)
#define QEMU_DHCP    IP4(10,0,2,2)

/* ── Ethernet frame ─────────────────────────────────────────────────────── */
#define ETH_ALEN   6
#define ETH_P_IP   0x0800
#define ETH_P_ARP  0x0806
#define ETH_HDR_LEN 14

typedef struct __attribute__((packed)) {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;  /* host byte order after htons */
} eth_hdr_t;

/* ── Packet buffer ───────────────────────────────────────────────────────── */
#define PKT_MAX   1536
typedef struct {
    uint8_t  data[PKT_MAX];
    uint16_t len;
    uint16_t offset;   /* current read position */
} pkt_t;

/* ── Global network state ────────────────────────────────────────────────── */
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
#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

/* ── Stack entry points (called by net_rx_frame) ─────────────────────────── */
void net_init(void);
void net_rx_frame(const uint8_t *frame, uint16_t len);  /* called by e1000 callback */
void net_tick(void);                                     /* call every ~10ms */

/* ── Transmit helpers ─────────────────────────────────────────────────────── */
int  net_send_frame(const uint8_t *frame, uint16_t len);

/* ── Protocol APIs ────────────────────────────────────────────────────────── */
void arp_init(void);
void arp_rx(const uint8_t *frame, uint16_t len);
int  arp_resolve(ip4_t ip, uint8_t mac_out[6]);  /* 0=ok, -1=need to wait */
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
void tcp_tick(void);

void dhcp_start(void);
void dhcp_tick(void);
int  dhcp_done(void);

void dns_init(void);
int  dns_resolve(const char *hostname, ip4_t *out);  /* blocking-ish poll */
