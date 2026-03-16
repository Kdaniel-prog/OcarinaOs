/*
 * kernel/net/tcpip.c — OcarinaOs minimal TCP/IP stack
 *
 * Protocols implemented (in order of the stack):
 *   Ethernet II  —  frame build / parse
 *   ARP          —  request + reply + 8-entry cache
 *   IPv4         —  send / receive, checksum
 *   ICMP         —  echo-reply only
 *   UDP          —  send only
 *   TCP          —  single connection: connect / send / recv / close
 *   DNS (UDP)    —  single A-record query
 *   HTTP/1.0     —  GET request over TCP
 *
 * Network configuration (QEMU SLIRP):
 *   Our  IP  : 10.0.2.15
 *   Gateway  : 10.0.2.2   (responds to ARP; also DHCP/DNS gateway)
 *   DNS      : 10.0.2.3
 *   Network  : 10.0.2.0/24
 */

#include "tcpip.h"
#include "net/lan.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

extern volatile uint64_t tick_count;   /* 100 Hz PIT */

/* ── Config ───────────────────────────────────────────────────────────────── */
static const uint8_t MY_IP[4]  = {10, 0, 2, 15};
static const uint8_t GW_IP[4]  = {10, 0, 2,  2};
static const uint8_t DNS_IP[4] = {10, 0, 2,  3};
static const uint8_t BC_MAC[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};

static uint8_t g_my_mac[6] = {0};
static uint8_t g_gw_mac[6] = {0};
static int     g_net_ready  = 0;

/* ── Tiny helpers (no libc) ───────────────────────────────────────────────── */
static void tp_memcpy(void *d, const void *s, int n){
    uint8_t *dd=(uint8_t*)d; const uint8_t *ss=(const uint8_t*)s;
    for(int i=0;i<n;i++) dd[i]=ss[i];
}
static void tp_memset(void *d, uint8_t v, int n){
    uint8_t *p=(uint8_t*)d; for(int i=0;i<n;i++) p[i]=v;
}
static int tp_memcmp(const void *a, const void *b, int n){
    const uint8_t *aa=(const uint8_t*)a, *bb=(const uint8_t*)b;
    for(int i=0;i<n;i++) if(aa[i]!=bb[i]) return aa[i]-bb[i];
    return 0;
}
static int tp_strlen(const char *s){ int n=0; while(s[n]) n++; return n; }
static void tp_strcpy(char *d, const char *s){ int i=0; while(s[i]){d[i]=s[i];i++;} d[i]=0; }
static int tp_strcmp(const char *a, const char *b){
    while(*a && *a==*b){a++;b++;} return (unsigned char)*a-(unsigned char)*b;
}

/* Network byte order */
static inline uint16_t htons(uint16_t x){ return (uint16_t)((x>>8)|(x<<8)); }
static inline uint32_t htonl(uint32_t x){
    return ((x>>24)&0xFF)|((x>>8)&0xFF00)|((x<<8)&0xFF0000)|((x<<24)&0xFF000000u);
}
#define ntohs htons
#define ntohl htonl

/* ── Packet workspace ─────────────────────────────────────────────────────── */
static uint8_t g_tx_pkt[1500];
static uint8_t g_rx_pkt[1520];

/* ── Checksum (ones-complement over 16-bit words) ─────────────────────────── */
static uint16_t ip_checksum(const void *data, int len){
    const uint8_t *p = (const uint8_t*)data;
    uint32_t acc = 0;
    for(int i=0;i+1<len;i+=2)
        acc += (uint32_t)((uint16_t)p[i]<<8 | p[i+1]);
    if(len & 1) acc += (uint32_t)p[len-1]<<8;
    while(acc >> 16) acc = (acc & 0xFFFF) + (acc >> 16);
    return (uint16_t)~acc;
}

/* TCP/UDP pseudo-header checksum */
static uint16_t transport_checksum(const uint8_t src[4], const uint8_t dst[4],
                                   uint8_t proto, const void *seg, int seg_len){
    uint8_t pseudo[12];
    tp_memcpy(pseudo,   src, 4);
    tp_memcpy(pseudo+4, dst, 4);
    pseudo[8]  = 0;
    pseudo[9]  = proto;
    pseudo[10] = (uint8_t)(seg_len >> 8);
    pseudo[11] = (uint8_t)(seg_len);
    uint32_t acc = 0;
    for(int i=0;i+1<12;i+=2)
        acc += (uint32_t)((uint16_t)pseudo[i]<<8 | pseudo[i+1]);
    const uint8_t *p = (const uint8_t*)seg;
    for(int i=0;i+1<seg_len;i+=2)
        acc += (uint32_t)((uint16_t)p[i]<<8 | p[i+1]);
    if(seg_len & 1) acc += (uint32_t)p[seg_len-1]<<8;
    while(acc >> 16) acc = (acc & 0xFFFF) + (acc >> 16);
    return (uint16_t)~acc;
}

/* ══════════════════════════════════════════════════════════════════════════
 * ARP
 * ══════════════════════════════════════════════════════════════════════════ */
#define ARP_CACHE_SZ 8
static struct { uint8_t ip[4]; uint8_t mac[6]; int valid; } g_arp[ARP_CACHE_SZ];

static int arp_lookup(const uint8_t ip[4], uint8_t mac_out[6]){
    for(int i=0;i<ARP_CACHE_SZ;i++){
        if(g_arp[i].valid && tp_memcmp(g_arp[i].ip,ip,4)==0){
            tp_memcpy(mac_out, g_arp[i].mac, 6);
            return 0;
        }
    }
    return -1;
}

static void arp_store(const uint8_t ip[4], const uint8_t mac[6]){
    /* Check if already cached */
    for(int i=0;i<ARP_CACHE_SZ;i++){
        if(g_arp[i].valid && tp_memcmp(g_arp[i].ip,ip,4)==0){
            tp_memcpy(g_arp[i].mac, mac, 6);
            return;
        }
    }
    /* Find free slot */
    for(int i=0;i<ARP_CACHE_SZ;i++){
        if(!g_arp[i].valid){
            tp_memcpy(g_arp[i].ip,  ip,  4);
            tp_memcpy(g_arp[i].mac, mac, 6);
            g_arp[i].valid = 1;
            return;
        }
    }
    /* Overwrite slot 0 (LRU not tracked for simplicity) */
    tp_memcpy(g_arp[0].ip,  ip,  4);
    tp_memcpy(g_arp[0].mac, mac, 6);
}

/* Build + send ARP request for target_ip */
static void arp_send_request(const uint8_t target_ip[4]){
    uint8_t *p = g_tx_pkt;
    tp_memset(p, 0, 42);
    /* Ethernet header */
    tp_memcpy(p, BC_MAC, 6);           /* dst: broadcast */
    tp_memcpy(p+6, g_my_mac, 6);       /* src: our MAC */
    p[12]=0x08; p[13]=0x06;            /* EtherType: ARP */
    /* ARP payload (28 bytes) */
    p[14]=0x00; p[15]=0x01;  /* HTYPE: Ethernet */
    p[16]=0x08; p[17]=0x00;  /* PTYPE: IPv4 */
    p[18]=6; p[19]=4;         /* HLEN, PLEN */
    p[20]=0x00; p[21]=0x01;   /* OPER: request */
    tp_memcpy(p+22, g_my_mac, 6);      /* sender MAC */
    tp_memcpy(p+28, MY_IP, 4);         /* sender IP */
    tp_memset(p+32, 0, 6);             /* target MAC: unknown */
    tp_memcpy(p+38, target_ip, 4);     /* target IP */
    lan_send_raw(p, 42);
}

/* Send ARP reply */
static void arp_send_reply(const uint8_t dst_mac[6], const uint8_t dst_ip[4]){
    uint8_t *p = g_tx_pkt;
    tp_memset(p, 0, 42);
    tp_memcpy(p,    dst_mac, 6);
    tp_memcpy(p+6,  g_my_mac, 6);
    p[12]=0x08; p[13]=0x06;
    p[14]=0x00; p[15]=0x01;
    p[16]=0x08; p[17]=0x00;
    p[18]=6; p[19]=4;
    p[20]=0x00; p[21]=0x02;  /* OPER: reply */
    tp_memcpy(p+22, g_my_mac, 6);
    tp_memcpy(p+28, MY_IP, 4);
    tp_memcpy(p+32, dst_mac, 6);
    tp_memcpy(p+38, dst_ip, 4);
    lan_send_raw(p, 42);
}

/* Resolve IP to MAC, blocking up to ~2 s */
static int arp_resolve(const uint8_t ip[4], uint8_t mac_out[6]){
    if(arp_lookup(ip, mac_out) == 0) return 0;
    arp_send_request(ip);
    uint64_t t0 = tick_count;
    while(tick_count - t0 < 200){   /* 2 s */
        int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
        if(n < 42) { __asm__ volatile("pause"); continue; }
        uint8_t *p = g_rx_pkt;
        if(p[12]!=0x08||p[13]!=0x06) continue;  /* not ARP */
        if(p[20]!=0x00||p[21]!=0x02) continue;  /* not reply */
        if(tp_memcmp(p+28, ip, 4) != 0) continue; /* not from target */
        arp_store(ip, p+22);
        tp_memcpy(mac_out, p+22, 6);
        return 0;
    }
    return -1;
}

/* ══════════════════════════════════════════════════════════════════════════
 * IPv4 send
 * ══════════════════════════════════════════════════════════════════════════ */
static uint16_t g_ip_id = 0x1000;

/* Build and send an IPv4 packet.
 * dst_ip: destination.  payload is the transport payload (no IP header).
 * proto: 6=TCP, 17=UDP, 1=ICMP. */
static int ip_send(const uint8_t dst_ip[4], uint8_t proto,
                   const void *payload, int pay_len){
    /* Resolve destination MAC (use gateway for non-local) */
    uint8_t dst_mac[6];
    /* Same subnet? 10.0.2.x — always via gateway for simplicity */
    int is_local = (dst_ip[0]==10 && dst_ip[1]==0 && dst_ip[2]==2);
    const uint8_t *router = is_local ? dst_ip : GW_IP;
    if(arp_lookup(router, dst_mac) != 0){
        if(arp_resolve(router, dst_mac) != 0){
            serial_puts("[NET] ARP failed\n");
            return -1;
        }
    }

    int total = 14 + 20 + pay_len;
    if(total > (int)sizeof(g_tx_pkt)) return -1;

    uint8_t *p = g_tx_pkt;
    tp_memset(p, 0, total);

    /* Ethernet */
    tp_memcpy(p,   dst_mac, 6);
    tp_memcpy(p+6, g_my_mac, 6);
    p[12]=0x08; p[13]=0x00;

    /* IPv4 */
    uint8_t *ip = p + 14;
    ip[0] = 0x45;           /* version=4, ihl=5 */
    ip[1] = 0;              /* DSCP/ECN */
    uint16_t tot = (uint16_t)(20 + pay_len);
    ip[2] = (uint8_t)(tot>>8); ip[3] = (uint8_t)tot;
    ip[4] = (uint8_t)(g_ip_id>>8); ip[5] = (uint8_t)g_ip_id++;
    ip[6] = 0x40; ip[7] = 0;  /* DF flag */
    ip[8] = 64;  ip[9] = proto;
    ip[10]= 0;   ip[11]= 0;   /* checksum (fill below) */
    tp_memcpy(ip+12, MY_IP,  4);
    tp_memcpy(ip+16, dst_ip, 4);
    uint16_t csum = ip_checksum(ip, 20);
    ip[10] = (uint8_t)(csum>>8); ip[11] = (uint8_t)csum;

    tp_memcpy(p + 34, payload, pay_len);
    return lan_send_raw(p, (uint16_t)total);
}

/* ══════════════════════════════════════════════════════════════════════════
 * ICMP echo reply
 * ══════════════════════════════════════════════════════════════════════════ */
static void icmp_handle(const uint8_t src_ip[4], const uint8_t *icmp, int len){
    if(len < 8) return;
    if(icmp[0] != 8) return;  /* only echo request */
    /* Build reply */
    uint8_t reply[64];
    if(len > 64) len = 64;
    tp_memcpy(reply, icmp, len);
    reply[0] = 0; reply[1] = 0; reply[2] = 0; reply[3] = 0; /* type=0, code=0, csum=0 */
    uint16_t cs = ip_checksum(reply, len);
    reply[2]=(uint8_t)(cs>>8); reply[3]=(uint8_t)cs;
    ip_send(src_ip, 1, reply, len);
}

/* ══════════════════════════════════════════════════════════════════════════
 * UDP send
 * ══════════════════════════════════════════════════════════════════════════ */
static int udp_send(const uint8_t dst_ip[4], uint16_t src_port, uint16_t dst_port,
                    const void *data, int len){
    int seg_len = 8 + len;
    uint8_t seg[1024];
    if(seg_len > (int)sizeof(seg)) return -1;
    tp_memset(seg, 0, 8);
    seg[0]=(uint8_t)(src_port>>8); seg[1]=(uint8_t)src_port;
    seg[2]=(uint8_t)(dst_port>>8); seg[3]=(uint8_t)dst_port;
    seg[4]=(uint8_t)(seg_len>>8);  seg[5]=(uint8_t)seg_len;
    tp_memcpy(seg+8, data, len);
    uint16_t cs = transport_checksum(MY_IP, dst_ip, 17, seg, seg_len);
    seg[6]=(uint8_t)(cs>>8); seg[7]=(uint8_t)cs;
    return ip_send(dst_ip, 17, seg, seg_len);
}

/* ══════════════════════════════════════════════════════════════════════════
 * DNS (UDP, single A-record query)
 * ══════════════════════════════════════════════════════════════════════════ */
#define DNS_PORT 53
static uint16_t g_dns_xid = 0x4F5E;

/* Encode hostname into DNS label format in buf; returns bytes written */
static int dns_encode_name(const char *host, uint8_t *buf){
    int pos = 0;
    const char *p = host;
    while(*p){
        const char *dot = p;
        while(*dot && *dot != '.') dot++;
        int llen = (int)(dot - p);
        buf[pos++] = (uint8_t)llen;
        for(int i=0;i<llen;i++) buf[pos++] = (uint8_t)p[i];
        p = dot;
        if(*p == '.') p++;
    }
    buf[pos++] = 0; /* root label */
    return pos;
}

int net_dns_lookup(const char *hostname, uint8_t ip_out[4]){
    /* If hostname is already an IP, parse it */
    uint8_t parsed[4]; int dots=0, ok=1, v=0, idx=0;
    for(const char *c=hostname; ; c++){
        if(*c>='0'&&*c<='9'){ v=v*10+(*c-'0'); if(v>255){ok=0;break;} }
        else if(*c=='.'||*c==0){
            if(idx>=4){ok=0;break;}
            parsed[idx++]=(uint8_t)v; v=0; dots++;
            if(*c==0) break;
        } else { ok=0; break; }
    }
    if(ok && dots==4){ tp_memcpy(ip_out, parsed, 4); return 0; }

    /* Build DNS query */
    uint8_t q[512]; int pos = 0;
    uint16_t xid = g_dns_xid++;
    q[pos++]=(uint8_t)(xid>>8); q[pos++]=(uint8_t)xid; /* ID */
    q[pos++]=0x01; q[pos++]=0x00;  /* flags: RD */
    q[pos++]=0x00; q[pos++]=0x01;  /* QDCOUNT=1 */
    q[pos++]=0x00; q[pos++]=0x00;  /* ANCOUNT=0 */
    q[pos++]=0x00; q[pos++]=0x00;  /* NSCOUNT=0 */
    q[pos++]=0x00; q[pos++]=0x00;  /* ARCOUNT=0 */
    pos += dns_encode_name(hostname, q+pos);
    q[pos++]=0x00; q[pos++]=0x01;  /* QTYPE=A */
    q[pos++]=0x00; q[pos++]=0x01;  /* QCLASS=IN */

    udp_send(DNS_IP, 5353, DNS_PORT, q, pos);

    /* Wait for response */
    uint64_t t0 = tick_count;
    while(tick_count - t0 < 300){  /* 3 s */
        int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
        if(n < 42) { __asm__ volatile("pause"); continue; }
        uint8_t *eth = g_rx_pkt;
        if(eth[12]!=0x08||eth[13]!=0x00) continue; /* not IPv4 */
        uint8_t *ip  = eth + 14;
        int ihl = (ip[0] & 0xF) * 4;
        if(ip[9] != 17) continue;  /* not UDP */
        uint8_t *udp = ip + ihl;
        /* src port == 53 */
        if(udp[0]!=0 || udp[1]!=DNS_PORT) continue;
        uint8_t *dns = udp + 8;
        int dlen = n - 14 - ihl - 8;
        if(dlen < 12) continue;
        uint16_t rid = (uint16_t)((uint16_t)dns[0]<<8 | dns[1]);
        if(rid != xid) continue;
        int ancount = (dns[6]<<8)|dns[7];
        if(ancount == 0) return -1;
        /* Skip question section */
        int off = 12;
        /* Skip QNAME */
        while(off < dlen && dns[off]){ off += dns[off]+1; }
        off += 5; /* null + QTYPE(2) + QCLASS(2) */
        /* Parse answer records */
        for(int a=0; a<ancount && off+12<=dlen; a++){
            /* Skip name (may be pointer) */
            if((dns[off]&0xC0)==0xC0){ off+=2; }
            else { while(off<dlen && dns[off]){ off+=dns[off]+1; } off++; }
            uint16_t type  = (uint16_t)((uint16_t)dns[off]<<8|dns[off+1]); off+=2;
            off+=2; /* class */
            off+=4; /* TTL */
            uint16_t rdlen = (uint16_t)((uint16_t)dns[off]<<8|dns[off+1]); off+=2;
            if(type==1 && rdlen==4){
                tp_memcpy(ip_out, dns+off, 4);
                return 0;
            }
            off += rdlen;
        }
        return -1;
    }
    return -1;
}

/* ══════════════════════════════════════════════════════════════════════════
 * TCP — single connection state machine
 * ══════════════════════════════════════════════════════════════════════════ */
#define TCP_CLOSED      0
#define TCP_SYN_SENT    1
#define TCP_ESTABLISHED 2
#define TCP_FIN_WAIT    3
#define TCP_CLOSE_WAIT  4

static struct {
    int      state;
    uint8_t  dst_ip[4];
    uint16_t dst_port;
    uint16_t src_port;
    uint32_t seq;    /* our next SEQ to send */
    uint32_t ack;    /* next ACK we expect to send */
    uint8_t  rx_buf[16384];
    int      rx_len;
} g_tcp;

static uint16_t g_src_port_seq = 49152;

/* Build and send a TCP segment */
static void tcp_send_seg(uint8_t flags, const void *data, int data_len){
    uint8_t seg[40 + 1460];
    int hdr = 20;  /* no options */
    int total = hdr + data_len;
    if(total > (int)sizeof(seg)) data_len = (int)sizeof(seg) - hdr;
    tp_memset(seg, 0, hdr);
    seg[0]=(uint8_t)(g_tcp.src_port>>8); seg[1]=(uint8_t)g_tcp.src_port;
    seg[2]=(uint8_t)(g_tcp.dst_port>>8); seg[3]=(uint8_t)g_tcp.dst_port;
    /* SEQ */
    uint32_t s = htonl(g_tcp.seq);
    tp_memcpy(seg+4, &s, 4);
    /* ACK */
    uint32_t a = htonl(g_tcp.ack);
    tp_memcpy(seg+8, &a, 4);
    seg[12] = (uint8_t)(hdr/4)<<4;  /* data offset */
    seg[13] = flags;
    seg[14] = 0xFF; seg[15] = 0xFF; /* window = 65535 */
    /* checksum placeholder */
    seg[16]=0; seg[17]=0;
    if(data_len > 0) tp_memcpy(seg+hdr, data, data_len);
    uint16_t cs = transport_checksum(MY_IP, g_tcp.dst_ip, 6, seg, total);
    seg[16]=(uint8_t)(cs>>8); seg[17]=(uint8_t)cs;
    ip_send(g_tcp.dst_ip, 6, seg, total);
}

/* Process incoming TCP segment (returns 1 if state changed) */
static int tcp_rx(const uint8_t src_ip[4], const uint8_t *seg, int len){
    if(len < 20) return 0;
    uint16_t sp = (uint16_t)((uint16_t)seg[0]<<8|seg[1]);
    uint16_t dp = (uint16_t)((uint16_t)seg[2]<<8|seg[3]);
    if(dp != g_tcp.src_port || sp != g_tcp.dst_port) return 0;
    if(tp_memcmp(src_ip, g_tcp.dst_ip, 4) != 0) return 0;

    uint32_t seq_be, ack_be;
    tp_memcpy(&seq_be, seg+4, 4); uint32_t seg_seq = ntohl(seq_be);
    tp_memcpy(&ack_be, seg+8, 4); uint32_t seg_ack = ntohl(ack_be);
    int doff  = (seg[12]>>4)*4;
    uint8_t fl = seg[13];
    int data_len = len - doff;

    int SYN=(fl&0x02)!=0, ACK=(fl&0x10)!=0, FIN=(fl&0x01)!=0, RST=(fl&0x04)!=0;

    if(RST){ g_tcp.state = TCP_CLOSED; return 1; }

    switch(g_tcp.state){
    case TCP_SYN_SENT:
        if(SYN && ACK){
            g_tcp.ack = seg_seq + 1;
            g_tcp.seq = seg_ack;
            g_tcp.state = TCP_ESTABLISHED;
            tcp_send_seg(0x10, NULL, 0);  /* ACK */
            return 1;
        }
        break;
    case TCP_ESTABLISHED:
        if(ACK) g_tcp.seq = seg_ack;
        if(data_len > 0){
            /* Append to rx_buf */
            int room = (int)sizeof(g_tcp.rx_buf) - g_tcp.rx_len;
            int copy = data_len < room ? data_len : room;
            tp_memcpy(g_tcp.rx_buf + g_tcp.rx_len, seg+doff, copy);
            g_tcp.rx_len += copy;
            g_tcp.ack = seg_seq + (uint32_t)data_len;
            tcp_send_seg(0x10, NULL, 0);  /* ACK */
        }
        if(FIN){
            g_tcp.ack = seg_seq + 1 + (uint32_t)(data_len>0?data_len:0);
            g_tcp.state = TCP_CLOSE_WAIT;
            tcp_send_seg(0x10, NULL, 0);  /* ACK */
            return 1;
        }
        break;
    case TCP_FIN_WAIT:
        if(ACK) g_tcp.seq = seg_ack;
        if(FIN){
            g_tcp.ack = seg_seq + 1;
            tcp_send_seg(0x10, NULL, 0);
            g_tcp.state = TCP_CLOSED;
            return 1;
        }
        break;
    }
    return 0;
}

int net_tcp_connect(const uint8_t dst_ip[4], uint16_t dst_port){
    if(!g_net_ready) return -1;
    g_tcp.state    = TCP_CLOSED;
    g_tcp.rx_len   = 0;
    g_tcp.src_port = g_src_port_seq++;
    if(g_src_port_seq == 0) g_src_port_seq = 49152;
    g_tcp.dst_port = dst_port;
    tp_memcpy(g_tcp.dst_ip, dst_ip, 4);
    g_tcp.seq      = 0xCAFEBABEu;
    g_tcp.ack      = 0;
    g_tcp.state    = TCP_SYN_SENT;
    tcp_send_seg(0x02, NULL, 0);  /* SYN */

    uint64_t t0 = tick_count;
    while(tick_count - t0 < 300){
        int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
        if(n >= 42){
            uint8_t *eth = g_rx_pkt;
            if(eth[12]==0x08&&eth[13]==0x00){
                uint8_t *ip = eth+14; int ihl=(ip[0]&0xF)*4;
                if(ip[9]==6) tcp_rx(ip+12, ip+ihl, n-14-ihl);
            }
        }
        if(g_tcp.state == TCP_ESTABLISHED) return 0;
        if(g_tcp.state == TCP_CLOSED)      return -1;
        __asm__ volatile("pause");
    }
    g_tcp.state = TCP_CLOSED;
    return -1;
}

int net_tcp_send(const uint8_t *data, int len){
    if(g_tcp.state != TCP_ESTABLISHED) return -1;
    /* Send in segments of up to 1400 bytes */
    int sent = 0;
    while(sent < len){
        int chunk = len - sent;
        if(chunk > 1400) chunk = 1400;
        tcp_send_seg(0x18, data+sent, chunk);  /* PSH+ACK */
        g_tcp.seq += (uint32_t)chunk;
        sent += chunk;
    }
    return 0;
}

int net_tcp_recv(uint8_t *buf, int max, int timeout_ms){
    if(g_tcp.state != TCP_ESTABLISHED && g_tcp.state != TCP_CLOSE_WAIT)
        return -1;
    uint64_t ticks = (uint64_t)(timeout_ms / 10) + 1;
    uint64_t t0 = tick_count;
    while(g_tcp.rx_len == 0){
        if(g_tcp.state == TCP_CLOSE_WAIT || g_tcp.state == TCP_CLOSED) break;
        if(tick_count - t0 > ticks) break;
        int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
        if(n >= 42){
            uint8_t *eth = g_rx_pkt;
            if(eth[12]==0x08&&eth[13]==0x00){
                uint8_t *ip = eth+14; int ihl=(ip[0]&0xF)*4;
                if(ip[9]==6) tcp_rx(ip+12, ip+ihl, n-14-ihl);
                else if(ip[9]==1) icmp_handle(ip+12, ip+ihl, n-14-ihl);
            } else if(eth[12]==0x08&&eth[13]==0x06){
                /* ARP request for our IP? Reply */
                uint8_t *a=eth+14;
                if(a[6]==0&&a[7]==1 && tp_memcmp(a+24,MY_IP,4)==0)
                    arp_send_reply(a+8, a+14);
                if(a[6]==0&&a[7]==2) arp_store(a+14, a+8);
            }
        } else { __asm__ volatile("pause"); }
    }
    if(g_tcp.rx_len <= 0) return 0;
    int copy = g_tcp.rx_len < max ? g_tcp.rx_len : max;
    tp_memcpy(buf, g_tcp.rx_buf, copy);
    /* Shift remaining */
    int rem = g_tcp.rx_len - copy;
    if(rem > 0) {
        for(int i=0;i<rem;i++) g_tcp.rx_buf[i]=g_tcp.rx_buf[copy+i];
    }
    g_tcp.rx_len = rem;
    return copy;
}

void net_tcp_close(void){
    if(g_tcp.state == TCP_ESTABLISHED){
        g_tcp.state = TCP_FIN_WAIT;
        tcp_send_seg(0x11, NULL, 0);  /* FIN+ACK */
        /* Brief wait for FIN-ACK */
        uint64_t t0 = tick_count;
        while(g_tcp.state == TCP_FIN_WAIT && tick_count-t0 < 50){
            int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
            if(n>=42){
                uint8_t *eth=g_rx_pkt;
                if(eth[12]==0x08&&eth[13]==0x00){
                    uint8_t *ip=eth+14; int ihl=(ip[0]&0xF)*4;
                    if(ip[9]==6) tcp_rx(ip+12,ip+ihl,n-14-ihl);
                }
            }
        }
    }
    g_tcp.state = TCP_CLOSED;
}

/* ══════════════════════════════════════════════════════════════════════════
 * net_tick — poll RX ring and dispatch (non-blocking)
 * ══════════════════════════════════════════════════════════════════════════ */
void net_tick(void){
    int n = lan_recv_raw(g_rx_pkt, sizeof(g_rx_pkt));
    if(n < 14) return;
    uint8_t *eth = g_rx_pkt;
    uint16_t et = (uint16_t)((uint16_t)eth[12]<<8|eth[13]);

    if(et == 0x0806){
        /* ARP */
        uint8_t *a = eth+14;
        if(n < 42) return;
        if(a[6]==0&&a[7]==1 && tp_memcmp(a+24,MY_IP,4)==0)
            arp_send_reply(a+8, a+14);
        else if(a[6]==0&&a[7]==2)
            arp_store(a+14, a+8);
    } else if(et == 0x0800){
        /* IPv4 */
        uint8_t *ip = eth+14;
        if(n < 34) return;
        int ihl = (ip[0]&0xF)*4;
        uint8_t proto = ip[9];
        if(proto == 1) icmp_handle(ip+12, ip+ihl, n-14-ihl);
        else if(proto == 6 && g_tcp.state != TCP_CLOSED)
            tcp_rx(ip+12, ip+ihl, n-14-ihl);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * HTTP/1.0 GET
 * ══════════════════════════════════════════════════════════════════════════ */

/* Strip HTML tags from src into dst, return length */
static int strip_html(const char *src, int slen, char *dst, int dmax){
    int o=0; int in_tag=0;
    for(int i=0;i<slen&&o<dmax-1;i++){
        char c=src[i];
        if(c=='<'){in_tag=1;continue;}
        if(c=='>'){in_tag=0;continue;}
        if(in_tag) continue;
        if(c=='\r') continue;
        /* Collapse whitespace runs */
        if(c=='\n'&&o>0&&dst[o-1]=='\n') continue;
        dst[o++]=c;
    }
    dst[o]=0;
    return o;
}

int net_http_get(const char *host, const char *path, char *out_buf, int out_max){
    if(!g_net_ready) return -1;

    /* 1. Resolve hostname */
    uint8_t dst_ip[4];
    serial_puts("[HTTP] DNS lookup: "); serial_puts(host); serial_puts("\n");
    if(net_dns_lookup(host, dst_ip) != 0){
        serial_puts("[HTTP] DNS failed\n");
        return -1;
    }

    /* 2. TCP connect to port 80 */
    serial_puts("[HTTP] Connecting...\n");
    if(net_tcp_connect(dst_ip, 80) != 0){
        serial_puts("[HTTP] TCP connect failed\n");
        return -1;
    }
    serial_puts("[HTTP] Connected.\n");

    /* 3. Send HTTP/1.0 GET request */
    static char req[512];
    int rlen = 0;
    const char *get = "GET ";
    for(int i=0;get[i];i++) req[rlen++]=get[i];
    for(int i=0;path[i];i++) req[rlen++]=path[i];
    const char *http = " HTTP/1.0\r\nHost: ";
    for(int i=0;http[i];i++) req[rlen++]=http[i];
    for(int i=0;host[i];i++) req[rlen++]=host[i];
    const char *end = "\r\nConnection: close\r\nUser-Agent: OcarinaOs/1.0\r\n\r\n";
    for(int i=0;end[i];i++) req[rlen++]=end[i];
    if(net_tcp_send((const uint8_t*)req, rlen) != 0){
        net_tcp_close();
        return -1;
    }

    /* 4. Receive response (up to out_max, with 5 s total timeout) */
    static uint8_t raw_buf[32768];
    int raw_len = 0;
    uint64_t t0 = tick_count;
    while(raw_len < (int)sizeof(raw_buf)-1 && tick_count-t0 < 500){
        int n = net_tcp_recv(raw_buf+raw_len,
                             (int)sizeof(raw_buf)-1-raw_len, 500);
        if(n < 0) break;
        raw_len += n;
        if(g_tcp.state == TCP_CLOSE_WAIT || g_tcp.state == TCP_CLOSED) break;
    }
    net_tcp_close();
    raw_buf[raw_len] = 0;
    serial_puts("[HTTP] Received bytes: ");
    {char b[8];int v=raw_len,i=0;char t[8];
     if(!v){t[i++]='0';}else while(v){t[i++]='0'+v%10;v/=10;}
     int j=0;while(i>0)b[j++]=t[--i];b[j]=0;serial_puts(b);}
    serial_puts("\n");

    /* 5. Skip HTTP response headers (find \r\n\r\n) */
    const char *body = (const char*)raw_buf;
    for(int i=0;i<raw_len-3;i++){
        if(raw_buf[i]=='\r'&&raw_buf[i+1]=='\n'&&
           raw_buf[i+2]=='\r'&&raw_buf[i+3]=='\n'){
            body = (const char*)raw_buf + i + 4;
            break;
        }
    }
    int body_len = raw_len - (int)(body-(const char*)raw_buf);
    if(body_len <= 0){ tp_strcpy(out_buf, "(empty response)"); return 0; }

    /* 6. Strip HTML tags */
    return strip_html(body, body_len, out_buf, out_max);
}

/* ══════════════════════════════════════════════════════════════════════════
 * net_init
 * ══════════════════════════════════════════════════════════════════════════ */
int net_init(void){
    lan_get_mac(g_my_mac);
    tp_memset(g_arp, 0, sizeof(g_arp));
    tp_memset(&g_tcp, 0, sizeof(g_tcp));

    if(lan_ring_init() != 0) return -1;

    /* Resolve gateway MAC via ARP */
    serial_puts("[NET] Resolving gateway MAC...\n");
    if(arp_resolve(GW_IP, g_gw_mac) == 0){
        serial_puts("[NET] Gateway MAC found.\n");
        arp_store(GW_IP, g_gw_mac);
    } else {
        /* QEMU SLIRP default gateway MAC (fallback) */
        uint8_t slirp_gw[6] = {0x52,0x55,0x0A,0x00,0x02,0x02};
        tp_memcpy(g_gw_mac, slirp_gw, 6);
        arp_store(GW_IP, g_gw_mac);
        serial_puts("[NET] ARP timeout, using default SLIRP gateway MAC.\n");
    }

    g_net_ready = 1;
    serial_puts("[NET] TCP/IP stack ready. IP=10.0.2.15\n");
    return 0;
}

int net_ready(void){ return g_net_ready; }
