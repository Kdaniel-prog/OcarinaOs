/*
 * kernel/net/socket.h — AF_INET socket wrapper for the TCP/UDP stack
 * Used by kernel/linux/socket_syscalls.c to implement POSIX socket syscalls.
 */
#pragma once
#include <stdint.h>
#include "../../linux/wait.h"

struct tcp_pcb;

typedef struct net_sock {
    struct tcp_pcb *pcb;        /* TCP PCB — NULL until connect/listen */
    int             sock_type;  /* SOCK_STREAM=1, SOCK_DGRAM=2 */
    int             nonblock;   /* O_NONBLOCK set? */
    uint16_t        bind_port;  /* set by bind(), used by listen() */
    uint32_t        bind_ip;    /* set by bind() */
    linux_wait_queue_t queue;   /* woken by the TCP notify hook */
} net_sock_t;

net_sock_t *net_sock_alloc(int sock_type);
void        net_sock_free(net_sock_t *s);
