/* kernel/net/core/net.c — the network thread, Ethernet dispatch, interface events and the boot self-test (see docs/drivers/network.md). */
#include "net.h"
#include "network_interface.h"
#include "network_timer.h"
#include "network_lock.h"
#include "net/core/neighbour/neighbour.h"
#include "net/ipv4/ipv4.h"
#include "net/ipv4/dhcp/dhcp.h"
#include "net/ipv6/ipv6.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/filter/firewall.h"
#include "net/ipv6/dhcpv6/dhcpv6.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"
#include "core/kernel_services.h"
#include "compatibility/linux/process/wait.h"
#include "power/sleep/thread_freezer.h"

static wait_queue_t network_wait_queue = WAIT_QUEUE_INITIALIZER;
static volatile uint32_t network_work_pending;
static uint64_t frames_malformed;

static network_frame_tap_t frame_tap;

void network_set_frame_tap(network_frame_tap_t tap) { frame_tap = tap; }

static void receive_frame(network_interface_t *interface, const uint8_t *frame, uint32_t length) {
    if (length < ETHERNET_HEADER_LENGTH) { frames_malformed++; interface->statistics.receive_errors++; return; }
    if (frame_tap) frame_tap(interface, frame, length);
    uint16_t type = ntohs(((const ethernet_header_t *)frame)->type);
    if (type == ETHERNET_TYPE_ARP) {
        if (length < ETHERNET_HEADER_LENGTH + 28) { frames_malformed++; interface->statistics.receive_errors++; return; }
        neighbour_arp_receive(interface, frame, length);
    } else if (type == ETHERNET_TYPE_IP4) {
        ipv4_receive(interface, frame + ETHERNET_HEADER_LENGTH, length - ETHERNET_HEADER_LENGTH);
    } else if (type == ETHERNET_TYPE_IP6) {
        ipv6_receive(interface, frame + ETHERNET_HEADER_LENGTH, length - ETHERNET_HEADER_LENGTH);
    }
}

static network_change_observer_t change_observer;

void network_interface_set_change_observer(network_change_observer_t observer) { change_observer = observer; }

void network_interface_changed(network_interface_t *interface, network_change_t change) {
    if (change_observer) change_observer(interface, change);
    switch (change) {
    case NETWORK_CHANGE_LINK:
        if (!network_interface_is_running(interface)) neighbour_flush_interface(interface);
        dhcp_interface_changed(interface);
        addrconf_interface_changed(interface);
        break;
    case NETWORK_CHANGE_ADDRESS_ADDED:
        neighbour_announce(interface);
        break;
    case NETWORK_CHANGE_ADDRESS_REMOVED:
        neighbour_flush_interface(interface);
        break;
    case NETWORK_CHANGE_REMOVED:
        break;
    }
}

void network_request_service(void) {
    __atomic_store_n(&network_work_pending, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&network_wait_queue);
}

void network_socket_wakeup(struct linux_wait_queue *queue) {
    if (queue) linux_wait_queue_wake(queue, LINUX_WAKE_ALL);
}

static int network_work_is_pending(void *context) {
    (void)context;
    return network_work_pending != 0 || system_sleep_freezing();
}

/* The earliest stack timer as a tick deadline (0 = none); an interface without interrupts needs the next tick. */
static uint64_t network_next_deadline(void) {
    uint64_t deadline = 0;
    uint64_t timer_deadline = network_timers_next_deadline();
    if (timer_deadline) deadline = (timer_deadline * 1000000ULL + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
    for (int position = 0; position < network_interface_count(); position++)
        if (!network_interface_at(position)->interrupt_driven && (!deadline || tick_count + 1 < deadline))
            deadline = tick_count + 1;
    return deadline;
}

/* One pass over the interfaces and timers under the network lock; non-zero when a driver has more frames waiting. */
static int network_service(void) {
    int budget_exhausted;
    network_lock_acquire();
    network_interface_poll_all(&budget_exhausted);
    network_interface_flush_transmit_all();
    network_interface_process_deferred();
    network_interface_refresh_links();
    network_timers_run(network_milliseconds());
    network_lock_release();
    return budget_exhausted;
}

/* Freezable: while devices sleep it parks, so nothing sends through a suspended NIC (docs/drivers/sleep.md). */
static void network_thread(void) {
    system_sleep_freezable_register(&network_wait_queue);
    for (;;) {
        system_sleep_freezer_point();
        __atomic_store_n(&network_work_pending, 0, __ATOMIC_RELEASE);
        if (network_service()) {
            // More frames are waiting: let other threads run, then poll again.
            sched_yield();
            continue;
        }
        network_lock_acquire();
        uint64_t deadline = network_next_deadline();
        network_lock_release();
        wait_queue_wait_timeout(&network_wait_queue, network_work_is_pending, NULL, deadline);
    }
}

/* ── Boot self-test: malformed frames must be dropped and counted, never answered (see docs/testing.md) ── */

static uint32_t self_test_transmissions;

static int self_test_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    (void)interface; (void)frame; (void)length;
    self_test_transmissions++;
    return 0;
}
static int  self_test_poll(network_interface_t *interface, int budget) { (void)interface; (void)budget; return 0; }
static void self_test_read_link(network_interface_t *interface, network_link_t *link) { (void)interface; link->up = 1; }

static const network_driver_operations_t self_test_operations = {
    .send = self_test_send, .poll = self_test_poll, .read_link = self_test_read_link,
};

/* Builds an Ethernet + IPv4 frame for the test interface address 192.0.2.1 with a correct header checksum. */
static uint32_t self_test_frame(uint8_t *frame, uint8_t protocol, uint16_t claimed_length, uint32_t real_length) {
    memory_set(frame, 0, real_length);
    ethernet_header_t *ethernet = (ethernet_header_t *)frame;
    ethernet->type = htons(ETHERNET_TYPE_IP4);
    ipv4_header_t *header = (ipv4_header_t *)(frame + ETHERNET_HEADER_LENGTH);
    header->version_and_length = 0x45;
    header->total_length = htons(claimed_length);
    header->time_to_live = 64;
    header->protocol = protocol;
    header->source = IP4(192, 0, 2, 2);
    header->destination = IP4(192, 0, 2, 1);
    header->checksum = internet_checksum(header, IPV4_HEADER_LENGTH);
    return real_length;
}

static uint64_t self_test_drop_total(void) {
    return frames_malformed + ipv4_drops.truncated + ipv4_drops.bad_header + ipv4_drops.bad_checksum + ipv4_drops.not_for_us +
           ipv4_drops.reassembly_failed + ipv4_drops.bad_transport;
}

static void network_self_test(void) {
    static network_interface_t test_interface;
    uint8_t frame[128];
    test_interface.hardware_type = ARPHRD_ETHER;
    test_interface.mtu = ETHERNET_MTU;
    test_interface.administrative_flags = IFF_UP | IFF_BROADCAST;
    test_interface.operations = &self_test_operations;
    test_interface.link.up = 1;
    test_interface.has_address = 1;
    test_interface.ipv4.address = IP4(192, 0, 2, 1);
    test_interface.ipv4.prefix_length = 24;
    test_interface.ipv4.broadcast = IP4(192, 0, 2, 255);
    int dropped = 0, total = 0;
    for (int test = 0; test < 10; test++) {
        uint32_t length = 0;
        ipv4_header_t *header = (ipv4_header_t *)(frame + ETHERNET_HEADER_LENGTH);
        uint8_t *payload = frame + ETHERNET_HEADER_LENGTH + IPV4_HEADER_LENGTH;
        switch (test) {
        case 0: length = 10; memory_set(frame, 0, length); break;                                    // runt Ethernet frame
        case 1: length = self_test_frame(frame, IP_PROTOCOL_UDP, 28, ETHERNET_HEADER_LENGTH + 12); break;  // truncated IPv4 header
        case 2: length = self_test_frame(frame, IP_PROTOCOL_UDP, 1500, 60); break;                   // total length past the frame
        case 3: length = self_test_frame(frame, IP_PROTOCOL_UDP, 28, 62);
                header->version_and_length = 0x65; break;                                           // IPv6 version in IPv4
        case 4: length = self_test_frame(frame, IP_PROTOCOL_UDP, 28, 62);
                header->checksum ^= 0x1234; break;                                                   // bad header checksum
        case 5: length = self_test_frame(frame, IP_PROTOCOL_UDP, 28, 62);
                payload[5] = 200; break;                                                             // UDP length past the datagram
        case 6: length = self_test_frame(frame, IP_PROTOCOL_TCP, 40, 62);
                payload[12] = 0xF0; break;                                                           // TCP data offset past the segment
        case 7: length = self_test_frame(frame, IP_PROTOCOL_ICMP, 28, 62);
                payload[0] = 8; payload[2] = 0x55; break;                                            // ICMP echo with a bad checksum
        case 8: length = self_test_frame(frame, IP_PROTOCOL_UDP, 36, 62);
                header->fragment = htons(0x1FFF);
                header->checksum = 0; header->checksum = internet_checksum(header, IPV4_HEADER_LENGTH); break;  // fragment past 64 KiB
        case 9: length = 20; memory_set(frame, 0, length);
                ((ethernet_header_t *)frame)->type = htons(ETHERNET_TYPE_ARP); break;               // truncated ARP
        }
        uint64_t before = self_test_drop_total();
        network_interface_receive(&test_interface, frame, length);
        total++;
        if (self_test_drop_total() > before) dropped++;
    }
    if (dropped == total && !self_test_transmissions) serial_puts("[net] self-test malformed frames dropped (");
    else serial_puts("[net] self-test FAILED: malformed frames dropped (");
    serial_put_decimal((uint64_t)dropped); serial_puts(" of "); serial_put_decimal((uint64_t)total); serial_puts(")\n");
}

void network_shutdown(void) {
    network_lock_acquire();
    for (int position = 0; position < network_interface_count(); position++) {
        dhcp_interface_release(network_interface_at(position));
        dhcpv6_interface_release(network_interface_at(position));
    }
    network_interface_flush_transmit_all();
    network_lock_release();
}

void net_init(void) {
    network_lock_acquire();
    network_interface_loopback();
    network_interface_set_receive_handler(receive_frame);
    addrconf_initialize();
    network_self_test();   // the IP and transport checks, before the default rules would drop the test frames
    firewall_initialize();
    dhcp_self_test_start();
    dhcpv6_self_test_start();
    for (int position = 0; position < network_interface_count(); position++) {
        dhcp_interface_changed(network_interface_at(position));
        addrconf_interface_changed(network_interface_at(position));
    }
    network_lock_release();
    kernel_thread_start_lock_free(network_thread);
}
