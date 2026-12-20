# Bluetooth (hardware phase H34–H37)

Status as of 2026-12-18. OcarinaOs runs one Bluetooth stack: Linux 6.18's own `net/bluetooth`, built from unmodified
upstream sources through the driver shim ([linux-driver-compatibility.md](linux-driver-compatibility.md)). Programs talk
to it through the Linux ABI (`AF_BLUETOOTH` sockets, the mgmt API, `/dev/vhci`, `/dev/uhid`), so unmodified BlueZ
runs on it. The hand-written HCI-over-USB driver that `kernel/drivers/bluetooth/` used to hold is gone.

Bluetooth is part of the opt-in Linux-compat image (`make linux-compatibility-iso`), like Wi-Fi. The default kernel
links no Linux code and has no `AF_BLUETOOTH` family (`socket()` returns `EAFNOSUPPORT`).

## Why the upstream stack
- HCI, L2CAP, SMP (Secure Simple Pairing, LE Secure Connections with ECDH P-256), RFCOMM, SCO, HIDP and the mgmt
  interface are about 60 000 lines that BlueZ, PipeWire and every desktop already speak to. A rewrite would never
  reach that coverage or interoperability.
- The pieces the stack needs from the shim are generic ones that Wi-Fi and the GPU drivers use as well: threads,
  workqueues, timers, skbs, crypto and the device model. The new parts are the system-call side (sockets, misc
  devices, input), and those are written once for every future Linux socket family or character device.

## Layers
```
BlueZ (btmgmt, bluetoothd, btvirt, testers) / bluetooth_guest_test     unmodified Ubuntu packages, Linux ABI
        │ socket(AF_BLUETOOTH) · socket(AF_ALG) · /dev/vhci · /dev/uhid · /dev/input/event*
kernel/compatibility/linux/network/driver_socket/   socket families implemented by the shim
kernel/driver_compatibility/linux/kernel_bridge_files.c   /dev nodes and files of Linux character devices
        │ device_bridge.h (plain C types, kernel side in device_bridge.c)
kernel/driver_compatibility/linux/network/socket/    struct socket, sock, proto_ops, sock_register, cmsg
kernel/driver_compatibility/linux/network/algorithm/ AF_ALG: ecb(aes) and cmac(aes) for BlueZ's emulator
kernel/driver_compatibility/linux/device/            misc devices, native evdev handler, firmware-node stubs
kernel/driver_compatibility/linux/system_call/       user memory, call entry, poll forwarding
        │
third_party/linux/source/net/bluetooth/       HCI core, mgmt, L2CAP, SMP, RFCOMM, SCO, HIDP (Linux 6.18)
third_party/linux/source/drivers/bluetooth/   hci_vhci (virtual controllers for the QEMU test)
third_party/linux/source/drivers/{hid,input}/ HID core, hid-generic, uhid, input core
third_party/linux/source/crypto/ecc*, ecdh*   P-256 ECDH for SMP; lib/crc/crc16.c, lib/kstrtox.c
```
The build list is `kernel/driver_compatibility/linux/upstream/bluetooth.mk`; `kbuild_objects.sh` reads the
upstream Makefiles with `linux.config`, as for Wi-Fi.

## Sockets
- `sys_socket` asks `driver_socket_family_present(domain)` for families it does not implement itself. The shim answers
  for every family a Linux `net_proto_family` registered with `sock_register` (`AF_BLUETOOTH`, `AF_ALG`).
- `driver_socket.c` is the OcarinaOs file for such a socket. Every operation copies its buffers into kernel memory
  first (addresses, data, control messages, options) and then calls the shim's `linux_compatibility_socket_*`, so the
  Linux code sees a kernel `msghdr` with a kernel `iov_iter`, the way `io_uring` and `kernel_sendmsg` callers look.
- `sendmsg` control messages reach the family (`socket_message_t.send_control`): `AF_ALG` needs `ALG_SET_OP`, and
  `sock_cmsg_send` parses the `SOL_SOCKET` records (`SO_PRIORITY`, `SO_TIMESTAMPING`) Linux accepts on every socket.
- `recvmsg` control data the family writes (`BT_SECURITY`/timestamps) goes back record by record.
- `ioctl`, `setsockopt`, `getsockopt`, `bind`, `connect`, `listen`, `accept`, `shutdown` and `getsockname` map 1:1.
  `accept` makes a new OcarinaOs file around the new Linux socket.
- HIDP's `HIDPCONNADD` passes L2CAP socket descriptors: `sockfd_lookup` resolves them through
  `linux_compatibility_socket_lookup`, which takes the shim's own file reference so the socket outlives the
  descriptor, as in Linux.
- Socket wake-ups: Linux `sk_data_ready`/`sk_write_space`/`sk_state_change` wake the socket's wait queue; a
  `poll_forward` entry on it wakes the OcarinaOs poller (poll, select, epoll), see "Poll" below.

### AF_ALG
BlueZ's controller emulator (`btvirt`, `src/shared/crypto.c`) computes link keys with `AF_ALG`. The shim implements the
two algorithms it opens: `skcipher` `ecb(aes)` on `lib/crypto/aes.c` and `hash` `cmac(aes)` on the shim's
`crypto_shash`. The listening socket takes `ALG_SET_KEY`; `accept` gives an operation socket that copies the key.
`sendmsg` gathers data (with `ALG_SET_OP` for the cipher, at most 64 KiB), `recvmsg` returns whole cipher blocks or the
digest. Each socket's state is guarded by `lock_sock`.

## Character devices
- `misc_register` in the shim (`device/misc_device.c`) registers the misc major (10) on the shim's character devices,
  as `drivers/char/misc.c` does, and makes `/dev/<name>` for the driver's minor through
  `linux_compatibility_device_node_create`, the same path as DRM's nodes
  ([linux-driver-compatibility.md](linux-driver-compatibility.md#files-and-device-nodes)); `hci_vhci` gives
  `/dev/vhci` (10:137), `uhid` gives `/dev/uhid` (10:239), both mode 0600 as devtmpfs makes them.
- Each `open` makes its own Linux `struct file` and calls the driver's `open`; `read`, `write`, `poll`, `ioctl` and
  `release` go to the driver's `file_operations` (`read_iter`/`write_iter` when there is no `read`/`write`).
- `readv`/`writev` reach the driver as one call with all segments (`file_operations_t.whole_vectors`), because Linux
  drivers treat one `write_iter` as one packet: BlueZ writes an HCI packet as a type byte plus the payload.

## User memory
- System calls copy user buffers into kernel memory before the shim sees them (`driver_socket.c`, the files of
  `kernel_bridge_files.c`), so most Linux code never touches user memory.
- Drivers that do call `copy_to_user`/`copy_from_user`, `get_user`/`put_user` (ioctls such as `HIDPCONNADD` and the HCI
  ioctls) reach `system_call/user_access.c`, which uses OcarinaOs `copy_from_user`/`copy_to_user` (SMAP-safe,
  `-EFAULT` on a bad address).
- A bounced `read`/`write` marks its kernel buffer in `current->journal_info` (Linux uses that field only for
  filesystems, which the shim has none of); `copy_*_user` on that range is a plain copy, every other address must be
  user memory.
- `get_user`/`put_user` are assembly stubs with Linux's register convention (address in `%rax` or `%rcx`, value in
  `%rdx` or `%rax`, error in `%eax`/`%ecx`); they save every other caller-saved register around the C call.
- `capable()` reads the calling process's capabilities (`CAP_NET_ADMIN` for mgmt and raw HCI, `CAP_NET_RAW`).

## Input (H36)
- `device/input.c` registers an input handler that matches every Linux `input_dev`, like Linux's evdev. Each device
  becomes a native `/dev/input/eventN` (`evdev_create`, the same nodes PS/2 and USB HID use), with its key, relative,
  switch, misc and absolute capabilities. The compositor and games see Bluetooth keyboards and mice like any other.
- HIDP keyboards and mice: `HIDPCONNADD` → `hid-core` → `hid-generic` → `hid-input` → the handler. When the
  link drops, the input core sends a release for every held key and a `SYN_REPORT` before the device goes away, and
  the native node is removed (`[evdev] /dev/input/eventN removed`). Readers still get those queued releases before
  `-ENODEV` ([input.md](input.md)), so no key stays held in a game that reads evdev directly.
- `uhid` lets user space (BlueZ's HoG profile for Bluetooth LE keyboards) create HID devices the same way.

## Audio (H37)
- A2DP (stereo) runs over L2CAP (AVDTP), which the test covers in both directions; the codec (SBC, AAC, LDAC) lives in
  user space (BlueZ + PipeWire), not in the kernel.
- HFP/HSP voice uses SCO links. The SCO socket layer is built in, but `btvirt` from BlueZ 5.72 reports no SCO buffers
  (`sco_max_pkt = 0`), and Linux 6.18 then refuses SCO links (`ECONNREFUSED`, as on Linux). The test reads the
  controller's SCO buffer count with `HCIGETDEVINFO` and reports SCO as SKIP with that reason; newer BlueZ emulators
  (5.79 and later) report SCO buffers, and the same test then connects and exchanges CVSD frames.

## Pairing and consent
- Pairing always asks the user. The policy lives in user space, on the mgmt API:
  - The agent sets IO capability `DisplayYesNo` (`MGMT_OP_SET_IO_CAPABILITY`), so Secure Simple Pairing uses numeric
    comparison and the kernel sends `MGMT_EV_USER_CONFIRM_REQUEST` on each side, also for "just works" peers
    (`confirm_hint = 1`).
  - The agent answers with `MGMT_OP_USER_CONFIRM_REPLY` (yes) or `MGMT_OP_USER_CONFIRM_NEG_REPLY` (no). A "no" ends the
    pairing with `MGMT_STATUS_AUTH_FAILED` and stores no key.
- **Hook for the Settings UI:** "Bluetooth & devices" in Settings registers as the BlueZ agent (`org.bluez.Agent1`,
  `RequestConfirmation`/`RequestAuthorization` on D-Bus, which bluetoothd turns into the mgmt replies above) and shows
  the six-digit code with Pair/Cancel buttons, read aloud like every prompt ([ui-design.md](../desktop/ui-design.md)).
  Until then, `bluetooth_guest_test` is the agent.
- Bonds (link keys, LTKs) are stored by bluetoothd in `/var/lib/bluetooth`; `MGMT_OP_UNPAIR_DEVICE` removes them
  from the kernel and disconnects.

## Locking (KLOCK-1)
Nothing in the Bluetooth stack depends on the kernel lock for its own correctness.
- **The Linux lock.** All Linux code runs under one sleeping lock in `kernel_bridge.c`
  (`linux_compatibility_lock_acquire`), not under the kernel lock
  ([linux-driver-compatibility.md](linux-driver-compatibility.md#threads-and-the-linux-lock)):
  - shim threads (kthreads, workqueue workers, `linux-events`, `irq` threads) hold it from start to end, and
    drop it only while they block or yield (`task_block`, `task_yield`), then take it again and refresh `current`;
  - other threads (system calls, the network thread) take it in `linux_compatibility_call_enter` unless they hold it
    already, and drop it in `call_leave` at the outermost nesting level.
  - So the `CONFIG_SMP=n` assumptions (spinlocks that compile to nothing, one `current`) stay true on every CPU count:
    the upstream locks of the stack (`hdev->lock`, the L2CAP channel and connection locks, the RFCOMM mutex, the
    SMP work items, the skb queue spinlocks of `hci_vhci`) are shim mutexes or no-op spinlocks inside it.
  - Interrupt handlers never take it: the bridge's interrupt routine only wakes the line's `irq` thread. A future
    `btusb` URB completion runs on such a thread too, never in interrupt context.
- **Lock order:** address-space locks, the network lock, the kernel lock (dropped whenever its holder sleeps), the
  Linux lock, then driver spinlocks and the wait-queue lock. The Linux lock is like the old big kernel lock: its holder
  gives it up wherever Linux code may sleep, so it never waits for a lock taken before it while holding it.
  - The network thread holds the network lock when it transmits into a Linux netdev (Wi-Fi). The bridge calls that
    take the network lock (netdev register and unregister, ifindex allocation, administrative state) drop the Linux
    lock around the call (`linux_lock_drop` in `kernel_bridge.c`) and refresh `current` afterwards.
  - `copy_from_user`/`copy_to_user` inside Linux code (ioctl arguments, socket data) may fault and take the
    address-space lock, which comes before the Linux lock: `user_copy_unlocked` (`system_call/user_access.c`) drops
    the Linux lock around the copy unless the caller is atomic. Linux code never copies user memory under a spinlock
    or an RCU read lock, so nothing it protects is left half-changed meanwhile.
- **Files without the kernel lock** (`file_operations_t.lock_free`: read, write, readv, writev, poll, epoll, send,
  recv and their `mmsg` forms, close):
  - `AF_BLUETOOTH` and `AF_ALG` sockets (`driver_socket.c`, family `network_stack = 0`): the Linux lock guards the
    Linux side; the OcarinaOs side is the file's private data, owned by the file. A blocking `recv` sleeps in Linux's
    `sk_wait_event` and so drops the Linux lock.
  - `/dev/vhci`: the driver only queues frames to the HCI core's workqueue.
- **Still under the kernel lock**, all outside the Bluetooth code:
  - `/dev/uhid` (its node is `kernel_locked`): its input reports reach native evdev from the writer's thread, and
    evdev relies on the kernel lock until KLOCK-1 stage 7. HIDP's input reports come from the HIDP session kthread, which holds the kernel lock like
    every kernel thread between sleeps.
  - Creating and removing `/dev/input/eventN` and misc device nodes (the VFS, KLOCK-1 stage 6).
  - `socket`, `bind`, `connect`, `listen`, `accept`, `setsockopt`, `getsockopt`, `shutdown`, `getsockname` and
    `ioctl`: the system-call dispatcher takes the kernel lock for them on every family (AF_INET too).
- Per structure:
  - `driver_socket_t`: immutable after creation, freed on the last file reference.
  - `poll_forward` (two queues per socket): changed only by the poller under the Linux lock; the kernel wait queue it
    wakes has its own spinlock.
  - `algorithm_sock`: `lock_sock`.
  - The bit-wait hash table (`runtime/synchronization.c`, 32 queues): each queue's own lock.
  - Shim device children lists (`device/device.c`) and the misc minors (`device/misc_device.c`): the Linux lock.
- The step-30 race check runs two threads on two L2CAP channels at once on two CPUs (`OCARINA-BT-RACE-OK`).

## Tests
`make test` step 37 (`tools/test/bluetooth/bluetooth_test.sh`) boots the Linux-compat image with an ext4 disk holding
BusyBox and BlueZ 5.72's `btvirt` from Ubuntu (fetched at test time into `~/.cache/ocarina-os/packages`, never
committed) and `bluetooth_guest_test` (built with the host gcc). `btvirt -l2` opens `/dev/vhci` twice, so the kernel sees two real
HCI controllers (hci0, hci1) whose radios are connected inside the emulator.

| Check | What it proves |
|-------|----------------|
| VHCI, CONTROLLERS, POWER | `hci_vhci`, HCI core init, mgmt index list, power on with SSP, bondable, connectable, discoverable |
| DISCOVERY | inquiry on hci0 finds hci1 (`MGMT_EV_DEVICE_FOUND`) |
| PAIR-REJECTED, PAIR | the user's "no" fails the pairing without a key; "yes" on both sides stores a link key |
| L2CAP, RFCOMM | data both ways at medium security; RFCOMM 64 KiB each way with checksums |
| RACE | two threads on two L2CAP channels at once (2 CPUs), 300 echoed packets each, every byte checked |
| RECONNECT, UNPAIR | the stored key asks for no new consent; after unpairing a secure connection needs consent again |
| HID-DEVICE, HID-KEY, HID-RELEASE | an HIDP keyboard becomes `/dev/input/eventN`; a report is a key press; disconnecting releases the key |
| HID-MOUSE | an HIDP mouse clicks and moves; disconnecting releases the held button |
| SCO-CONNECT, SCO-AUDIO | skippable: needs an emulator with SCO buffers (see "Audio") |
| BlueZ testers | SKIP: `l2cap-tester`, `rfcomm-tester`, `smp-tester` and `sco-tester` run their emulator over AF_UNIX `SOCK_SEQPACKET` socketpairs, which OcarinaOs does not have yet (backlog UNIX-SEQPACKET) |

### What needs a real adapter (H34)
QEMU 11.1 has no Bluetooth USB device (`usb-bt-dongle` was removed in QEMU 6.0), so the USB transport cannot be
checked in QEMU. `btusb` with `btintel`, `btrtl`, `btbcm` and `btmtk` needs the shim's USB core (a `usb_driver` and URB
bridge onto the native xHCI stack), which does not exist yet; until it does, no USB adapter is driven. The real-adapter
steps for the Intel AX201 (`8087:0026`) are in [hardware-test-checklist.md](../hardware-test-checklist.md).
