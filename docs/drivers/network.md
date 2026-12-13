# Network drivers and the network interface layer

Phase H4. Status as of 2026-12-12.

## Layers
```
kernel/net/core/net.c                 ARP, IPv4, UDP, DHCP, link self-test   (tcp.c, socket.c on top)
        │  network_interface_send / network_interface_poll / receive handler
kernel/net/core/network_interface.c   interface table: name, MAC, link, driver callbacks
        │  network_driver_operations_t { send, poll, read_link }
hal/net/<driver>.c                    one file per NIC family, all on hal/bus/pci + network_driver.c helpers
```

### Interface layer (`kernel/net/core/network_interface.h`)
- A driver calls `network_interface_register(driver_name, mac_address, operations, driver_context)` once per NIC it
  initialized. Interfaces are named `eth0`, `eth1`, … in probe order. The table holds at most 8 interfaces and is static.
- `operations->send(interface, frame, length)` queues one Ethernet frame without FCS. It never blocks: when the transmit
  ring is full it returns -1 and the frame is dropped (TCP retransmits).
- `operations->poll(interface, budget)` hands at most `budget` (16) received frames to `network_interface_receive()`,
  which passes them to the stack's receive handler. The receive buffer is only valid during the call.
- `operations->read_link(interface, link)` fills `network_link_t` (up, full duplex, speed in Mbit/s, 0 = unknown) from
  hardware registers. `network_interface_refresh_link()` stores it in `interface->link`.
- A `polling` flag per interface stops re-entry when the stack sends a frame (and waits for an ARP reply) from inside a
  receive callback.

This is the replacement for the old `hal/net/lan.c`, which had its own copy of e1000 and RTL8139 probing.
Its tray-facing API (`lan_get_adapter`, `lan_status`, `lan_get_ip`, …) had no callers left (the only user was the
never-built `kernel/net/tcp/tcpip.c`), so both were deleted. The same information is now
`network_interface_count()` / `network_interface_at()` (name, MAC, `link`) plus the stack's `g_my_ip`. The tray lives in
userspace, so it will read this through a Linux-compatible interface (`/sys/class/net/*` and the `SIOCGIF*` ioctls)
once the shell needs it.

### Stack binding (single interface for now)
`net.c` has one IPv4 configuration (`g_my_ip`, `g_my_mask`, `g_my_gw`). It binds to the **first interface whose link
is up** (`network_interface_first_with_link()`), retrying once per second until one appears, then starts DHCP on it.
IPv4 frames from other interfaces are ignored; their ARP frames are only used by the link self-test.
Later work: per-interface IPv4 configuration, a routing table that picks the interface per destination, link-down
handling (rebind + new DHCP lease), and IPv6.

### Interrupts and the network thread (S7)
Every NIC driver attaches its interrupt with `pci_attach_interrupt` (`pci_attach_interrupt_without_msix` for igc,
`virtio_transport_attach_interrupt` for virtio-net), unmasks its receive and link causes and sets
`interrupt_driven` on its interface. The handler reads and acknowledges the cause register (`ICR`, `ISR`,
`IntrStatus`, the virtio ISR on INTx) and calls `network_request_service()`, which is interrupt-safe and wakes the
network thread (`kernel/net/core/net.c`).

The network thread polls every interface with a budget of `NETWORK_INTERFACE_POLL_BUDGET` frames, runs ARP, DHCP and
TCP timers, then sleeps until the next interrupt or the earliest stack deadline (`network_next_deadline`: DHCP retry, link
self-test, bind retry, TCP retransmit). When the budget runs out it yields and polls again. An interface without an
interrupt makes the thread wake once per tick. Socket syscalls never poll: each AF_INET socket sets a TCP notify hook
(`tcp_set_notify`), and the network thread runs it after data, a new connection or a state change, which wakes only
that socket's wait queue. TCP queues outgoing data and calls `network_request_service()` too.

With nothing to do, the network costs no wakeups (see [../scheduler.md](../scheduler.md#measured-qemu-q35-4-cpus-tcg)).
r8169 and igc have no QEMU model, so their interrupt paths are untested.

### Boot self-test
At boot every interface sends an ARP request for 10.0.2.2 (the QEMU user-network gateway) with sender address 0.0.0.0,
up to 5 times, one second apart. The first reply prints `[NET] eth1 (rtl8139): ARP reply from 10.0.2.2`; after 5
attempts it prints `no ARP reply from 10.0.2.2`. This proves that each NIC really transmits and receives, and
`make test` checks it for virtio-net, RTL8139 and e1000e (see [../testing.md](../testing.md)). On a real network the
probe is harmless and simply gets no reply.

## Shared driver helpers (`hal/net/network_driver.c`)
`network_drivers_probe_all()` is the probe list (called from `kmain`). Helpers: `network_probe_devices()` (exact
vendor/device ID match on the shared PCI driver), `network_map_registers()` (first memory BAR through `vmm_map_mmio`),
`network_dma_allocate()` (`dma_allocate` from `kernel/mm/dma`, optionally rejected above 4 GB for 32-bit DMA engines),
`network_wait_for_bits()` (bounded register poll on `POLL_UNTIL` from `hal/cpu/poll.h`) and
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
- **Not implemented: ULP and LANPHYPC.** The I218/I219 PHY can be left in Ultra Low Power mode by firmware or another
  OS, and the PHY interconnect may need the `LANPHYPC` power-cycle toggle (`CTRL` bits 16/17) before it answers.
  Linux handles this in `e1000_init_phy_workarounds_pchlan` / `e1000_disable_ulp_lpt_lp` (through the ME `H2ME`
  register when `FWSM.FW_VALID` is set, otherwise through PHY registers). Without it the link can stay down.
- **Not implemented: PHY setup.** The driver relies on the PHY's power-on autonegotiation. It does no PHY register
  access over `MDIC`, no K1 or EEE configuration and no SPT/CNP workarounds (`FEXTNVM7`/`FEXTNVM11`, transmit ring flush
  on reset).
- **ME traffic.** On vPro/AMT systems the ME also uses the NIC (manageability filters). The driver does not program
  `MANC`, so firmware keeps its defaults.

### virtio-net
Uses the shared modern virtio-pci transport `hal/bus/virtio.c` (also used by virtio-blk): the vendor capability walk
maps the common, notify and device-config regions, `virtio_transport_negotiate` does the status handshake, `virtio_transport_setup_queue`
builds a split virtqueue. The receive queue interrupts (MSI-X or INTx); the transmit queue has its interrupts suppressed
and is reclaimed on the next send. Features negotiated: `VERSION_1`, `MAC`, `STATUS` (link state). Queue 0 receives,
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
descriptor with RS reports DONE immediately, so transmit slots free up without a transmit interrupt. Not implemented: PHY access (the internal GPY PHY
autonegotiates on its own), EEE, flow control, the I225 stepping workarounds.

### Wi-Fi
`wifi.c` only reports adapters on the serial log of the default kernel. The 802.11 stack comes from Linux through the
driver compatibility layer (phase H7): the Linux-compat ISO runs upstream cfg80211, mac80211 and `mac80211_hwsim`
([linux-driver-compatibility.md](linux-driver-compatibility.md#networking-and-wi-fi)).
- Every Ethernet-framed Linux netdev (a Wi-Fi station such as `wlan0`) is registered with `network_interface_register`
  by the shim's bridge, driver name `linux`, and gets the next `eth<N>` name. Frames go through the normal
  `send`/`network_interface_receive` path, so ARP, IPv4, DHCP and TCP need no Wi-Fi-specific code.
- The interface reports link up only when the netdev is running and associated (carrier on). Nothing can bring it up
  or associate yet: that needs `AF_NETLINK` for `wpa_supplicant` (ticket 3.2 in the compatibility plan).
- Real drivers (`iwlwifi`, `rtw88`/`rtw89`, `mt76`) are ticket 3.6.
