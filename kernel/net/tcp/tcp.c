/*
 * kernel/net/tcp.c — Full TCP state machine
 * RFC 793 + RFC 1122 + RFC 6298 (retransmit)
 * Supports: connect, listen, accept, send, recv, close
 * Used by socket.c as the TCP transport backend.
 */
#include "net.h"
#include "tcp.h"
#include "../../kernel/mm/heap.h"
#include "../../hal/platform/serial.h"
#include "../../hal/platform/system_timer.h"
#include <stdint.h>

/* ── TCP header ────────────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)){
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t  off_res;   /* data offset (top 4 bits) */
    uint8_t  flags;
    uint16_t wnd, cksum, urg;
} tcp_hdr_t;

#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10
#define TCP_URG  0x20

/* ── TCP PCB ring buffer sizes ──────────────────────────────────────────── */
#define TCP_MAX_PCB      32
#define TCP_RX_BUF_SIZE  65536
#define TCP_TX_BUF_SIZE  65536
#define TCP_MSS          1460
#define TCP_WINDOW       (TCP_RX_BUF_SIZE / 2)

/* ── TCP states ─────────────────────────────────────────────────────────── */
typedef enum {
    TCP_CLOSED=0, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RCVD,
    TCP_ESTABLISHED, TCP_FIN_WAIT1, TCP_FIN_WAIT2,
    TCP_CLOSE_WAIT, TCP_LAST_ACK, TCP_CLOSING, TCP_TIME_WAIT
} tcp_state_t;

/* ── Per-connection PCB ─────────────────────────────────────────────────── */
struct tcp_pcb {
    tcp_state_t state;
    ip4_t       local_ip, remote_ip;
    uint16_t    local_port, remote_port;

    uint32_t    snd_nxt;   /* next seq to send */
    uint32_t    snd_una;   /* oldest unacknowledged */
    uint32_t    snd_wnd;   /* remote window */
    uint32_t    rcv_nxt;   /* next seq we expect */
    uint32_t    rcv_wnd;   /* our receive window */
    uint32_t    iss;       /* initial send seq */

    /* TX buffer (circular) */
    uint8_t     tx_buf[TCP_TX_BUF_SIZE];
    uint32_t    tx_head, tx_tail;   /* head=write, tail=oldest unacked */

    /* RX buffer (circular) */
    uint8_t     rx_buf[TCP_RX_BUF_SIZE];
    uint32_t    rx_head, rx_tail;

    /* Retransmit */
    uint32_t    rto_ticks;   /* timeout in ticks */
    uint32_t    rto_timer;

    /* Backlog accept queue (listen only) */
    struct tcp_pcb *backlog[8];
    int         backlog_head, backlog_tail;

    /* Parent (for accepted connections) */
    struct tcp_pcb *parent;

    void      (*notify)(void *context);   /* data, a connection or a state change for the socket layer */
    void       *notify_context;

    int         in_use;
};

static struct tcp_pcb g_pcbs[TCP_MAX_PCB];
static uint16_t g_tcp_ephemeral = 49152;

/* ── ISS generator ─────────────────────────────────────────────────────── */
static uint32_t tcp_iss(void){ return (uint32_t)tick_count * 1000 + 0xA0B1C2D3u; }

/* ── TX/RX ring helpers ──────────────────────────────────────────────────── */
static uint32_t tx_avail(struct tcp_pcb *p){
    return (p->tx_tail > p->tx_head) ?
           (p->tx_tail - p->tx_head - 1) :
           (TCP_TX_BUF_SIZE - p->tx_head + p->tx_tail - 1);
}
static uint32_t rx_avail(struct tcp_pcb *p){
    return (p->rx_head >= p->rx_tail) ?
           (p->rx_head - p->rx_tail) :
           (TCP_RX_BUF_SIZE - p->rx_tail + p->rx_head);
}

static void tx_write(struct tcp_pcb *p, const uint8_t *data, uint32_t len){
    for(uint32_t i=0;i<len;i++){
        p->tx_buf[p->tx_head % TCP_TX_BUF_SIZE] = data[i];
        p->tx_head++;
    }
}
static uint32_t rx_read(struct tcp_pcb *p, uint8_t *buf, uint32_t maxlen){
    uint32_t av = rx_avail(p); if(av>maxlen)av=maxlen;
    for(uint32_t i=0;i<av;i++) buf[i]=p->rx_buf[(p->rx_tail+i)%TCP_RX_BUF_SIZE];
    p->rx_tail += av;
    return av;
}

/* ── Checksum (pseudo-header) ────────────────────────────────────────────── */
static uint16_t tcp_cksum(ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len){
    uint32_t s=0;
    /* Pseudo-header */
    s += (src>>16)&0xFFFF; s += src&0xFFFF;
    s += (dst>>16)&0xFFFF; s += dst&0xFFFF;
    s += htons(IP_PROTO_TCP);
    s += htons(len);
    /* TCP segment */
    const uint16_t *p=(const uint16_t*)seg;
    uint16_t l=len;
    while(l>1){s+=*p++;l-=2;}
    if(l) s+=*(const uint8_t*)p;
    while(s>>16) s=(s&0xFFFF)+(s>>16);
    return (uint16_t)~s;
}

/* ── Send a segment ──────────────────────────────────────────────────────── */
static void tcp_send_seg(struct tcp_pcb *p, uint8_t flags,
                          const uint8_t *data, uint16_t dlen,
                          uint32_t seq){
    uint8_t buf[sizeof(tcp_hdr_t) + TCP_MSS];
    if(dlen > TCP_MSS) dlen = TCP_MSS;
    tcp_hdr_t *h = (tcp_hdr_t*)buf;
    h->sport  = htons(p->local_port);
    h->dport  = htons(p->remote_port);
    h->seq    = htonl(seq);
    h->ack    = (flags & TCP_ACK) ? htonl(p->rcv_nxt) : 0;
    h->off_res= (5<<4);   /* 20-byte header, no options */
    h->flags  = flags;
    h->wnd    = htons((uint16_t)TCP_WINDOW);
    h->cksum  = 0;
    h->urg    = 0;
    if(dlen && data) for(uint16_t i=0;i<dlen;i++) buf[sizeof(tcp_hdr_t)+i]=data[i];
    h->cksum = tcp_cksum(p->local_ip, p->remote_ip, buf, (uint16_t)(sizeof(tcp_hdr_t)+dlen));
    ip4_send(p->remote_ip, IP_PROTO_TCP, buf, (uint16_t)(sizeof(tcp_hdr_t)+dlen));
}

static void tcp_send_rst(ip4_t src_ip, ip4_t dst_ip,
                          uint16_t sport, uint16_t dport,
                          uint32_t seq, uint32_t ack){
    /* Synthetic PCB for RST */
    struct tcp_pcb fake;
    fake.local_ip=dst_ip; fake.remote_ip=src_ip;
    fake.local_port=dport; fake.remote_port=sport;
    fake.rcv_nxt=ack;
    tcp_send_seg(&fake, TCP_RST|TCP_ACK, (void*)0, 0, seq);
}

/* ── PCB allocation ──────────────────────────────────────────────────────── */
static struct tcp_pcb *pcb_alloc(void){
    for(int i=0;i<TCP_MAX_PCB;i++) if(!g_pcbs[i].in_use){
        struct tcp_pcb *p = &g_pcbs[i];
        /* Zero fields manually (no memset in freestanding kernel) */
        p->state=TCP_CLOSED; p->local_ip=0; p->remote_ip=0;
        p->local_port=0; p->remote_port=0;
        p->snd_nxt=0; p->snd_una=0; p->snd_wnd=TCP_MSS;
        p->rcv_nxt=0; p->rcv_wnd=TCP_WINDOW; p->iss=0;
        p->tx_head=0; p->tx_tail=0;
        p->rx_head=0; p->rx_tail=0;
        p->rto_ticks=300; p->rto_timer=0;
        p->backlog_head=0; p->backlog_tail=0;
        p->parent=(void*)0;
        p->notify=(void*)0; p->notify_context=(void*)0;
        for(int j=0;j<8;j++) p->backlog[j]=(void*)0;
        p->in_use=1;
        return p;
    }
    return (void*)0;
}
static void pcb_free(struct tcp_pcb *p){ p->in_use=0; p->state=TCP_CLOSED; }

static struct tcp_pcb *pcb_find(ip4_t rip, uint16_t rport, uint16_t lport){
    for(int i=0;i<TCP_MAX_PCB;i++){
        struct tcp_pcb *p=&g_pcbs[i];
        if(!p->in_use) continue;
        if(p->local_port==lport && p->remote_port==rport && p->remote_ip==rip)
            return p;
    }
    return (void*)0;
}
static struct tcp_pcb *pcb_find_listener(uint16_t lport){
    for(int i=0;i<TCP_MAX_PCB;i++){
        struct tcp_pcb *p=&g_pcbs[i];
        if(p->in_use && p->state==TCP_LISTEN && p->local_port==lport)
            return p;
    }
    return (void*)0;
}

/* ── Ephemeral port ─────────────────────────────────────────────────────── */
static uint16_t next_ephemeral(void){
    uint16_t p=g_tcp_ephemeral++;
    if(g_tcp_ephemeral>60999) g_tcp_ephemeral=49152;
    return p;
}

/* ── Public API ──────────────────────────────────────────────────────────── */
void tcp_init(void){
    for(int i=0;i<TCP_MAX_PCB;i++) g_pcbs[i].in_use=0;
}

/* Connect: returns PCB pointer (polling for completion needed) */
struct tcp_pcb *tcp_connect(ip4_t dst, uint16_t dport){
    struct tcp_pcb *p = pcb_alloc();
    if(!p) return (void*)0;
    p->local_ip    = g_my_ip;
    p->remote_ip   = dst;
    p->local_port  = next_ephemeral();
    p->remote_port = dport;
    p->iss         = tcp_iss();
    p->snd_nxt     = p->iss + 1;
    p->snd_una     = p->iss;
    p->state       = TCP_SYN_SENT;
    p->rto_timer   = 0;
    tcp_send_seg(p, TCP_SYN, (void*)0, 0, p->iss);
    return p;
}

/* Listen */
struct tcp_pcb *tcp_listen(uint16_t lport){
    struct tcp_pcb *p = pcb_alloc();
    if(!p) return (void*)0;
    p->local_ip   = g_my_ip;
    p->local_port = lport;
    p->state      = TCP_LISTEN;
    return p;
}

/* Accept: returns accepted PCB or NULL */
struct tcp_pcb *tcp_accept(struct tcp_pcb *listener){
    if(!listener || listener->state != TCP_LISTEN) return (void*)0;
    if(listener->backlog_tail == listener->backlog_head) return (void*)0;
    struct tcp_pcb *p = listener->backlog[listener->backlog_tail % 8];
    listener->backlog_tail++;
    return p;
}

/* Write: copy data into TX buffer */
int tcp_write(struct tcp_pcb *p, const uint8_t *data, uint32_t len){
    if(!p || p->state != TCP_ESTABLISHED) return -1;
    uint32_t avail = tx_avail(p);
    if(len > avail) len = avail;
    tx_write(p, data, len);
    network_request_service();
    return (int)len;
}

/* Read: copy from RX buffer */
int tcp_read(struct tcp_pcb *p, uint8_t *buf, uint32_t maxlen){
    if(!p) return -1;
    return (int)rx_read(p, buf, maxlen);
}

int tcp_rx_available(struct tcp_pcb *p){ return p ? (int)rx_avail(p) : 0; }
int tcp_established(struct tcp_pcb *p){ return p && p->state==TCP_ESTABLISHED; }
int tcp_connected(struct tcp_pcb *p){ return p && (p->state==TCP_ESTABLISHED||p->state==TCP_SYN_SENT||p->state==TCP_SYN_RCVD); }

void tcp_set_notify(struct tcp_pcb *p, void (*notify)(void *context), void *context){
    p->notify = notify;
    p->notify_context = context;
}

static void pcb_notify(struct tcp_pcb *p){
    if(p && p->notify) p->notify(p->notify_context);
}

/* Close */
void tcp_close(struct tcp_pcb *p){
    if(!p) return;
    if(p->state==TCP_ESTABLISHED){
        tcp_send_seg(p, TCP_FIN|TCP_ACK, (void*)0, 0, p->snd_nxt);
        p->snd_nxt++;
        p->state=TCP_FIN_WAIT1;
    } else {
        pcb_free(p);
    }
}

/* ── RX processing ──────────────────────────────────────────────────────── */
void tcp_rx(ip4_t src_ip, const uint8_t *seg, uint16_t len){
    if(len < (int)sizeof(tcp_hdr_t)) return;
    const tcp_hdr_t *h = (const tcp_hdr_t*)seg;
    uint8_t  hlen  = (uint8_t)((h->off_res >> 4) * 4);
    if(hlen < 20 || hlen > len) return;
    uint16_t sport = ntohs(h->sport);
    uint16_t dport = ntohs(h->dport);
    uint8_t  flags = h->flags;
    uint32_t seq   = ntohl(h->seq);
    uint32_t ack   = ntohl(h->ack);
    uint16_t wnd   = ntohs(h->wnd);
    const uint8_t *data = seg + hlen;
    uint16_t dlen  = (uint16_t)(len - hlen);

    struct tcp_pcb *p = pcb_find(src_ip, sport, dport);

    /* SYN to a listener */
    if(!p && (flags & TCP_SYN) && !(flags & TCP_ACK)){
        struct tcp_pcb *l = pcb_find_listener(dport);
        if(!l){ tcp_send_rst(src_ip,g_my_ip,sport,dport,0,seq+1); return; }
        /* Accept new connection */
        struct tcp_pcb *np = pcb_alloc();
        if(!np) return;
        np->local_ip    = g_my_ip;
        np->remote_ip   = src_ip;
        np->local_port  = dport;
        np->remote_port = sport;
        np->iss         = tcp_iss();
        np->snd_nxt     = np->iss + 1;
        np->snd_una     = np->iss;
        np->rcv_nxt     = seq + 1;
        np->snd_wnd     = wnd;
        np->state       = TCP_SYN_RCVD;
        np->parent      = l;
        tcp_send_seg(np, TCP_SYN|TCP_ACK, (void*)0, 0, np->iss);
        return;
    }
    if(!p) return;

    if(flags & TCP_RST){ pcb_notify(p); pcb_free(p); return; }

    /* Update remote window */
    p->snd_wnd = wnd;

    switch(p->state){
    case TCP_SYN_SENT:
        if((flags & (TCP_SYN|TCP_ACK)) == (TCP_SYN|TCP_ACK)){
            p->rcv_nxt = seq + 1;
            p->snd_una = ack;
            p->state   = TCP_ESTABLISHED;
            tcp_send_seg(p, TCP_ACK, (void*)0, 0, p->snd_nxt);
            serial_puts("[tcp] connected\n");
        }
        break;
    case TCP_SYN_RCVD:
        if((flags & TCP_ACK) && ack == p->snd_nxt){
            p->snd_una = ack;
            p->state   = TCP_ESTABLISHED;
            /* Queue in parent backlog */
            if(p->parent){
                int bh = p->parent->backlog_head;
                p->parent->backlog[bh%8] = p;
                p->parent->backlog_head++;
                pcb_notify(p->parent);
            }
        }
        break;
    case TCP_ESTABLISHED:
        /* Update ACK */
        if(flags & TCP_ACK) p->snd_una = ack;
        /* Receive data */
        if(dlen > 0){
            /* Write into RX ring */
            for(uint16_t i=0;i<dlen;i++)
                p->rx_buf[(p->rx_head+i)%TCP_RX_BUF_SIZE]=data[i];
            p->rx_head += dlen;
            p->rcv_nxt += dlen;
            tcp_send_seg(p, TCP_ACK, (void*)0, 0, p->snd_nxt);
        }
        if(flags & TCP_FIN){
            p->rcv_nxt++;
            p->state = TCP_CLOSE_WAIT;
            tcp_send_seg(p, TCP_ACK, (void*)0, 0, p->snd_nxt);
        }
        break;
    case TCP_FIN_WAIT1:
        if(flags & TCP_ACK) p->snd_una=ack;
        if(flags & TCP_FIN){
            p->rcv_nxt++;
            tcp_send_seg(p, TCP_ACK, (void*)0, 0, p->snd_nxt);
            p->state = (p->snd_una==p->snd_nxt) ? TCP_TIME_WAIT : TCP_CLOSING;
        } else if(p->snd_una==p->snd_nxt) {
            p->state=TCP_FIN_WAIT2;
        }
        break;
    case TCP_FIN_WAIT2:
        if(flags & TCP_FIN){
            p->rcv_nxt++;
            tcp_send_seg(p, TCP_ACK, (void*)0, 0, p->snd_nxt);
            p->state=TCP_TIME_WAIT;
            p->rto_timer=200; /* 2-MSL wait: 2 seconds @ 100Hz */
        }
        break;
    case TCP_CLOSE_WAIT:
        if(flags & TCP_ACK) p->snd_una=ack;
        break;
    case TCP_LAST_ACK:
        if(flags & TCP_ACK){ pcb_free(p); }
        break;
    case TCP_CLOSING:
        if(flags & TCP_ACK){ p->state=TCP_TIME_WAIT; p->rto_timer=200; }
        break;
    default: break;
    }
    pcb_notify(p);
}

/* ── Timers, run by the network thread with the ticks elapsed since its last pass ── */
static uint32_t timer_advance(uint32_t *timer, uint32_t elapsed_ticks){
    *timer = (*timer > elapsed_ticks) ? *timer - elapsed_ticks : 0;
    return *timer;
}

/* Sends queued data while the peer's window has room. */
static void tcp_flush(struct tcp_pcb *p){
    for(;;){
        uint32_t in_flight = p->snd_nxt - p->snd_una;
        if(in_flight >= p->snd_wnd || p->snd_nxt >= p->tx_head) return;
        uint16_t chunk=(uint16_t)(p->tx_head-p->snd_nxt);
        if(chunk>TCP_MSS) chunk=TCP_MSS;
        if(chunk>(p->snd_wnd-in_flight)) chunk=(uint16_t)(p->snd_wnd-in_flight);
        if(!chunk) return;
        tcp_send_seg(p, TCP_PSH|TCP_ACK, p->tx_buf + (p->snd_nxt % TCP_TX_BUF_SIZE), chunk, p->snd_nxt);
        p->snd_nxt += chunk;
        p->rto_timer = p->rto_ticks;
    }
}

void tcp_tick(uint32_t elapsed_ticks){
    for(int i=0;i<TCP_MAX_PCB;i++){
        struct tcp_pcb *p=&g_pcbs[i];
        if(!p->in_use) continue;

        if(p->state==TCP_TIME_WAIT){
            if(!timer_advance(&p->rto_timer, elapsed_ticks)) pcb_free(p);
            continue;
        }

        uint32_t timer_was_running = p->rto_timer;
        if(p->state==TCP_ESTABLISHED) tcp_flush(p);
        else if(timer_was_running) timer_advance(&p->rto_timer, elapsed_ticks);

        /* Retransmit from snd_una on timeout */
        if(p->state==TCP_ESTABLISHED && timer_was_running && !timer_advance(&p->rto_timer, elapsed_ticks) &&
           p->snd_una!=p->snd_nxt){
            uint16_t chunk=(uint16_t)(p->snd_nxt-p->snd_una);
            if(chunk>TCP_MSS) chunk=TCP_MSS;
            tcp_send_seg(p, TCP_PSH|TCP_ACK, p->tx_buf+(p->snd_una%TCP_TX_BUF_SIZE), chunk, p->snd_una);
            p->rto_ticks = (p->rto_ticks < 3000) ? p->rto_ticks*2 : 3000;
            p->rto_timer = p->rto_ticks;
        }

        /* CLOSE_WAIT: send FIN once the application's data is out */
        if(p->state==TCP_CLOSE_WAIT && p->tx_head==p->snd_nxt){
            tcp_send_seg(p, TCP_FIN|TCP_ACK, (void*)0, 0, p->snd_nxt);
            p->snd_nxt++;
            p->state=TCP_LAST_ACK;
        }
    }
}

uint32_t tcp_next_timer_ticks(void){
    uint32_t earliest = 0;
    for(int i=0;i<TCP_MAX_PCB;i++){
        struct tcp_pcb *p=&g_pcbs[i];
        if(!p->in_use || !p->rto_timer) continue;
        if(!earliest || p->rto_timer < earliest) earliest = p->rto_timer;
    }
    return earliest;
}
