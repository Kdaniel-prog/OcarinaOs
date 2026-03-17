/*
 * kernel/net/net.c — Network stack glue + DHCP client
 */
#include "net.h"
#include "../../hal/net/e1000.h"
#include "../../hal/platform/serial.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>

ip4_t  g_my_ip   = 0;
ip4_t  g_my_mask = 0;
ip4_t  g_my_gw   = 0;
mac_t  g_my_mac  = {0};

/* ── Frame dispatch ──────────────────────────────────────────────────────── */
void net_rx_frame(const uint8_t *frame, uint16_t len){
    if(len < ETH_HDR_LEN) return;
    const eth_hdr_t *eth = (const eth_hdr_t*)frame;
    uint16_t type = ntohs(eth->type);
    if(type == ETH_P_ARP)      arp_rx(frame, len);
    else if(type == ETH_P_IP)  ip4_rx(frame + ETH_HDR_LEN, (uint16_t)(len - ETH_HDR_LEN));
}

int net_send_frame(const uint8_t *frame, uint16_t len){
    return e1000_send(frame, len);
}

void net_tick(void){
    e1000_poll();
    dhcp_tick();
    tcp_tick();
}

void net_init(void){
    e1000_get_mac(g_my_mac);
    arp_init();
    ip4_init();
    udp_init();
    tcp_init();
    dns_init();
    dhcp_start();
    serial_puts("[net] stack up, waiting for DHCP...\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
   ARP
   ═══════════════════════════════════════════════════════════════════════════ */
#define ARP_TABLE_SIZE 16
typedef struct { ip4_t ip; uint8_t mac[6]; int valid; } arp_entry_t;
static arp_entry_t g_arp[ARP_TABLE_SIZE];

static const uint8_t bcast_mac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};

typedef struct __attribute__((packed)){
    uint16_t htype, ptype; uint8_t hlen, plen; uint16_t oper;
    uint8_t sha[6]; uint32_t spa; uint8_t tha[6]; uint32_t tpa;
} arp_pkt_t;

void arp_init(void){ for(int i=0;i<ARP_TABLE_SIZE;i++) g_arp[i].valid=0; }

static void arp_cache(ip4_t ip, const uint8_t *mac){
    for(int i=0;i<ARP_TABLE_SIZE;i++) if(g_arp[i].valid && g_arp[i].ip==ip){ for(int j=0;j<6;j++) g_arp[i].mac[j]=mac[j]; return; }
    for(int i=0;i<ARP_TABLE_SIZE;i++) if(!g_arp[i].valid){ g_arp[i].ip=ip; for(int j=0;j<6;j++) g_arp[i].mac[j]=mac[j]; g_arp[i].valid=1; return; }
}

void arp_rx(const uint8_t *frame, uint16_t len){
    if(len < ETH_HDR_LEN + (int)sizeof(arp_pkt_t)) return;
    const arp_pkt_t *a=(const arp_pkt_t*)(frame+ETH_HDR_LEN);
    ip4_t spa=a->spa, tpa=a->tpa;
    arp_cache(spa, a->sha);
    if(ntohs(a->oper)==1 && tpa==g_my_ip){
        /* Reply */
        uint8_t buf[ETH_HDR_LEN+sizeof(arp_pkt_t)];
        eth_hdr_t *e=(eth_hdr_t*)buf;
        for(int i=0;i<6;i++){e->dst[i]=a->sha[i];e->src[i]=g_my_mac[i];}
        e->type=htons(ETH_P_ARP);
        arp_pkt_t *r=(arp_pkt_t*)(buf+ETH_HDR_LEN);
        r->htype=htons(1);r->ptype=htons(0x0800);r->hlen=6;r->plen=4;
        r->oper=htons(2);
        for(int i=0;i<6;i++){r->sha[i]=g_my_mac[i];r->tha[i]=a->sha[i];}
        r->spa=g_my_ip; r->tpa=spa;
        net_send_frame(buf,(uint16_t)sizeof(buf));
    }
}

int arp_resolve(ip4_t ip, uint8_t mac_out[6]){
    /* Direct broadcast */
    if(ip==IP4_BROADCAST||ip==0){for(int i=0;i<6;i++)mac_out[i]=0xFF;return 0;}
    /* Check cache */
    for(int i=0;i<ARP_TABLE_SIZE;i++) if(g_arp[i].valid&&g_arp[i].ip==ip){ for(int j=0;j<6;j++) mac_out[j]=g_arp[i].mac[j]; return 0; }
    /* Send request */
    uint8_t buf[ETH_HDR_LEN+sizeof(arp_pkt_t)];
    eth_hdr_t *e=(eth_hdr_t*)buf;
    for(int i=0;i<6;i++){e->dst[i]=0xFF;e->src[i]=g_my_mac[i];}
    e->type=htons(ETH_P_ARP);
    arp_pkt_t *a=(arp_pkt_t*)(buf+ETH_HDR_LEN);
    a->htype=htons(1);a->ptype=htons(0x0800);a->hlen=6;a->plen=4;a->oper=htons(1);
    for(int i=0;i<6;i++){a->sha[i]=g_my_mac[i];a->tha[i]=0;}
    a->spa=g_my_ip; a->tpa=ip;
    net_send_frame(buf,(uint16_t)sizeof(buf));
    /* Poll up to 100ms */
    for(int t=0;t<1000;t++){
        e1000_poll();
        for(int i=0;i<ARP_TABLE_SIZE;i++) if(g_arp[i].valid&&g_arp[i].ip==ip){ for(int j=0;j<6;j++) mac_out[j]=g_arp[i].mac[j]; return 0; }
        for(int d=0;d<1000;d++) __asm__ volatile("pause");
    }
    return -1;
}

void arp_announce(void){
    uint8_t buf[ETH_HDR_LEN+sizeof(arp_pkt_t)];
    eth_hdr_t *e=(eth_hdr_t*)buf;
    for(int i=0;i<6;i++){e->dst[i]=0xFF;e->src[i]=g_my_mac[i];}
    e->type=htons(ETH_P_ARP);
    arp_pkt_t *a=(arp_pkt_t*)(buf+ETH_HDR_LEN);
    a->htype=htons(1);a->ptype=htons(0x0800);a->hlen=6;a->plen=4;a->oper=htons(1);
    for(int i=0;i<6;i++){a->sha[i]=g_my_mac[i];a->tha[i]=0;}
    a->spa=g_my_ip; a->tpa=g_my_ip;
    net_send_frame(buf,(uint16_t)sizeof(buf));
}

/* ═══════════════════════════════════════════════════════════════════════════
   IPv4
   ═══════════════════════════════════════════════════════════════════════════ */
#define IP_PROTO_ICMP 1
#define IP_PROTO_TCP  6
#define IP_PROTO_UDP  17

typedef struct __attribute__((packed)){
    uint8_t  vihl, tos; uint16_t len, id, frag; uint8_t ttl, proto;
    uint16_t cksum; uint32_t src, dst;
} ip4_hdr_t;

static uint16_t g_ip_id = 1;

void ip4_init(void){}

void ip4_rx(const uint8_t *pkt, uint16_t len){
    if(len < (int)sizeof(ip4_hdr_t)) return;
    const ip4_hdr_t *ip=(const ip4_hdr_t*)pkt;
    uint8_t ihl=(ip->vihl&0xF)*4;
    if(ihl<20||ntohs(ip->len)<ihl) return;
    if(ip->dst!=g_my_ip && ip->dst!=IP4_BROADCAST) return;
    const uint8_t *payload=pkt+ihl;
    uint16_t plen=(uint16_t)(ntohs(ip->len)-ihl);
    ip4_t src=ip->src;
    if(ip->proto==IP_PROTO_UDP)       udp_rx(src, payload, plen);
    else if(ip->proto==IP_PROTO_TCP)  tcp_rx(src, payload, plen);
}

int ip4_send(ip4_t dst, uint8_t proto, const uint8_t *payload, uint16_t plen){
    uint8_t buf[ETH_HDR_LEN+sizeof(ip4_hdr_t)+1500];
    uint16_t ip_len=(uint16_t)(sizeof(ip4_hdr_t)+plen);
    if(plen>1480) return -1;

    /* Routing: use gateway if dst not on same subnet */
    ip4_t nexthop = ((dst & g_my_mask) == (g_my_ip & g_my_mask)) ? dst : g_my_gw;
    if(nexthop==0) nexthop=dst; /* no gateway set yet */

    uint8_t dst_mac[6];
    if(arp_resolve(nexthop, dst_mac)) return -1;

    eth_hdr_t *e=(eth_hdr_t*)buf;
    for(int i=0;i<6;i++){e->dst[i]=dst_mac[i];e->src[i]=g_my_mac[i];}
    e->type=htons(ETH_P_IP);

    ip4_hdr_t *ip=(ip4_hdr_t*)(buf+ETH_HDR_LEN);
    ip->vihl=0x45; ip->tos=0; ip->len=htons(ip_len);
    ip->id=htons(g_ip_id++); ip->frag=0;
    ip->ttl=64; ip->proto=proto; ip->cksum=0;
    ip->src=g_my_ip; ip->dst=dst;
    ip->cksum=inet_cksum(ip, sizeof(ip4_hdr_t));

    for(uint16_t i=0;i<plen;i++) buf[ETH_HDR_LEN+sizeof(ip4_hdr_t)+i]=payload[i];
    return net_send_frame(buf,(uint16_t)(ETH_HDR_LEN+ip_len));
}

/* ═══════════════════════════════════════════════════════════════════════════
   UDP
   ═══════════════════════════════════════════════════════════════════════════ */
typedef struct __attribute__((packed)){uint16_t sport,dport,len,cksum;}udp_hdr_t;

#define UDP_CB_MAX 8
typedef struct{uint16_t port;void(*cb)(ip4_t src,uint16_t sport,const uint8_t*,uint16_t);}udp_cb_t;
static udp_cb_t g_udp_cbs[UDP_CB_MAX];

void udp_init(void){ for(int i=0;i<UDP_CB_MAX;i++) g_udp_cbs[i].port=0; }

void udp_register(uint16_t port, void(*cb)(ip4_t,uint16_t,const uint8_t*,uint16_t)){
    for(int i=0;i<UDP_CB_MAX;i++) if(!g_udp_cbs[i].port){g_udp_cbs[i].port=port;g_udp_cbs[i].cb=cb;return;}
}

void udp_rx(ip4_t src, const uint8_t *seg, uint16_t len){
    if(len<8) return;
    const udp_hdr_t *u=(const udp_hdr_t*)seg;
    uint16_t dport=ntohs(u->dport), sport=ntohs(u->sport);
    const uint8_t *data=seg+8; uint16_t dlen=(uint16_t)(len-8);
    for(int i=0;i<UDP_CB_MAX;i++) if(g_udp_cbs[i].port==dport && g_udp_cbs[i].cb) g_udp_cbs[i].cb(src,sport,data,dlen);
}

int udp_send(ip4_t dst, uint16_t sport, uint16_t dport, const uint8_t *data, uint16_t dlen){
    uint8_t buf[sizeof(udp_hdr_t)+1472];
    if(dlen>1472) return -1;
    udp_hdr_t *u=(udp_hdr_t*)buf;
    u->sport=htons(sport); u->dport=htons(dport);
    u->len=htons((uint16_t)(8+dlen)); u->cksum=0;
    for(uint16_t i=0;i<dlen;i++) buf[sizeof(udp_hdr_t)+i]=data[i];
    return ip4_send(dst, IP_PROTO_UDP, buf, (uint16_t)(sizeof(udp_hdr_t)+dlen));
}

/* ═══════════════════════════════════════════════════════════════════════════
   DHCP (minimal — enough for QEMU user networking)
   ═══════════════════════════════════════════════════════════════════════════ */
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define DHCP_MAGIC       0x63825363u

static int g_dhcp_done = 0;
static uint32_t g_dhcp_xid = 0xDEADBEEFu;

static void dhcp_send_discover(void){
    uint8_t pkt[300]; for(int i=0;i<300;i++) pkt[i]=0;
    pkt[0]=1; pkt[1]=1; pkt[2]=6; pkt[3]=0;   /* op/htype/hlen/hops */
    *(uint32_t*)(pkt+4) = htonl(g_dhcp_xid);
    pkt[10]=0x80; /* broadcast flag */
    for(int i=0;i<6;i++) pkt[28+i]=g_my_mac[i];
    *(uint32_t*)(pkt+236) = htonl(DHCP_MAGIC);
    pkt[240]=53; pkt[241]=1; pkt[242]=1;  /* DHCP Discover */
    pkt[243]=255;                           /* end */
    udp_send(IP4_BROADCAST, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, pkt, 244);
}

static void dhcp_rx(ip4_t src, uint16_t sport, const uint8_t *data, uint16_t len){
    (void)src;(void)sport;
    if(len<240) return;
    if(ntohl(*(uint32_t*)(data+4)) != g_dhcp_xid) return;
    if(ntohl(*(uint32_t*)(data+236)) != DHCP_MAGIC) return;
    if(g_dhcp_done) return;
    /* Parse options */
    uint8_t msg_type=0;
    ip4_t offered=*(ip4_t*)(data+16);
    ip4_t mask=0,gw=0,dns=0;
    const uint8_t *opt=data+240;
    while(opt<data+len && *opt!=255){
        uint8_t t=*opt++; if(t==0) continue;
        uint8_t l=*opt++;
        if(t==53&&l>=1) msg_type=opt[0];
        else if(t==1&&l==4) mask=*(ip4_t*)opt;
        else if(t==3&&l>=4) gw=*(ip4_t*)opt;
        else if(t==6&&l>=4) dns=*(ip4_t*)opt;
        opt+=l;
    }
    if(msg_type==2){ /* DHCP Offer → send Request */
        uint8_t pkt[300]; for(int i=0;i<300;i++) pkt[i]=0;
        pkt[0]=1;pkt[1]=1;pkt[2]=6;
        *(uint32_t*)(pkt+4)=htonl(g_dhcp_xid);
        pkt[10]=0x80;
        for(int i=0;i<6;i++) pkt[28+i]=g_my_mac[i];
        *(uint32_t*)(pkt+236)=htonl(DHCP_MAGIC);
        pkt[240]=53;pkt[241]=1;pkt[242]=3;  /* Request */
        pkt[243]=50;pkt[244]=4;*(ip4_t*)(pkt+245)=offered;
        pkt[249]=255;
        udp_send(IP4_BROADCAST,DHCP_CLIENT_PORT,DHCP_SERVER_PORT,pkt,250);
    } else if(msg_type==5){ /* DHCP Ack */
        g_my_ip   = offered;
        g_my_mask = mask ? mask : IP4(255,255,255,0);
        g_my_gw   = gw   ? gw   : QEMU_GW;
        if(!dns) dns=QEMU_DNS;
        g_dhcp_done = 1;
        uint8_t *ip=(uint8_t*)&g_my_ip;
        serial_puts("[DHCP] IP=");
        char s[4]; s[3]='.';
        /* just print via serial */
        serial_puts("OK\n");
        arp_announce();
    }
}

static int g_dhcp_timer = 0;
void dhcp_start(void){
    udp_register(DHCP_CLIENT_PORT, dhcp_rx);
    dhcp_send_discover();
}
void dhcp_tick(void){
    if(g_dhcp_done) return;
    if(++g_dhcp_timer > 500){ g_dhcp_timer=0; dhcp_send_discover(); }
}
int dhcp_done(void){ return g_dhcp_done; }

/* ═══════════════════════════════════════════════════════════════════════════
   DNS
   ═══════════════════════════════════════════════════════════════════════════ */
#define DNS_PORT 53
#define DNS_CACHE_SIZE 16

typedef struct { char name[64]; ip4_t ip; int valid; } dns_entry_t;
static dns_entry_t g_dns_cache[DNS_CACHE_SIZE];
static uint16_t g_dns_txid = 1;
static char g_dns_pending[64];
static ip4_t g_dns_result;
static int g_dns_got;

static void dns_rx(ip4_t src, uint16_t sport, const uint8_t *data, uint16_t len){
    (void)src;(void)sport;
    if(len<12) return;
    uint16_t txid=ntohs(*(uint16_t*)data);
    if(txid!=g_dns_txid-1) return;
    uint16_t ancount=ntohs(*(uint16_t*)(data+6));
    if(!ancount) return;
    /* Skip question section: walk past name */
    const uint8_t *p=data+12;
    while(p<data+len && *p){ if((*p&0xC0)==0xC0){p+=2;goto answer;} p+=*p+1; }
    p++; p+=4; /* null label + qtype+qclass */
answer:
    for(uint16_t i=0;i<ancount&&p+10<data+len;i++){
        /* skip name (may be pointer) */
        if((*p&0xC0)==0xC0) p+=2; else { while(p<data+len&&*p) p+=*p+1; p++; }
        uint16_t rtype=ntohs(*(uint16_t*)p); p+=2;
        p+=2; p+=4; /* class + ttl */
        uint16_t rdlen=ntohs(*(uint16_t*)p); p+=2;
        if(rtype==1 && rdlen==4){ g_dns_result=*(ip4_t*)p; g_dns_got=1; return; }
        p+=rdlen;
    }
}

void dns_init(void){
    for(int i=0;i<DNS_CACHE_SIZE;i++) g_dns_cache[i].valid=0;
    udp_register(DNS_PORT, dns_rx); /* bind local port 53 — hack */
    /* Register as high port */
}

static int str_eq(const char *a, const char *b){ while(*a&&*b&&*a==*b){a++;b++;} return !*a&&!*b; }
static int str_len(const char *s){ int n=0; while(s[n]) n++; return n; }

int dns_resolve(const char *hostname, ip4_t *out){
    /* Cache check */
    for(int i=0;i<DNS_CACHE_SIZE;i++) if(g_dns_cache[i].valid && str_eq(g_dns_cache[i].name,hostname)){ *out=g_dns_cache[i].ip; return 0; }

    /* Build DNS query */
    uint8_t pkt[512]; int p=0;
    *(uint16_t*)(pkt+0)=htons(g_dns_txid++); /* txid */
    *(uint16_t*)(pkt+2)=htons(0x0100); /* standard query */
    *(uint16_t*)(pkt+4)=htons(1);      /* QDCOUNT=1 */
    *(uint16_t*)(pkt+6)=0;*(uint16_t*)(pkt+8)=0;*(uint16_t*)(pkt+10)=0;
    p=12;
    /* Encode hostname as DNS labels */
    const char *h=hostname;
    while(*h){
        const char *dot=h; while(*dot&&*dot!='.') dot++;
        int llen=(int)(dot-h);
        pkt[p++]=(uint8_t)llen;
        for(int i=0;i<llen;i++) pkt[p++]=(uint8_t)h[i];
        h=dot; if(*h=='.') h++;
    }
    pkt[p++]=0;             /* root label */
    *(uint16_t*)(pkt+p)=htons(1); p+=2;  /* QTYPE A */
    *(uint16_t*)(pkt+p)=htons(1); p+=2;  /* QCLASS IN */

    g_dns_got=0;
    /* Need to temporarily register a callback for a random high port */
    /* For simplicity, send to DNS server */
    udp_send(QEMU_DNS, 1053, DNS_PORT, pkt, (uint16_t)p);

    /* Poll for reply (~200ms) */
    for(int t=0;t<2000;t++){
        e1000_poll();
        if(g_dns_got){
            *out=g_dns_result;
            /* Cache it */
            for(int i=0;i<DNS_CACHE_SIZE;i++) if(!g_dns_cache[i].valid){
                int hl=str_len(hostname); if(hl>63)hl=63;
                for(int j=0;j<hl;j++) g_dns_cache[i].name[j]=hostname[j]; g_dns_cache[i].name[hl]=0;
                g_dns_cache[i].ip=g_dns_result; g_dns_cache[i].valid=1; break;
            }
            return 0;
        }
        for(int d=0;d<1000;d++) __asm__ volatile("pause");
    }
    return -1;
}
