/*
 * kernel/net/socket.c — AF_INET socket allocation helpers
 */
#include "socket.h"
#include "tcp.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>

net_sock_t *net_sock_alloc(int sock_type) {
    net_sock_t *s = (net_sock_t *)kmalloc(sizeof(net_sock_t));
    if (!s) return (void*)0;
    s->pcb        = (void*)0;
    s->sock_type  = sock_type;
    s->nonblock   = 0;
    s->bind_port  = 0;
    s->bind_ip    = 0;
    s->queue      = (linux_wait_queue_t){ 0 };
    return s;
}

void net_sock_free(net_sock_t *s) {
    if (!s) return;
    if (s->pcb) tcp_close(s->pcb);
    kfree(s);
}
