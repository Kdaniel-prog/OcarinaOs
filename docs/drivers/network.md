# Network drivers and the network interface layer

Phase H4. Status as of 2026-12-13.

## Layers
```
kernel/net/...                        protocol stack: see ../network-stack.md
        │  network_interface_transmit / poll / receive handler
kernel/net/core/network_interface.c   interface table: lo + drivers, name, MAC, link, IPv4 address, statistics
        │  network_driver_operations_t { send, poll, read_link }
kernel/drivers/network/<driver>.c                    one file per NIC family, all on kernel/hal/bus/pci + network_driver.c helpers
```

### Interface layer (`kernel/net/core/network_interface.h`)
- `lo` is registered first (ifindex 1, 127.0.0.1/8, MTU 65536). A driver calls
  `network_interface_register(driver_name, mac_address, operations, driver_context)` once per NIC; interfaces are named
  `eth0`, `eth1`, … in probe order (ifindex 2 onwards). The table is static and holds at most 9 interfaces.
- `operations->send(interface, frame, length)` queues one Ethernet frame without FCS. It never blocks: when the transmit
  ring is full it returns -1. The interface layer then keeps the frame, in order, in the interface's transmit backlog
  (at most 256 frames) and retries from the network thread when the driver's transmit-done interrupt reports freed
  slots (`TXDW` on e1000/e1000e/igc, `TOK`/`TER` on RTL8139 and r8169, the virtio used-ring interrupt). Nothing is
  retried on a timer.
- `operations->poll(interface, budget)` hands at most `budget` (16) received frames to `network_interface_receive()`,
  which passes them to the stack's receive handler. The receive buffer is only valid during the call.
- `operations->read_link(interface, link)` fills `network_link_t` (up, full duplex, speed in Mbit/s, 0 = unknown).
  `network_interface_refresh_links()` stores it and reports link changes to the stack (DHCP INIT-REBOOT, neighbour flush).
- Each interface has Linux `IFF_*` flags (`IFF_UP` set by `SIOCSIFFLAGS`, `IFF_RUNNING` = up with carrier), an MTU,
  one IPv4 address with prefix and the `rtnl_link_stats`-style counters.
- Every driver receives all multicast frames (e1000/e1000e `RCTL.MPE`, igc `RCTL.MPE`, RTL8139 and r8169 `MAR0-7` all
  ones plus accept-multicast, virtio-net's default promiscuous receive mode), which IPv6 neighbour discovery and MLD need.
- `operations->set_mac_address(interface, mac)` (optional) programs a new station address.
  `network_interface_set_mac_address` (`SIOCSIFHWADDR`, `RTM_NEWLINK` `IFLA_ADDRESS`) refuses multicast and zero
  addresses with `EADDRNOTAVAIL` and drivers without the operation with `EOPNOTSUPP`, works while the link is up as
  on these Linux drivers, flushes the neighbour cache, sends a gratuitous ARP and makes the IPv6 addresses again
  (`NETDEV_CHANGEADDR`). The burned-in address stays in `permanent_mac_address` (`IFLA_PERM_ADDRESS`). Per-network
  random or stable addresses are a policy of userspace, as on Linux: NetworkManager's `cloned-mac-address=random/stable`
  and wpa_supplicant's `mac_addr=1/2` compute the address and set it through these two calls. Registers per driver:
  e1000/e1000e/igc receive address 0 (`RAL0`, `RAH0` with Address Valid), RTL8139 `IDR0-5` and r8169 `MAC0/MAC4` with
  `Cfg9346` unlocked, virtio-net `VIRTIO_NET_CTRL_MAC_ADDR_SET` on the control queue (needs `CTRL_VQ` and
  `CTRL_MAC_ADDR`, else `EOPNOTSUPP` as Linux; the command is not waited for, a second one while the first is
  outstanding gets `EBUSY`).
- Frames for `lo` and frames from the Linux driver shim are copied to a deferred queue, so no send recurses into the
  receive path and receive runs only in the network thread or at the end of a socket syscall.

### Interrupts and the network thread (S7)
Every NIC driver attaches its interrupt with `pci_attach_interrupt` (`pci_attach_interrupt_without_msix` for igc,
`virtio_transport_attach_interrupt` for virtio-net), unmasks its receive, link and transmit-done causes and sets
`interrupt_driven` on its interface. The handler reads and acknowledges the cause register (`ICR`, `ISR`,
`IntrStatus`, the virtio ISR on INTx) and calls `network_request_service()`, which is interrupt-safe and wakes the
network thread (`kernel/net/core/net.c`).

The network thread polls every interface with a budget of `NETWORK_INTERFACE_POLL_BUDGET` frames, processes deferred
frames, runs the stack timers, then sleeps until the next interrupt or the earliest timer
([../network-stack.md](../kernel/network-stack.md#network-thread-and-timers)). When the budget runs out it yields and polls
again. An interface without an interrupt makes the thread wake once per tick. Socket syscalls never poll: every UDP,
raw and TCP object points to its socket's wait queue, and the stack wakes only that queue when the socket becomes
readable, writable or fails (`network_socket_wakeup`). With nothing to do, the network costs no wakeups (see
[../scheduler.md](../kernel/scheduler.md#measured-qemu-q35-4-cpus-tcg)).
During system sleep the thread is frozen between jobs, so it never polls or sends through a suspended NIC
([sleep.md](sleep.md#locking)).
r8169 and igc have no QEMU model, so their interrupt paths are untested.

### Boot checks
Every Ethernet interface starts DHCP at boot; in QEMU's user network the lease line
`[DHCP] eth1 (rtl8139): IP=10.0.2.15/24 gateway 10.0.2.2 lease 86400 s` proves that the NIC transmits and receives,
and `make test` checks it for e1000, virtio-net, RTL8139 and e1000e (see [../testing.md](../testing.md)).

## Power (driver model hooks)
e1000, e1000e, igc, r8169 and RTL8139 have `suspend`, `resume` and `shutdown` ([driver-model.md](driver-model.md#power)):
suspend and shutdown stop receive, transmit and interrupts (igc and r8169 reset the chip), resume resets the chip again
(e1000e with its software flag and driver-loaded handshake), writes the station address back (a changed MAC survives)
and programs the same descriptor memory again. Frames sent while suspended are lost; the NIC reads as absent
(all-ones registers) until resume. virtio-net resets on suspend and on resume restores the transport and its three
queues on the same rings and posts every receive buffer again ([sleep.md](sleep.md#driver-resume)); shutdown stops its DMA
through the PCI bus-master clear. Step 30 pings through virtio-net and e1000e after every S3 and s2idle cycle. QEMU runs e1000, e1000e and RTL8139 through the cycle (step 20); igc and r8169 are
compiled and reviewed only (QEMU 11.1 has no `igc` or RTL8168 model here), so they stay NOT VERIFIED.

## Shared driver helpers (`kernel/drivers/network/network_driver.c`)
`network_drivers_probe_all()` registers the drivers with the driver model (called from `kmain`); each has a PCI ID
table (virtio-net matches virtio ID 1 on the virtio bus) and its interface appears in `/sys/class/net`
`network_dma_allocate()` (`dma_allocate` from `kernel/mm/dma` with the device's address limit: `DMA_LIMIT_32_BIT` for RTL8139 and r8169),
`network_wait_for_bits()` (bounded register poll on `POLL_UNTIL` from `kernel/hal/cpu/poll.h`) and
`network_copy_frame()` (copy + zero-pad to 60 bytes). Doorbell ordering uses `dma_memory_barrier()`. Each driver uses 32 receive and 32 transmit buffers of 2 KB
(RTL8139: an 8 KB receive ring and 4 transmit buffers): 130 to 145 KB of DMA memory per NIC, allocated only when the NIC
is present.

## Drivers
| Driver | File | PCI IDs | Hardware | Status |
|--------|------|---------|----------|--------|
| e1000 | `e1000.c` | 8086: 100C 100E 100F 1010 1015 1016 1017 101E 1026 | Intel 8254x (QEMU `-net nic,model=e1000`) | ✅ DHCP lease in `make test` step 2 |
| e1000e | `e1000e.c` | 8086: 10D3 10F6 150C | Intel 82574L/82574LA/82583V (QEMU `-device e1000e`) | ✅ ARP round trip in step 4 |
| e1000e | `e1000e.c` | 8086: I217, I218, I219 LM/V 1-24 (list in the file) | PCH-integrated MAC + I217/I218/I219 PHY | ⚠️ untested |
| virtio-net | `virtio_net.c` | 1AF4: 1000 (transitional), 1041 (modern) | QEMU/KVM `virtio-net-pci` | ✅ ARP round trip in step 4, DHCP when it is eth0 |
| rtl8139 | `rtl8139.c` | 10EC: 8139 | Realtek RTL8139 (QEMU `-device rtl8139`) | ✅ ARP round trip in step 4 |
| r8168 | `r8169.c` | 10EC: 8168 8161 | Realtek RTL8111/8168 gigabit | ⚠️ untested |
| r8125 | `r8169.c` | 10EC: 8125 3000 | Realtek RTL8125 2.5G, Killer E3000 | ⚠️ untested |
| igc | `igc.c` | 8086: 15F2 15F3 15F8 0D9F 3100 3101 5502 125B 125C 125D 3102 5503 | Intel I225/I226 2.5G | ⚠️ untested |
| Wi-Fi | `wifi.c` | class 02/80 + a table of chips that misreport their class | Intel, Qualcomm Atheros, Realtek, Broadcom, MediaTek | detection only |

### e1000 and e1000e
Both use legacy descriptors through the shared core in `e1000.c` (`e1000_start`): rings, receive address 0 (loaded from
the EEPROM/NVM by the hardware on reset), multicast table cleared, broadcast accepted, CRC stripped, short frames padded.
e1000e adds the PCIe reset sequence: stop bus mastering (`CTRL.GIO_MASTER_DISABLE`, wait for `STATUS.GIO_MASTER_ENABLE`
to clear), reset, wait for the NVM auto-read (`EECD.AUTO_RD`, or `STATUS.LAN_INIT_DONE` on PCH parts), then set
`CTRL_EXT.DRV_LOAD` so firmware knows a driver owns the NIC.

#### PCH-integrated I217/I218/I219: differences from the 82574L
On these chipsets the MAC sits in the PCH and the PHY is a separate chip on an SMBus/PCIe link, shared with the
Intel Management Engine (ME/AMT). What the driver does and what it does not do yet:
- **Semaphore.** Before the MAC reset it takes `EXTCNF_CTRL.SWFLAG` (0x0F00 bit 5) so the ME does not touch the MAC/PHY
  meanwhile, and releases it afterwards. If the ME never grants it the driver gives up.
- **No EEPROM.** The MAC address and configuration come from the shared SPI flash. The hardware loads them on reset;
  the driver waits for `STATUS.LAN_INIT_DONE`.
- **PHY and power handling.** The new e1000e PHY and PCH files include MDIC access,
  autonegotiation, ULP exit and LANPHYPC handling. After `make iso`, run
  `bash tools/test/hardware/hardware_routes.sh` for the QEMU 82574L DHCP path and link recovery.
  Physical PCH validation still needs link negotiation, cable reconnection, firmware
  ownership contention and traffic after suspend for each supported revision.
- **ME traffic.** On vPro/AMT systems the ME also uses the NIC (manageability filters). The driver does not program
  `MANC`, so firmware keeps its defaults.

### virtio-net
Uses the shared modern virtio-pci transport `kernel/hal/bus/virtio.c` (also used by virtio-blk): the vendor capability walk
maps the common, notify and device-config regions, `virtio_transport_negotiate` does the status handshake, `virtio_transport_setup_queue`
builds a split virtqueue. The receive queue interrupts (MSI-X or INTx). The transmit queue is reclaimed on each send
with its interrupts suppressed; only when the ring is full does the driver allow its interrupt
(`virtio_transport_queue_allow_interrupts`), so the used-ring interrupt wakes the backlog flush. Features negotiated: `VERSION_1`, `MAC`, `STATUS` (link state), `CTRL_VQ` and `CTRL_MAC_ADDR` (queue 2, MAC changes). Queue 0 receives,
queue 1 transmits, 32 entries each, one 2 KB buffer per descriptor with the 12-byte `virtio_net_hdr` in front.
The legacy (I/O port) transport is not supported: QEMU's transitional device offers both, and modern-only devices
(`disable-legacy=on`, ID 1041) work the same way.

### RTL8139
8 KB receive ring in WRAP mode (frames may run past the ring end into 2 KB of slack), `CAPR` = read offset - 16,
4 transmit buffers used round-robin (`TSD` OWN bit = free). A corrupt receive header triggers a full chip reset.
The chip can only DMA below 4 GB.

### RTL8111/8168/8125 (untested)
Written from the public Linux `r8169` register layout. C+ mode descriptors (OWN, EOR, FS, LS), 32-entry rings below
4 GB, `RxMaxSize` 2 KB. Differences handled for the 8125: 32-bit interrupt registers at 0x38/0x3C, transmit poll at
0x90, `RX_FETCH_DFLT_8125` and `TXCFG_AUTO_FIFO`. The RXDV gate (`MISC` bit 19, 8168G and newer) is cleared if firmware
left it set. Not implemented: the per-chip-version EPHY/PHY tweaks Linux applies in `rtl_hw_start_*`, PHY power-up
through `PHYAR`/OCP, and firmware patch loading (`rtl_nic/*.fw`). The driver relies on the PHY being in its power-on
autonegotiation state, which BIOS/UEFI normally leaves it in.

### Intel I225/I226 (untested)
Written from the public Linux `igc` register layout. Device reset (`CTRL.DEV_RST`), NVM auto-read wait, queue 0 with
advanced one-buffer descriptors (`SRRCTL.DESCTYPE` = 1, 2 KB buffers), transmit write-back threshold 0 so every
descriptor with RS reports DONE immediately and raises `TXDW`, which wakes the transmit backlog. Not implemented: PHY access (the internal GPY PHY
autonegotiates on its own), EEE, flow control, the I225 stepping workarounds.

### Wi-Fi
`wifi.c` only reports adapters on the serial log of the default kernel. The 802.11 stack comes from Linux through the
driver compatibility layer (phase H7): the Linux-compat ISO runs upstream cfg80211, mac80211 and `mac80211_hwsim`
([linux-driver-compatibility.md](linux-driver-compatibility.md#networking-and-wi-fi)).
- Every Ethernet-framed Linux netdev (a Wi-Fi station such as `wlan0`) is registered with `network_interface_add`
  by the shim's bridge, driver name `linux`, under the netdev's own name and ifindex. Frames go through the normal
  `send`/`network_interface_receive` path, so ARP, IPv4, DHCP and TCP need no Wi-Fi-specific code.
- The interface starts down; `ip link set wlan0 up` (`SIOCSIFFLAGS` or `RTM_NEWLINK`) runs the netdev's `dev_open`.
  It reports link up only when the netdev is running and associated (carrier on). `iw` reaches nl80211 over generic
  netlink. Unmodified `hostapd` and `wpa_supplicant` associate two `mac80211_hwsim` radios with WPA2-PSK (CCMP) and
  WPA3-SAE (GCMP, management frame protection); EAPOL frames go over nl80211 (control port), the l2_packet and DHCP
  server sockets are AF_PACKET sockets ([linux-abi.md](../kernel/linux-abi.md#sockets)). The kernel DHCP client leases over
  the encrypted link (smoke step 14).
- Real drivers (`iwlwifi`, `rtw88`/`rtw89`, `mt76`) are ticket 3.6.
