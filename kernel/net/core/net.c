/* kernel/net/core/net.c — network stack: the network thread, interface binding, ARP, IPv4, UDP, DHCP (see docs/drivers/network.md). */
#include "net.h"
#include "network_interface.h"
#include "tcp.h"
#include "../../hal/platform/serial.h"
#include "../../hal/platform/system_timer.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/core/kernel_services.h"
#include <stdint.h>

#define TICKS_PER_SECOND            SYSTEM_TIMER_TICKS_PER_SECOND
#define DHCP_RETRY_TICKS            (5 * TICKS_PER_SECOND)
#define BIND_RETRY_TICKS            TICKS_PER_SECOND
#define LINK_SELF_TEST_RETRY_TICKS  TICKS_PER_SECOND
#define LINK_SELF_TEST_ATTEMPTS     5
#define ARP_RESOLVE_POLL_ROUNDS     1000
#define ARP_RESOLVE_PAUSES_PER_ROUND 1000

ip4_t  g_my_ip   = 0;
ip4_t  g_my_mask = 0;
ip4_t  g_my_gw   = 0;
mac_t  g_my_mac  = {0};

/* The stack has one IPv4 configuration and uses one interface at a time (see docs/drivers/network.md). */
static network_interface_t *bound_interface = NULL;
static uint64_t next_bind_attempt_tick = 0;

typedef struct {
    int      pending;
    int      attempts;
    uint64_t next_attempt_tick;
} link_self_test_t;

static link_self_test_t link_self_tests[NETWORK_INTERFACE_MAXIMUM];

static void arp_rx(network_interface_t *interface, const uint8_t *frame, uint16_t length);
static void network_thread(void);
static uint64_t dhcp_next_discover_tick;

static void net_rx_frame(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    if (length < ETH_HDR_LEN) return;
    uint16_t type = ntohs(((const eth_hdr_t *)frame)->type);
    if (type == ETH_P_ARP) arp_rx(interface, frame, length);
    else if (type == ETH_P_IP && interface == bound_interface) ip4_rx(frame + ETH_HDR_LEN, (uint16_t)(length - ETH_HDR_LEN));
}

static int net_send_frame(const uint8_t *frame, uint16_t length) {
    return network_interface_send(bound_interface, frame, length);
}

static void net_bind_interface(void) {
    if (tick_count < next_bind_attempt_tick) return;
    next_bind_attempt_tick = tick_count + BIND_RETRY_TICKS;
    bound_interface = network_interface_first_with_link();
    if (!bound_interface) return;
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) g_my_mac[byte_index] = bound_interface->mac_address[byte_index];
    serial_puts("[net] stack bound to "); serial_puts(bound_interface->name); serial_puts(", waiting for DHCP...\n");
    dhcp_start();
}

/* ═══════════════════════════════════════════════════════════════════════════
   ARP
   ═══════════════════════════════════════════════════════════════════════════ */
#define ARP_TABLE_SIZE         16
#define ARP_HARDWARE_ETHERNET  1
#define ARP_OPERATION_REQUEST  1
#define ARP_OPERATION_REPLY    2

typedef struct { ip4_t ip; uint8_t mac_address[MAC_ADDRESS_LENGTH]; int valid; } arp_entry_t;
static arp_entry_t arp_table[ARP_TABLE_SIZE];

typedef struct __attribute__((packed)) {
    uint16_t hardware_type;
    uint16_t protocol_type;
    uint8_t  hardware_length;
    uint8_t  protocol_length;
    uint16_t operation;
    uint8_t  sender_mac[MAC_ADDRESS_LENGTH];
    uint32_t sender_ip;
    uint8_t  target_mac[MAC_ADDRESS_LENGTH];
    uint32_t target_ip;
} arp_packet_t;

static const uint8_t broadcast_mac[MAC_ADDRESS_LENGTH] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t unknown_mac[MAC_ADDRESS_LENGTH] = { 0 };

static void copy_mac(uint8_t destination[MAC_ADDRESS_LENGTH], const uint8_t source[MAC_ADDRESS_LENGTH]) {
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) destination[byte_index] = source[byte_index];
}

void arp_init(void) { for (int entry = 0; entry < ARP_TABLE_SIZE; entry++) arp_table[entry].valid = 0; }

static void arp_cache(ip4_t ip, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    if (!ip) return;
    arp_entry_t *free_entry = NULL;
    for (int entry = 0; entry < ARP_TABLE_SIZE; entry++) {
        if (arp_table[entry].valid && arp_table[entry].ip == ip) { copy_mac(arp_table[entry].mac_address, mac_address); return; }
        if (!arp_table[entry].valid && !free_entry) free_entry = &arp_table[entry];
    }
    if (!free_entry) return;
    free_entry->ip = ip;
    copy_mac(free_entry->mac_address, mac_address);
    free_entry->valid = 1;
}

static int arp_lookup(ip4_t ip, uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    for (int entry = 0; entry < ARP_TABLE_SIZE; entry++)
        if (arp_table[entry].valid && arp_table[entry].ip == ip) { copy_mac(mac_address, arp_table[entry].mac_address); return 1; }
    return 0;
}

static int arp_send(network_interface_t *interface, uint16_t operation, const uint8_t destination_mac[MAC_ADDRESS_LENGTH],
                    ip4_t sender_ip, const uint8_t target_mac[MAC_ADDRESS_LENGTH], ip4_t target_ip) {
    uint8_t frame[ETH_HDR_LEN + sizeof(arp_packet_t)];
    eth_hdr_t *ethernet = (eth_hdr_t *)frame;
    arp_packet_t *arp = (arp_packet_t *)(frame + ETH_HDR_LEN);
    copy_mac(ethernet->dst, destination_mac);
    copy_mac(ethernet->src, interface->mac_address);
    ethernet->type = htons(ETH_P_ARP);
    arp->hardware_type = htons(ARP_HARDWARE_ETHERNET);
    arp->protocol_type = htons(ETH_P_IP);
    arp->hardware_length = MAC_ADDRESS_LENGTH;
    arp->protocol_length = sizeof(ip4_t);
    arp->operation = htons(operation);
    copy_mac(arp->sender_mac, interface->mac_address);
    arp->sender_ip = sender_ip;
    copy_mac(arp->target_mac, target_mac);
    arp->target_ip = target_ip;
    return network_interface_send(interface, frame, (uint16_t)sizeof(frame));
}

/* Boot-time check that every NIC transmits and receives: ARP-probe the QEMU user-network gateway (see docs/testing.md). */
static void link_self_test_start(void) {
    for (int index = 0; index < network_interface_count(); index++) link_self_tests[index].pending = 1;
}

static void link_self_test_report(network_interface_t *interface, const char *result) {
    serial_puts("[NET] "); serial_puts(interface->name); serial_puts(" ("); serial_puts(interface->driver_name);
    serial_puts("): "); serial_puts(result); serial_put_ip4(QEMU_GW); serial_puts("\n");
}

static void link_self_test_tick(void) {
    for (int index = 0; index < network_interface_count(); index++) {
        link_self_test_t *test = &link_self_tests[index];
        if (!test->pending || tick_count < test->next_attempt_tick) continue;
        network_interface_t *interface = network_interface_at(index);
        if (test->attempts == LINK_SELF_TEST_ATTEMPTS) {
            test->pending = 0;
            link_self_test_report(interface, "no ARP reply from ");
            continue;
        }
        test->attempts++;
        test->next_attempt_tick = tick_count + LINK_SELF_TEST_RETRY_TICKS;
        arp_send(interface, ARP_OPERATION_REQUEST, broadcast_mac, IP4_ANY, unknown_mac, QEMU_GW);
    }
}

static void link_self_test_reply(network_interface_t *interface) {
    link_self_test_t *test = &link_self_tests[interface->index];
    if (!test->pending) return;
    test->pending = 0;
    link_self_test_report(interface, "ARP reply from ");
}

static void arp_rx(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    if (length < ETH_HDR_LEN + sizeof(arp_packet_t)) return;
    const arp_packet_t *arp = (const arp_packet_t *)(frame + ETH_HDR_LEN);
    uint16_t operation = ntohs(arp->operation);
    if (operation == ARP_OPERATION_REPLY && arp->sender_ip == QEMU_GW) link_self_test_reply(interface);
    if (interface != bound_interface) return;
    arp_cache(arp->sender_ip, arp->sender_mac);
    if (operation == ARP_OPERATION_REQUEST && g_my_ip && arp->target_ip == g_my_ip)
        arp_send(interface, ARP_OPERATION_REPLY, arp->sender_mac, g_my_ip, arp->sender_mac, arp->sender_ip);
}

int arp_resolve(ip4_t ip, uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    if (ip == IP4_BROADCAST || ip == IP4_ANY) { copy_mac(mac_address, broadcast_mac); return 0; }
    if (arp_lookup(ip, mac_address)) return 0;
    if (!bound_interface) return -1;
    arp_send(bound_interface, ARP_OPERATION_REQUEST, broadcast_mac, g_my_ip, unknown_mac, ip);
    for (int round = 0; round < ARP_RESOLVE_POLL_ROUNDS; round++) {
        network_interface_poll(bound_interface);
        if (arp_lookup(ip, mac_address)) return 0;
        for (int pause = 0; pause < ARP_RESOLVE_PAUSES_PER_ROUND; pause++) __asm__ volatile("pause");
    }
    return -1;
}

void arp_announce(void) {
    if (bound_interface) arp_send(bound_interface, ARP_OPERATION_REQUEST, broadcast_mac, g_my_ip, unknown_mac, g_my_ip);
}

void net_init(void) {
    arp_init();
    ip4_init();
    udp_init();
    tcp_init();
    network_interface_set_receive_handler(net_rx_frame);
    link_self_test_start();
    net_bind_interface();
    if (!bound_interface) serial_puts("[net] no interface with link yet\n");
    if (network_interface_count()) kernel_thread_start(network_thread);
}

/* ═══════════════════════════════════════════════════════════════════════════
   IPv4
   ═══════════════════════════════════════════════════════════════════════════ */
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

static void dhcp_rx(ip4_t source, uint16_t source_port, const uint8_t *data, uint16_t length){
    (void)source;(void)source_port;
    if(length<240) return;
    if(ntohl(*(uint32_t*)(data+4)) != g_dhcp_xid) return;
    if(ntohl(*(uint32_t*)(data+236)) != DHCP_MAGIC) return;
    if(g_dhcp_done) return;
    /* Parse options */
    uint8_t message_type=0;
    ip4_t offered=*(ip4_t*)(data+16);
    ip4_t mask=0,gateway=0;
    const uint8_t *option=data+240;
    while(option<data+length && *option!=255){
        uint8_t option_type=*option++; if(option_type==0) continue;
        uint8_t option_length=*option++;
        if(option_type==53&&option_length>=1) message_type=option[0];
        else if(option_type==1&&option_length==4) mask=*(ip4_t*)option;
        else if(option_type==3&&option_length>=4) gateway=*(ip4_t*)option;
        option+=option_length;
    }
    if(message_type==2){ /* DHCP Offer → send Request */
        uint8_t request[300]; for(int byte_index=0;byte_index<300;byte_index++) request[byte_index]=0;
        request[0]=1;request[1]=1;request[2]=6;
        *(uint32_t*)(request+4)=htonl(g_dhcp_xid);
        request[10]=0x80;
        for(int byte_index=0;byte_index<6;byte_index++) request[28+byte_index]=g_my_mac[byte_index];
        *(uint32_t*)(request+236)=htonl(DHCP_MAGIC);
        request[240]=53;request[241]=1;request[242]=3;  /* Request */
        request[243]=50;request[244]=4;*(ip4_t*)(request+245)=offered;
        request[249]=255;
        udp_send(IP4_BROADCAST,DHCP_CLIENT_PORT,DHCP_SERVER_PORT,request,250);
    } else if(message_type==5){ /* DHCP Ack */
        g_my_ip   = offered;
        g_my_mask = mask    ? mask    : IP4(255,255,255,0);
        g_my_gw   = gateway ? gateway : QEMU_GW;
        g_dhcp_done = 1;
        serial_puts("[DHCP] IP=");
        serial_put_ip4(g_my_ip);
        serial_puts("\n");
        arp_announce();
    }
}

void dhcp_start(void){
    udp_register(DHCP_CLIENT_PORT, dhcp_rx);
    dhcp_next_discover_tick = tick_count + DHCP_RETRY_TICKS;
    dhcp_send_discover();
}
void dhcp_tick(void){
    if(g_dhcp_done || tick_count < dhcp_next_discover_tick) return;
    dhcp_next_discover_tick = tick_count + DHCP_RETRY_TICKS;
    dhcp_send_discover();
}

/* ── Network thread (see docs/drivers/network.md, "Interrupts and the network thread") ── */

static wait_queue_t network_wait_queue = WAIT_QUEUE_INITIALIZER;
static volatile uint32_t network_work_pending;
static uint64_t tcp_last_tick;

void network_request_service(void) {
    __atomic_store_n(&network_work_pending, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&network_wait_queue);
}

static int network_work_is_pending(void *context) {
    (void)context;
    return network_work_pending != 0;
}

static uint64_t earliest_deadline(uint64_t first, uint64_t second) {
    if (!first) return second;
    if (!second) return first;
    return first < second ? first : second;
}

/* Every timer the stack owns, as one deadline (0 = none): the thread sleeps until then or the next interrupt. */
static uint64_t network_next_deadline(void) {
    uint64_t deadline = 0;
    for (int index = 0; index < network_interface_count(); index++) {
        if (link_self_tests[index].pending) deadline = earliest_deadline(deadline, link_self_tests[index].next_attempt_tick);
        if (!network_interface_at(index)->interrupt_driven) deadline = earliest_deadline(deadline, tick_count + 1);
    }
    if (!bound_interface && network_interface_count()) deadline = earliest_deadline(deadline, next_bind_attempt_tick);
    if (bound_interface && !g_dhcp_done) deadline = earliest_deadline(deadline, dhcp_next_discover_tick);
    uint64_t tcp_ticks = tcp_next_timer_ticks();
    if (tcp_ticks) deadline = earliest_deadline(deadline, tcp_last_tick + tcp_ticks);
    return deadline;
}

static void network_thread(void) {
    tcp_last_tick = tick_count;
    for (;;) {
        __atomic_store_n(&network_work_pending, 0, __ATOMIC_RELEASE);
        int budget_exhausted;
        int received = network_interface_poll_all(&budget_exhausted);
        link_self_test_tick();
        if (!bound_interface) net_bind_interface();
        else dhcp_tick();
        tcp_tick((uint32_t)(tick_count - tcp_last_tick));
        tcp_last_tick = tick_count;
        if (received) kernel_services_request(KERNEL_SERVICE_IO_NOTIFY);
        if (budget_exhausted) {
            // More frames are waiting: let other threads run, then poll again.
            sched_yield();
            continue;
        }
        wait_queue_wait_timeout(&network_wait_queue, network_work_is_pending, NULL, network_next_deadline());
    }
}
