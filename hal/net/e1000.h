/*
 * hal/net/e1000.h — Intel 82540EM (e1000) NIC driver
 * QEMU: -net nic,model=e1000  PCI 8086:100E
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

/* Receive / transmit callbacks */
typedef void (*e1000_rx_cb_t)(const uint8_t *frame, uint16_t len);

int      e1000_init(e1000_rx_cb_t rx_cb);   /* 0 = ok */
int      e1000_send(const uint8_t *frame, uint16_t len); /* 0 = ok */
void     e1000_poll(void);                  /* call from timer / IRQ */
void     e1000_get_mac(uint8_t mac[6]);
int      e1000_ready(void);
