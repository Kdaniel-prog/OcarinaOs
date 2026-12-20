#!/usr/bin/env bash
# OcarinaOs smoke tests: clean parallel build, then small batches of QEMU boots, each stopping as soon as its lines appear (docs/testing.md).
set -u
cd "$(dirname "$0")/../.."
source tools/test/boot_helpers.sh
source tools/gpu/qemu_gpu.sh   # virgl_checks, VENUS_DEVICE

WARNING_LIMIT=0          # ratchet: lower it whenever warnings are fixed, never raise it
FILESYSTEM_TIMEOUT_SECONDS=900   # step 12 also times a 1 GiB FAT read, 100000 ext4 creates and a 1 GiB ext4 write
BOOT_TIMEOUT_SECONDS=480 # upper bound only (a loaded host needs it); a healthy boot stops after its last expected line
LEAK_TIMEOUT_SECONDS=240 # the step-9 leak test runs 3 rounds of 200 iterations
ABI_TIMEOUT_SECONDS=420  # step 6 echoes 64 MiB through the host over TCG e1000 and times two 256 MiB loopback transfers
QMP_TIMEOUT_SECONDS=60   # a QMP session (link bounce) takes seconds; a stuck socket must not hang the run
FIRMWARE=/usr/share/ovmf/OVMF.fd
PROTECTED_CPU=qemu64,+smep,+smap,+umip,+rdrand,+rdseed,+ssse3,+sse4.1,+sse4.2,+popcnt   # catches kernel accesses to user memory outside the copy helpers; seeds from RDSEED; x86-64-v2 for the crc32 instruction
UEFI_CODE=/usr/share/OVMF/OVMF_CODE_4M.fd              # with a writable variables copy: EFI variables survive the reboot (step 18)
UEFI_VARIABLES_TEMPLATE=/usr/share/OVMF/OVMF_VARS_4M.fd
DISK_SETUP_TIMEOUT_SECONDS=900   # package downloads and disk builds; a hung one must not block the run
acquire_test_slot
work_directory=$(mktemp -d)
trap 'rm -rf "$work_directory"' EXIT
started_at=$SECONDS

# Each boot lists "expected line|test name" pairs; the boot ends once all expected lines are in its log.
bios_checks=(
    "[OcarinaOs] All subsystems ready.|kernel initialization"
    "OCARINA-WX-OK|kernel page tables: no lower half, no user bit, no writable+executable page"
    "OCARINA-RANDOM-KAT-OK|ChaCha20 (RFC 8439) and BLAKE2s (RFC 7693) known-answer tests"
    "Hello from Linux userspace!|Linux personality (ELF)"
    "Hello from Windows userspace!|Windows personality (PE)"
    "[fault] Windows process|faulting PE process killed alone (the boot goes on)"
    "Hello from macOS userspace!|macOS personality (Mach-O)"
    "OCARINA-NT-SECURITY-OK|NT: own handle table per process, kernel pointers rejected, unknown service fails"
    "OCARINA-MACH-SECURITY-OK|Mach: kernel pointers rejected, unknown BSD call and Mach trap fail"
    "OCARINA-FOREIGN-TEARDOWN-OK|NT and Mach exit frees image, stack and handle table"
    "[net] self-test malformed frames dropped (10 of 10)|IPv4/ARP input drops malformed frames"
    "[DHCP] self-test: unicast renewal at T1, renewed, lease expired, released|DHCP renewal, expiry and DHCPRELEASE (scripted server)"
    "[DHCPv6] self-test: leased with a name server, renewed at T1, released|DHCPv6 lease with option 23, renewal at T1 and Release (scripted server)"
    "[DHCP] eth0 (e1000): IP=10.0.2.15/24 gateway 10.0.2.2|e1000: DHCP lease"
    "[DHCP] eth0 (e1000): INIT-REBOOT, requesting 10.0.2.15|DHCP: link bounce (QMP set_link) re-requests the lease"
    "[DHCP] eth0 (e1000): confirmed, IP=10.0.2.15/24|DHCP: lease confirmed after INIT-REBOOT"
    "[splash] logo and progress bar drawn|boot splash drawn by userspace from /dev/fb0"
    "[init] splash exited with status 0|splash gets 100 % and end of file from init, then leaves the screen"
    "[init] started compositor|init (PID 1) starts the compositor service"
    "[wayland] output|compositor drives /dev/fb0"
    "[wayland] listening on wayland-0|compositor started"
    "[setup] page 1: Language|setup wizard: a toolkit window over the compositor shows its first page"
    "[setup] answers saved|setup wizard: leaving a page writes the answers to /etc (docs/desktop/setup-wizard.md)"
    "[setup] page 2: Text size and voice|setup wizard: Enter on page 1 goes to the next page"
)
uefi_checks=(
    "[VGPU] VirtIO-GPU ready.|VirtIO-GPU driver"
    "OCARINA-WX-OK|kernel page tables: W^X self-test (UEFI)"
    "OCARINA-IOREMAP-OK|ioremap: a 2 GiB write-combining BAR mapped and unmapped 100 times with 2 MiB pages, no page table leaked"
    "[wayland] listening on wayland-0|compositor started (UEFI)"
    "[DRM] /dev/dri/card0 and /dev/dri/renderD128 registered|DRM device nodes"
    "[drm-test] page flip event received|KMS: dumb buffer scanout + page flip"
    "[drm-test] KMS test passed, console restored|KMS: CRTC restored"
    "[drm-test] a second client cannot map or close the first one's buffer, PRIME shares it|DRM: handles and mmap offsets per open file, PRIME across files"
    "[drm-test] only the DRM master modesets, master moves after DROP_MASTER|DRM master: SETCRTC from a non-master is EACCES, SET_MASTER is EBUSY"
    "[drm-test] the master authenticates a GET_MAGIC token once, leases are refused|DRM: GET_MAGIC and AUTH_MAGIC as in Linux, leases EOPNOTSUPP"
    "[drm-test] 64 MiB buffer in scatter-gather runs mapped and written|DRM: 64 MiB buffer object backed by scatter-gather runs"
    "[drm-test] 10000 buffer objects in one file, released on close|DRM: 10000 buffer objects in one file"
    "[drm-test] 4 threads raced GEM create, map, PRIME and close on one file, contents intact|DRM without the kernel lock: 4 threads on 4 CPUs share one card0 file"
    "[wayland] KMS: DRM master acquired|compositor takes DRM master on virtio-gpu once, started after the DRM test has exited (ready=exit)"
)
hardware_checks=(
    "[OcarinaOs] All subsystems ready.|kernel initialization (q35)"
    "[ACPI] MADT: 4 CPUs|ACPI: MADT lists 4 CPUs"
    "OCARINA-NT-RACES-OK|NT: two wintest processes open, read and close one file 2000 times at once, without the kernel lock"
    "[APIC] IOAPIC routing active|IOAPIC replaces the 8259 PIC"
    "[TIMER] tickless: no periodic tick on idle CPUs|one-shot LAPIC timer, no periodic tick when idle"
    "[IDLE] states: C1 (ACPI HLT)|idle driver: ACPI C-states, HLT when there is no _CST"
    "[PCI] ECAM configuration access|PCIe ECAM configuration access (MCFG)"
    "[SMP] 4 CPUs online|SMP: all 4 CPUs started"
    "[xHCI] controller ready|xHCI host controller"
    "[USB] HID keyboard ready|USB HID keyboard"
    "[USB] HID mouse ready|USB HID mouse"
    "[AHCI] sector 0: OCARINA-TEST-DISK-sata|AHCI: SATA disk read"
    "[NVMe] sector 0: OCARINA-TEST-DISK-nvme|NVMe: disk read"
    "[virtio-blk] sector 0: OCARINA-TEST-DISK-virtio|virtio-blk: disk read"
    "[AHCI] discard verified|AHCI: TRIM (DATA SET MANAGEMENT) zeroes the discarded range"
    "[NVMe] discard verified|NVMe: Dataset Management deallocate zeroes the discarded range"
    "[virtio-blk] discard verified|virtio-blk: discard request zeroes the range"
    "[HDA] codec 0 vendor=|HD Audio: codec found"
    "[HDA] playback DMA running|HD Audio: playback DMA"
    "[HDA] capture DMA running|HD Audio: capture DMA"
    "(virtio-net): IP=10.0.2.15|virtio-net: DHCP lease"
    "(rtl8139): IP=10.0.2.15|RTL8139: DHCP lease"
    "(e1000e): IP=10.0.2.15|e1000e: DHCP lease"
    "every buffer within its device's DMA limit|DMA: with 6 GiB of RAM every driver buffer fits its device's DMA limit (AHCI S64A, HDA 64OK, xHCI AC64, RTL8139)"
    "[CPUFREQ] self-test: schedutil drops to 800 MHz idle, reaches 3200 MHz busy, keeps user and thermal limits|schedutil decisions on a fake driver"
    "[CPUFREQ] cppc_cpufreq: 4 CPUs, 800-3200 MHz, governor schedutil|cpufreq: ACPI _CPC (test SSDT, SystemIO DesiredPerformance)"
)
linux_compatibility_checks=(
    "[linux] driver compatibility layer (Linux 6.18 API)|shim started with built-in Linux drivers"
    "[linux] self-test: GEM lifetime, GPUVM ranges and execution locks|shim: private GEM and GPU virtual address management"
    "[linux] self-test: TTM moved buffers through cached, write-combined, uncached and DMA-coherent pools, evicted and swapped them|shim: Linux TTM with its page pools, VRAM eviction and shmem swap-out"
    "[linux] self-test: DRM range, buddy, DMA reservation and scheduler job|shim: DRM allocators, asynchronous DMA reservation and scheduler dispatch"
    "[linux] self-test: 64 workqueues ran their work on 64 worker threads|shim: 64 workqueues, each with its own worker thread"
    "[linux] self-test: free_irq during an interrupt storm waited for the sleeping handler|shim: free_irq waits for a sleeping threaded handler in an interrupt storm"
    "[linux] self-test: page pool, fragments and lazy vmemmap backing|shim: page pool recycling and destroy, fragment refcounts and lazily backed vmemmap"
    "[linux] self-test: i2c-algo-bit read a valid EDID over DDC from a simulated EEPROM|shim: I2C adapters, Linux i2c-algo-bit and DRM's DDC probe"
    "[linux] self-test: backlight class set and read a panel's brightness through /sys/class/backlight|shim: Linux backlight class and its sysfs attribute files"
    "[linux] self-test: vga_switcheroo bound two GPUs and an audio function to a simulated ATPX/_DSM handler|shim: Linux vga_switcheroo for hybrid graphics (handler, GPU and audio clients, DDC switch)"
    ": bound to driver virtio-pci|Linux virtio-pci probed the device"
    ": bound to driver virtio_rng|Linux virtio-rng probed the virtio device"
    "(1af4:1005) interrupt: INTx|Linux virtio-pci handler runs on the device interrupt (INTx, the device has no MSI-X here)"
    "registered, read 16 random bytes|random bytes read through the Linux driver"
)
linux_graphics_checks=(
    "[GPU] ocarina.drm=linux|ocarina.drm=linux: kernel/drm and the native virtio-gpu driver step aside"
    ": bound to driver virtio_gpu|Linux virtio_gpu probed the virtio-gpu device"
    "virtio-pci 0000:00:01.0: 3 MSI-X vectors|Linux virtio-pci: one MSI-X vector per queue plus config (pci_alloc_irq_vectors)"
    "[drm] Initialized virtio_gpu|Linux DRM core registered /dev/dri/card0"
    "[drm-test] driver virtio_gpu|drm_test opens card0 of Linux's DRM"
    "[drm-test] page flip event received|Linux DRM KMS: dumb buffer scanout + page flip"
    "[drm-test] cursor queue passed|Linux virtio_gpu: legacy cursor ioctls upload, move and hide the cursor"
    "[drm-test] cursor plane passed|Linux virtio_gpu: the cursor plane appears with the hotspot cap and follows atomic commits"
    "[drm-test] KMS test passed, console restored|Linux DRM KMS: CRTC restored"
    "[drm-test] 4 threads raced GEM create, map, PRIME and close on one file, contents intact|Linux DRM: 4 threads share one card0 file under the Linux lock"
)
linux_bochs_checks=(
    ": bound to driver bochs-drm|Linux bochs probed QEMU's standard VGA (a second Linux DRM driver: GEM VRAM helpers)"
    "[drm] Initialized bochs-drm|Linux DRM core registered bochs as /dev/dri/card0"
    "[drm-test] driver bochs-drm|drm_test opens card0 of Linux's bochs driver"
    "[drm-test] page flip event received|Linux bochs KMS: dumb buffer in VRAM scanned out, page flip"
    "[drm-test] KMS test passed, console restored|Linux bochs KMS: CRTC restored"
)
# Two GPUs as on a hybrid laptop: virtio-gpu renders, cirrus-vga displays (docs/drivers/linux-driver-compatibility.md, "PRIME render offload").
linux_prime_checks=(
    ": bound to driver cirrus-qemu|Linux cirrus-qemu probed QEMU's Cirrus VGA (GEM shmem helpers)"
    "[drm] Initialized cirrus-qemu|Linux DRM core registered cirrus-qemu next to virtio_gpu (two cards)"
    "[drm-test] PRIME offload: cirrus-qemu scanned out a buffer virtio_gpu rendered|PRIME render offload: a virtio_gpu dma-buf imported and scanned out by cirrus-qemu, its pages shared"
)
wifi_checks=(
    "[linux] genetlink: family nl80211 registered|cfg80211 registers nl80211"
    "[linux] genetlink: family MAC80211_HWSIM registered|mac80211_hwsim registers its netlink family"
    "[linux] ieee80211 phy0: Selected rate control algorithm 'minstrel_ht'|mac80211: radio phy0 with minstrel_ht"
    "[linux] ieee80211 phy1: Selected rate control algorithm 'minstrel_ht'|mac80211: radio phy1 with minstrel_ht"
    "[linux] net wlan0: registered|station interface wlan0"
    "[linux] net wlan1: registered|station interface wlan1"
    "(linux) MAC=02:00:00:00:01:00|wlan1 is an interface of the OcarinaOs network stack"
    "OCARINA-WIFI-LINK-UP-OK|busybox ip link set wlan0 up opens the netdev (dev_open)"
    "Interface wlan0|iw dev lists wlan0 over nl80211 (generic netlink)"
    "Interface wlan1|iw dev lists wlan1 over nl80211 (generic netlink)"
    "[linux] pci: driver rtw88_8822ce registered|rtw88 (RTL8822CE) is linked and registers its PCI driver"
    "[linux] pci: driver rtw89_8852ae registered|rtw89 (RTL8852AE) is linked and registers its PCI driver"
    "[linux] pci: driver iwlwifi registered|iwlwifi (Intel Wi-Fi) is linked and registers its PCI driver"
    "[linux] pci: driver mt7921e registered|mt76 (MT7921E) is linked and registers its PCI driver"
    "country DE: DFS-ETSI|iw reg set DE works: cfg80211 loaded regulatory.db through request_firmware"
    "wlan0: AP-ENABLED|hostapd starts a WPA2-PSK access point on wlan0"
    "[PTK=CCMP GTK=CCMP]|wpa_supplicant on wlan1: WPA2-PSK 4-way handshake with CCMP"
    "[DHCP] wlan1 (linux): IP=192.168.77.|the kernel DHCP client on wlan1 leases from udhcpd over the encrypted link (AF_PACKET reply)"
    "OCARINA-WIFI-wpa2-PING-OK|ping and ARP across the WPA2 link"
    "[PTK=GCMP GTK=GCMP]|wpa_supplicant on wlan1: WPA3-SAE (PMF) with GCMP"
    "OCARINA-WIFI-wpa3-PING-OK|ping and ARP across the WPA3 link"
)
abi_checks=(
    "OCARINA-ABI-THREADS-OK|Linux ABI: threads, futex, TLS"
    "OCARINA-ABI-PROCESS-OK|Linux ABI: fork, execve, wait4"
    "OCARINA-ABI-SIGNALS-OK|Linux ABI: signals"
    "OCARINA-ABI-SIGNALS2-OK|Linux ABI: saturated sleep, blocked SIGCHLD, sigqueue values, force_sig, restart marker"
    "OCARINA-ABI-EVENTS-OK|Linux ABI: poll, epoll, eventfd, timerfd, SCM_RIGHTS"
    "OCARINA-ABI-SIGNALFD-OK|Linux ABI: signalfd read, poll, epoll, blocking read, mask update"
    "OCARINA-ABI-MEMORY-OK|Linux ABI: mmap, mprotect, memfd, brk"
    "OCARINA-ABI-MEMFD-SEALS-OK|Linux ABI: memfd seals (write, shrink, grow, exec, seal) and what they refuse"
    "OCARINA-ABI-COW-OK|Linux ABI: copy-on-write fork, private file mappings"
    "OCARINA-ABI-TIME-OK|Linux ABI: clock_gettime, nanosleep"
    "OCARINA-ABI-LOCKS-OK|Linux ABI: flock, POSIX and OFD locks"
    "OCARINA-ABI-DURABILITY-OK|Linux ABI: fsync, msync of shared file mappings, unlink and rename while open"
    "OCARINA-ABI-DESCRIPTORS-OK|Linux ABI: close during a blocking read, pread/pwrite, close_range, atomic pipe writes"
    "OCARINA-ABI-EPOLL-OK|Linux ABI: epoll loops, edge-triggered wake-ups, epoll set outliving its creator"
    "OCARINA-ABI-PATHS-OK|Linux ABI: dot names, symlinks and .., rename rules, removed open directory"
    "OCARINA-ABI-EXTEND-ZEROS-OK|Linux ABI: growing a file by ftruncate or pwrite past the end reads zeros (ext4, FAT32, ramfs)"
    "OCARINA-ABI-FD-LIMIT-OK|Linux ABI: RLIMIT_NOFILE, 100,000 eventfds in a growing descriptor table"
    "OCARINA-ABI-FUTEX-WAITV-OK|Linux ABI: futex_waitv errors, 64 threads waiting on 8 words each"
    "OCARINA-ABI-PI-FUTEX-OK|Linux ABI: PI futex lock, trylock, timeout and hand-off, requeue PI, PTHREAD_PRIO_INHERIT and robust owner death"
    "OCARINA-ABI-NTSYNC-OK|Linux ABI: /dev/ntsync semaphores, mutexes, events, WAIT_ANY/WAIT_ALL and alerts (Linux selftest cases)"
    "OCARINA-ABI-INOTIFY-OK|Linux ABI: inotify on ramfs, ext4 and FAT: directory and file events, rename cookies, ONESHOT, MASK_ADD, MASK_CREATE, FIONREAD, queue overflow"
    "OCARINA-ABI-CGROUP-INOTIFY-OK|Linux ABI: inotify IN_MODIFY on cgroup.events when it changes, DELETE_SELF when the cgroup is removed"
    "OCARINA-ABI-CGROUP-MEMORY-OK|Linux ABI: cgroup memory controller files and defaults, memory.current and memory.stat for anonymous and mapped file pages, freed on exit"
    "OCARINA-ABI-CGROUP-MEMORY-MAXIMUM-OK|Linux ABI: memory.max kills the member that cannot be reclaimed (events max, oom, oom_kill, inotify on memory.events) and reclaims mapped file pages without a kill"
    "OCARINA-ABI-CGROUP-MEMORY-HIGH-OK|Linux ABI: memory.high throttles unreclaimable pages and counts high without a kill"
    "OCARINA-ABI-CGROUP-MEMORY-PROTECTION-OK|Linux ABI: memory.min and memory.low keep a cgroup's pages while its sibling is reclaimed under the parent's memory.max"
    "OCARINA-ABI-CGROUP-MEMORY-OOM-GROUP-OK|Linux ABI: memory.oom.group kills every process of the group"
    "OCARINA-ABI-CGROUP-MEMORY-REMOVE-OK|Linux ABI: the memory test cgroups are removed and the controller switched off"
    "OCARINA-ABI-CGROUP-CPUSET-OK|Linux ABI: cgroup cpuset files, defaults and errors (cpuset.cpus, cpuset.mems, the effective values, cpuset.cpus.partition)"
    "OCARINA-ABI-CGROUP-CPUSET-PLACEMENT-OK|Linux ABI: a cgroup member runs only on cpuset.cpus.effective, sched_setaffinity cannot leave it, a running thread follows a new cpuset.cpus"
    "OCARINA-ABI-CGROUP-CPUSET-PARTITION-OK|Linux ABI: a cpuset partition root takes its CPU from the root cgroup and gives it back, refusals of invalid partitions"
    "OCARINA-ABI-CGROUP-CPUSET-REMOVE-OK|Linux ABI: the cpuset test cgroup is removed and the controller switched off"
    "OCARINA-ABI-CGROUP-OK|Linux ABI: cgroup v2 at /sys/fs/cgroup: hierarchy, cpu.weight/cpu.max throttling, pids.max, cgroup.kill, CLONE_INTO_CGROUP"
    "OCARINA-ABI-FILESYSTEM-OK|Linux ABI: statfs and fstatfs on ext4, FAT32 and ramfs, sendfile, copy_file_range, fallocate, posix_fadvise"
    "OCARINA-ABI-IO-URING-OK|Linux ABI: io_uring rings, file/pipe/socket operations, poll, timeouts, CQ overflow"
    "OCARINA-ABI-IO-URING-LINKS-OK|io_uring: IO_LINK and IO_HARDLINK chains, -ECANCELED down the chain, short reads break a link"
    "OCARINA-ABI-IO-URING-DRAIN-OK|io_uring: IOSQE_IO_DRAIN waits for the requests before it"
    "OCARINA-ABI-IO-URING-LINK-TIMEOUT-OK|io_uring: link timeouts cancel a waiting request, finished and canceled requests cancel the timeout"
    "OCARINA-ABI-IO-URING-FIXED-FILES-OK|io_uring: registered files (register, update, unregister, IOSQE_FIXED_FILE), direct descriptors from accept"
    "OCARINA-ABI-IO-URING-FIXED-BUFFERS-OK|io_uring: registered buffers with pinned pages (READ_FIXED/WRITE_FIXED across pages, after munmap and after fork)"
    "OCARINA-ABI-IO-URING-PROVIDED-BUFFERS-OK|io_uring: PROVIDE_BUFFERS, REMOVE_BUFFERS, IOSQE_BUFFER_SELECT"
    "OCARINA-ABI-IO-URING-EVENTFD-OK|io_uring: REGISTER_EVENTFD, EVENTFD_ASYNC (worker completions only), UNREGISTER_EVENTFD"
    "OCARINA-ABI-IO-URING-MULTISHOT-OK|io_uring: multishot accept (connections overflowing a 4-entry CQ), poll and recv with CQE_F_MORE"
    "OCARINA-ABI-IO-URING-CANCEL-OK|io_uring: ASYNC_CANCEL by user_data, descriptor, opcode, ANY and ALL; closing a ring drops its requests"
    "OCARINA-ABI-IO-URING-FORK-OK|io_uring: a ring shared over fork, the child's exit leaves the parent's requests alone"
    "OCARINA-ABI-IO-URING-EXEC-OK|io_uring: exec closes the close-on-exec ring and cancels the process's requests"
    "OCARINA-ABI-IO-URING-LEAK-OK|io_uring: 100 rings closed with live requests, an eventfd, registered files and 512 KiB pinned buffers lose under 24 MiB"
    "OCARINA-ABI-IO-URING-REJECT-OK|io_uring: unknown and unsupported opcodes, SQE flags, setup flags and register opcodes give EINVAL, probe leaves them out"
    "OCARINA-NET-DHCP-OK|network: DHCP writes resolv.conf (name server, search domain) and the default route"
    "OCARINA-NET-IOCTL-OK|network: SIOCGIF* ioctls, if_nametoindex"
    "OCARINA-NET-ICMP-OK|network: raw-socket ping to 127.0.0.1 and the gateway"
    "OCARINA-NET-UDP-OK|network: UDP loopback, MSG_PEEK/TRUNC, sendmmsg/recvmmsg, ECONNREFUSED"
    "OCARINA-NET-DNS-OK|network: glibc getaddrinfo through a local DNS responder"
    "OCARINA-NET-TCP-OK|network: TCP loopback, 5% loss, half-close, refused connect, 64 MiB host echo"
    "OCARINA-NET-TCP-THROUGHPUT-OK|network: 256 MiB over loopback reaches 10 MiB/s with an auto-tuned buffer, 1% loss costs under 2x and needs at most 4 retransmission timeouts (RACK-TLP)"
    "OCARINA-NET-CLOCK-OK|network time: clock_settime, settimeofday, adjtimex frequency and PLL, clock_adjtime"
    "OCARINA-NET-NETLINK-OK|network: AF_NETLINK route dumps, RTM_NEW/DEL ADDR and ROUTE, RTM_NEWLINK, RTM_NEWADDR notifications"
    "OCARINA-NET-IPV6-OK|network: IPv6 ping ::1 and the slirp router, UDP/TCP over ::1, dual stack and IPV6_V6ONLY, SLAAC fec0::/64 in getifaddrs, rtnetlink IPv6 addresses and routes"
    "OCARINA-NET-MAC-OK|network: SIOCSIFHWADDR to a random locally administered MAC, IFLA_PERM_ADDRESS, ping through the new MAC, RTM_NEWLINK IFLA_ADDRESS restore"
    "OCARINA-ABI-FIREWALL-OK|packet filter: default policies, a new inbound connection denied while an established one passes, the no-network tag gives EACCES"
    "OCARINA-BUSYBOX-PING-OK|network: busybox ping 10.0.2.2"
    "OCARINA-BUSYBOX-IP-ROUTE-OK|network: busybox ip route add and del over rtnetlink"
    "OCARINA-DEVICE-POWER-CYCLE-OK|driver model: device suspend/resume cycle, then a sector read and a ping"
    "OCARINA-ABI-USER-MEMORY-OK|Linux ABI: bad user pointers return EFAULT"
    "OCARINA-ABI-HARDENING-OK|Linux ABI: hostile registers, TLS, clone flags, mmap at 0, bad ELF entry"
    "OCARINA-ABI-RANDOM-OK|Linux ABI: /dev/urandom chi-square, getrandom, AT_RANDOM differs after exec"
    "OCARINA-ABI-ASLR-OK|Linux ABI: five bases differ per exec, ADDR_NO_RANDOMIZE fixes them"
    "OCARINA-ABI-EXIT-OK|Linux ABI: bad clear_child_tid at exit, robust mutex owner death"
    "OCARINA-ABI-IOVEC-OK|Linux ABI: iovec, msghdr and cmsg read once, IOV_MAX and cmsg_len limits"
    "OCARINA-ABI-MAPPING-OK|Linux ABI: MADV_DONTNEED across regions, split /dev/fb0 mappings, mremap moves pages, mmap hint wrap, protected kernel writes, VM_MAYWRITE"
    "OCARINA-ABI-STACK-OK|Linux ABI: stack grows to RLIMIT_STACK, overflow SIGSEGV on the alternate stack, guard gap, RLIMIT_AS and RLIMIT_DATA"
    "OCARINA-ABI-MADVISE-OK|Linux ABI: malloc_trim lowers VmRSS, MADV_FREE keeps data without pressure, mlock in VmLck, RLIMIT_MEMLOCK"
    "OCARINA-ABI-ADDRESS-SPACE-OK|address space: a 1 TiB reservation adds under 1 ms to fork + exit, mmap among 10000 regions stays O(log n)"
    "OCARINA-ABI-SYSFS-OK|Linux ABI: device numbers, /sys tree, NETLINK_KOBJECT_UEVENT"
    "OCARINA-ABI-WINE-OK|Linux ABI: GS base, AF_UNIX socket files, SCM_RIGHTS message boundary, CLONE_CLEAR_SIGHAND"
    "[RANDOM] generator seeded with 256 bits of entropy|random generator seeded from RDSEED"
    "[CPU] SMEP SMAP UMIP on|CPU: SMEP, SMAP and UMIP enabled"
    "OCARINA-EXT4-SYMLINK-OK|ext4: read through a symlink"
    "OCARINA-FAT32-READ-OK|FAT32: read a long-name file"
    "OCARINA-FAT-WRITE-OK|FAT32: write and read back"
    "OCARINA-BUSYBOX-OK|busybox sh runs"
    "OCARINA-DMESG-OK|busybox dmesg (syslog(2)) shows the timestamped boot log"
    "OCARINA-KMSG-READ-OK|/dev/kmsg returns the first record in the Linux format"
    "OCARINA-KMSG-WRITE-OK|a /dev/kmsg write lands in the kernel log with the user facility"
    "OCARINA-ABI-INIT-OK|init: orphans reparented to PID 1 and to a subreaper, PID 1 survives SIGKILL, /tmp 1777, reboot magic"
    "[init] restarted compositor|init restarts a killed compositor within 2 s"
    "OCARINA-ABI-CREDENTIALS-OK|credentials: setuid(1000) cannot regain root or signal root, saved IDs, KEEPCAPS, capget/capset, no_new_privs, bounding set, set-user-ID exec and AT_SECURE"
    "OCARINA-ABI-ACCOUNTING-OK|accounting: getrusage and times split user and system time, wait4 rusage and RUSAGE_CHILDREN, minor faults, peak RSS, context switches"
    "OCARINA-ABI-PROC-OK|/proc/<pid>: stat, statm, status, cmdline, environ, comm, limits, maps, fd, task, exe and cwd links, zombies, ptrace access checks for another user, /proc/stat and /proc/uptime, busybox ps and top"
    "OCARINA-ABI-PTY-OK|pseudoterminals: /dev/ptmx and /dev/pts, locking, termios line discipline (erase, kill, word erase, EOF, echo, ONLCR), VMIN/VTIME, window size, hang-up in both directions"
    "OCARINA-ABI-TTY-SESSION-OK|controlling terminals: setsid, open and TIOCSCTTY, TIOCNOTTY, /dev/tty, tcgetpgrp/tcsetpgrp, TIOCGSID, /proc tty_nr and tpgid"
    "OCARINA-ABI-TTY-SIGNALS-OK|terminal signals: ^C ^Z ^\\, SIGWINCH, SIGTTIN restart and EIO, SIGTTOU with TOSTOP, SIGHUP and SIGCONT at master close and session leader exit"
    "OCARINA-ABI-TTY-SHELL-OK|busybox sh on a pty: ^C status 130, ^Z, jobs, bg, fg, kill of a background job"
    "OCARINA-ABI-NAMESPACES-OK|namespaces: /proc/<pid>/ns links and nsfs files, UTS and IPC through unshare, clone and setns, sethostname and setdomainname, privilege and ptrace-access checks"
    "OCARINA-ABI-JOBCONTROL-OK|job control: SIGSTOP and SIGTSTP stop every thread, WUNTRACED and WCONTINUED, SIGCHLD CLD_STOPPED and CLD_CONTINUED, SIGKILL of a stopped process, orphaned groups get SIGHUP and SIGCONT"
    "OCARINA-ABI-RLIMIT-OK|resource limits: per-user NPROC and SIGPENDING (EAGAIN, root exempt, execve after setuid), FSIZE (SIGXFSZ, EFBIG, short write), CPU (SIGXCPU then SIGKILL), NICE"
    "OCARINA-ABI-PERMISSIONS-OK|permissions: file modes on ramfs and ext4, sticky /tmp, chmod/chown rules, access with real IDs, device node groups, read-only mappings, SO_PEERCRED and SCM_CREDENTIALS"
    "reboot: Power down|init: SIGTERM stops every process, syncs and powers off"
    "[POWER] powering off|init: SIGTERM runs the orderly power-off"
    "[DHCP] eth0 (e1000): released 10.0.2.15|power-off: DHCPRELEASE hands the lease back (RFC 2131 4.4.6)"
    "[ACPI] entering S5 (power off)|power-off: _PTS(5) and S5 through uACPI"
)
pressure_checks=(
    "OCARINA-RECLAIM-RESIDENT-OK|reclaim: reading a file twice the RAM through mmap keeps a program's 32 MiB resident (256 MiB guest)"
    "OCARINA-ABI-OOM-OK|out of memory: overcommit modes 0/1/2, the OOM killer ends a runaway allocator with SIGKILL, a PSI trigger fires"
    "OCARINA-SWAP-OK|swap: zram0 at boot, swapon of a mkswap partition, 384 MiB of data intact in a 256 MiB guest, swapoff brings pages back"
)
leak_checks=(
    "OCARINA-LEAK-TEST-OK|no leak after 200 rounds of fork/exec, threads, pipes, sockets, TCP and UDP on loopback, mmap, a 1 TiB reservation with mremap and DONTNEED, files, file locks, DRM buffers, threads racing on one DRM file"
)
scheduler_checks=(
    "[SMP] 4 CPUs online|SMP: 4 CPUs schedule threads"
    "[SCHED] self-test: interrupt flag kept per thread|no interrupt-flag leak across context switches"
    "OCARINA-SCHED-PARALLEL-OK|threads run on several CPUs at once (sched_getcpu)"
    "OCARINA-SCHED-SYSCALL-SCALING-OK|lock-free system calls: 4 threads make at least 2.5 times the gettid calls of one"
    "OCARINA-SCHED-VDSO-OK|vDSO: clock_gettime and getcpu in user mode agree with the system calls, monotonic on 4 CPUs"
    "OCARINA-SCHED-FUTEX-SCALING-OK|futex without the kernel lock: 4 threads make at least 2.5 times the futex wakes of one"
    "OCARINA-SCHED-FAULT-SCALING-OK|page faults without the kernel lock: 4 threads fault at least 2 times the pages per second of one"
    "OCARINA-SCHED-EVENTFD-SCALING-OK|eventfd without the kernel lock: 4 threads make at least 2.5 times the write and read pairs of one"
    "OCARINA-SCHED-PIPE-SCALING-OK|pipes without the kernel lock: 4 threads make at least 2.5 times the write and read pairs of one"
    "OCARINA-SCHED-EPOLL-SCALING-OK|epoll_wait without the kernel lock: 4 threads make at least 2.5 times the calls of one"
    "OCARINA-SCHED-UNIX-SCALING-OK|AF_UNIX without the kernel lock: 4 threads make at least 2.5 times the send and recv pairs of one"
    "OCARINA-SCHED-DUP-SCALING-OK|dup and close without the kernel lock: 4 threads make at least 1.5 times the pairs of one (Linux: 2)"
    "OCARINA-SCHED-SIGMASK-SCALING-OK|rt_sigprocmask without the kernel lock: 4 threads make at least 2.5 times the calls of one"
    "OCARINA-SCHED-CREATE-SCALING-OK|eventfd2 and close without the kernel lock: 4 threads make at least 1.5 times the pairs of one (one table lock, as for dup)"
    "OCARINA-SCHED-FILE-RACES-OK|lock-free files: pipe writes of at most PIPE_BUF stay whole, reads race close safely, epoll_wait wakes, AF_UNIX streams, hangups and SCM_RIGHTS work, concurrent dup never shares a descriptor"
    "OCARINA-SCHED-INET-RACES-OK|AF_INET under the network lock: 4 threads keep loopback TCP streams and UDP datagrams intact, a TCP hangup wakes a blocked receiver"
    "OCARINA-SCHED-SOCKET-RACES-OK|socket setup calls, fcntl and ioctl without the kernel lock: 3 threads connect to an AF_UNIX listener and to one that closes and reopens, each connection accepted once with its value; fcntl and ioctl close-on-exec flags stay per descriptor"
    "OCARINA-SCHED-VFS-RACES-OK|path calls and ramfs files under the VFS lock: 4 threads create, rename, link and remove files while the cwd flips, two readers of one descriptor get each record once"
    "OCARINA-SCHED-FILE-CALL-RACES-OK|file and filesystem calls without the kernel lock: 4 threads mkdir, rename, ftruncate, fchmod and rmdir while getdents64 lists and fchdir flips, two readers of one directory descriptor get each entry once, flock never overlaps, inotify watches race file changes, epoll_ctl races epoll_wait and close, timerfd_settime races itself"
    "OCARINA-SCHED-MEMORY-RACES-OK|memory calls under the address-space lock: 4 threads mmap, mprotect, mremap, madvise and munmap with their data intact while /proc/self/maps is read, F_SEAL_WRITE never next to a writable mapping"
    "OCARINA-SCHED-SIGNAL-RACES-OK|kill, tgkill, sigqueue and sigaction under the process lock: 4 threads send 8000 real-time signals that are all handled while SIGUSR2 flips between ignored and handled, children stopped, continued and killed from another thread are reaped, ignored SIGCHLD reaps at once"
    "OCARINA-SCHED-UTS-RACES-OK|uname and sethostname under the process lock: 3 threads never see a torn host name while one thread changes it in its own UTS namespace"
    "OCARINA-SCHED-CGROUP-RACES-OK|clone(CLONE_THREAD) and thread exit under the cgroup lock: 2 threads start and join 300 threads each while the process moves between two cgroups; the pids counts settle at 0 and both cgroups are removed"
    "OCARINA-SCHED-PI-RACES-OK|priority-inheritance futexes under the PI lock: 300 threads exit holding a robust PI mutex while 3 threads lock it; every owner death is seen once and the counter stays intact"
    "OCARINA-SCHED-PROCESS-RACES-OK|fork, vfork, execve, wait4 and the process calls without the kernel lock: 3 threads fork, exec and collect their own children while one reads and sets groups, limits, names and credentials; two threads waiting for any child reap each one once"
    "OCARINA-SCHED-EXEC-RACES-OK|execve without the kernel lock: children exec three times each with a second thread running while two threads read, write and list their /proc files"
    "OCARINA-SCHED-MOUNT-RACES-OK|mount, umount2, swapon and swapoff without the kernel lock: two threads mount and unmount an ext4 volume while two swap a partition on and off, each also trying the other's device; one claim per block device"
    "OCARINA-SCHED-TERMINAL-RACES-OK|pseudoterminals under their own lock: 2 threads write into one master while a reader takes every byte from the slave, sessions take the terminal, stop a background writer with SIGTTOU and hang up while the window size flips"
    "OCARINA-SCHED-IOURING-EXIT-RACES-OK|io_uring polls pending on a ring per thread are cancelled when all threads of the process exit at once"
    "OCARINA-SCHED-RECLAIM-RACES-OK|reclaim and file, swap and low-memory faults without the kernel lock: 4 threads fault anonymous, ext4 file and mlock'ed pages in a cgroup at memory.max 4 MiB while reclaim swaps them out, msync meanwhile; data intact, no OOM kill"
    "OCARINA-SCHED-AFFINITY-OK|sched_setaffinity / sched_getaffinity"
    "OCARINA-SCHED-NICE-OK|EEVDF nice weights share one CPU"
    "OCARINA-SCHED-SLEEP-OK|nanosleep(1 ms): no early wake, median under 2 ms"
    "OCARINA-SCHED-REALTIME-OK|CLOCK_REALTIME from the CMOS clock"
    "OCARINA-SCHED-TEARDOWN-OK|fork/exec/exit storm of multithreaded children on 4 CPUs, two execs at once, no leak"
    "OCARINA-SCHED-SHOOTDOWN-OK|mprotect TLB shootdown storm while threads wake each other"
    "OCARINA-SCHED-FUTEX-OK|4 threads on one FUTEX_WAKE_OP word, op encoding, CMP_REQUEUE counts"
    "[CPUFREQ] acpi-cpufreq: 4 CPUs, 800-3200 MHz, governor schedutil|cpufreq: ACPI _PSS and _PCT (test SSDT)"
    "[THERMAL] fan FAN0 off|thermal: the fan starts above _AC0, the zone notifies 0x80 once cooled, the fan stops"
    "OCARINA-SCHED-CPUFREQ-OK|cpufreq sysfs: schedutil reaches 3.2 GHz under load and 800 MHz idle, scaling_max_freq, powersave"
    "OCARINA-SCHED-THERMAL-OK|/sys/class/thermal: trip points, fan state, passive cooling limits CPU 1 through cpufreq"
)
abi_skippable_checks=(
    "OCARINA-ABI-CGROUP-GROUP-FAIRNESS-|Linux ABI: cgroup cpu groups share one CPU by group, not by thread (one spinner against eight; needs a single CPU)"
    "OCARINA-ABI-CGROUP-IO-THROTTLE-|Linux ABI: cgroup io.max riops=2 spaces disk reads by sleeping; rbps measured as sector-read throughput without a limit, with one and after removing it"
    "OCARINA-ABI-CGROUP-IO-WEIGHT-|Linux ABI: cgroup io.weight 100:300 splits sector-read throughput 1:3, equal weights split it 1:1 before and after"
)
thermal_shutdown_checks=(
    "critical temperature 110.0 C reached (trip 105.0 C), powering off|thermal: a zone above _CRT powers off in order"
    "[ACPI] entering S5 (power off)|thermal: S5 after the critical trip"
)
drm_stress_checks=(
    "OCARINA-DRM-STRESS-OK|DRM: 4 threads on 4 CPUs race GEM_CLOSE, mmap and buffer churn on one file"
    "OCARINA-DRM-FRAGMENTED-OK|DRM: a 512 MiB texture allocates, maps and keeps its contents on fragmented memory"
)
interrupt_checks=(
    "(1b36:0010) interrupt: MSI-X|NVMe: MSI-X"
    "(8086:2922) interrupt: MSI|AHCI: MSI"
    "(1af4:1001) interrupt: MSI-X|virtio-blk: MSI-X"
    "(1af4:1000) interrupt: MSI-X|virtio-net: MSI-X"
    "(8086:10d3) interrupt: MSI-X|e1000e: MSI-X"
    "(10ec:8139) interrupt: INTx|RTL8139: INTx (no MSI capability)"
    "(1b36:000d) interrupt: MSI-X|xHCI: MSI-X"
    "(8086:2668) interrupt: MSI|HD Audio: MSI"
    "[USB] HID report parser self-test: joystick mapped like Linux|HID report parser maps a joystick like Linux"
    "[USB-storage] sector 0: OCARINA-TEST-DISK-usb|USB mass storage: read through the block layer"
    "bytes, QEMU QEMU HARDDISK, removable|USB mass storage: INQUIRY names the model and sets the removable bit"
    "[USB-storage] sector 1 write verified|USB mass storage: write through the block layer"
    "USB HID 0627:0001 abs 0=0..32767, 1=0..32767|usb-tablet: own evdev node with EV_ABS ranges"
    "[ALSA] card 0: HDA Intel, playback, capture|ALSA: HDA card with playback and capture"
    "[alsa-test] control:|ALSA control: elements, volume write/read, dB TLV"
    "[alsa-test] playback:|ALSA PCM: WRITEI + DRAIN on period interrupts"
    "[alsa-test] timer:|ALSA timer: system timer tick read after poll"
    "[alsa-test] all checks passed|ALSA raw-ioctl test (HDA)"
    "[USB-storage] sdb removed|USB hot-unplug: block device unregistered"
    "[evdev] /dev/input/event3 removed|USB hot-unplug: evdev node removed (event2 is the ACPI power button)"
    "[uevent-test] received remove@/devices/pci0000:00/|USB hot-unplug: remove uevent over NETLINK_KOBJECT_UEVENT"
)
virtio_sound_checks=(
    "(1af4:1059) interrupt: MSI-X|virtio-snd: MSI-X"
    "[ALSA] card 0: VirtIO SoundCard, playback, capture|ALSA: virtio-snd card"
    "[alsa-test] all checks passed|ALSA raw-ioctl test (virtio-snd)"
)
filesystem_checks=(
    "[part] nvme0n1: primary GPT damaged, using the backup header|GPT: backup header used when the primary one is damaged"
    "OCARINA-PARTITIONS-OK|GPT and MBR partitions (with logical ones) mounted, /dev block nodes"
    "OCARINA-MBR-LOGICAL-OK|read a file on an MBR logical partition"
    "OCARINA-JOURNAL-REPLAY-OK|ext4: journal replayed at mount"
    "OCARINA-EXT4-WRITE-OK|ext4: write, append, truncate, mkdir, rename, unlink, htree directory"
    "OCARINA-EXT4-ERRORS-READ-ONLY-OK|ext4: a volume with the error flag is read-only"
    "OCARINA-EXFAT-WRITE-OK|exFAT: write, case-insensitive rename, unlink"
    "OCARINA-EXFAT-MMAP-READ-OK|exFAT: read() into a not-yet-faulted mapping on the same volume completes"
    "OCARINA-NTFS-READ-OK|NTFS: resident file"
    "OCARINA-NTFS-DIRECTORY-OK|NTFS: index listing, read-only"
    "OCARINA-NTFS-LARGE-FILE-OK|NTFS: non-resident file"
    "OCARINA-FAT-RENAME-UNLINK-OK|FAT: rename over an existing file, unlink while open"
    "OCARINA-FAT-UNICODE-NAME-OK|FAT: a UTF-8 long name (Café.txt) round-trips as UTF-16"
    "OCARINA-FAT-LARGE-READ-OK|FAT32: reading a 1 GiB file stays linear in time"
    "OCARINA-EXT4-MANY-FILES-OK|ext4: creating 100000 files in one directory stays fast (htree)"
    "OCARINA-EXT4-LARGE-WRITE-OK|ext4: a 1 GiB write takes at most a few dozen journal commits"
    "[FAT] vdb1: FAT too small for the cluster count, rejected|FAT: a FAT too small for the volume is rejected"
    "[ext2] vdb3: using the backup superblock, mounted read-only|ext4: bad primary superblock, backup used read-only"
    "OCARINA-CORRUPTED-VOLUMES-OK|corrupted FAT and ext4 volumes: EIO and read-only, no hang"
    "[ext2] nvme0n1p5: bad extent tree root, read-only|ext4: a crafted extent root on the orphan list is caught at mount"
    "OCARINA-EXT4-FILL-OK|ext4: a fresh lazy mkfs.ext4 volume fills to 95 %, then a 120-group delete runs in batches"
    "OCARINA-EXT4-FILE-SIZE-OK|ext4: EFBIG past the maximum file size, sparse file across the volume deleted"
    "OCARINA-4KN-OK|ext4 on a 4096-byte-sector NVMe namespace (4Kn)"
    "sector size 65536 not supported, rejected|block layer: a device with 65536-byte sectors is rejected"
)
panic_checks=(
    "sysrq: Trigger a crash|/proc/sysrq-trigger accepts 'c'"
    "[PANIC] Kernel panic - not syncing: Fatal exception #PF Page Fault: kernel NULL pointer dereference|kernel NULL dereference panics"
    "CPU: |panic names the CPU, process and thread"
    "RIP: 0008:|panic prints the trap frame"
    "CR0: |panic prints the control registers"
    "Call trace:|panic prints a call trace"
    "] sysrq_trigger_write+0x|call trace resolves function names (embedded symbol table)"
    "---[ end Kernel panic|panic report complete"
)
wayland_checks=(
    "[wayland-test] window shown, frame callback received, keyboard focus and xkb keymap received|upstream libwayland client: xdg-shell window, frame callback, keyboard focus, xkb keymap"
    "[wayland-test] frame reports done|Wayland test client asked for the compositor's frame count once a second"
    "[init] wayland-test exited with status 0|Wayland test client exits cleanly"
)
wayland_kms_checks=(
    "[wayland] KMS: /dev/dri/card0 (virtio_gpu) drives the screen: Virtual-1 connected|KMS: the card is chosen by its connected connector and logged"
    " on /dev/dri/card0 (KMS)|compositor output on virtio-gpu through KMS (a dumb buffer drawn in place, page flips for motion)"
    "[wayland] KMS: atomic commits, hardware cursor plane|KMS: atomic commits and the virtio-gpu cursor plane"
    "[wayland] KMS: DRM master acquired|KMS: the compositor holds DRM master"
    "[wayland] listening on wayland-0|compositor started on KMS"
    "${wayland_checks[@]}"
)
IDLE_SECONDS=3            # after start-up has settled (one second without a frame), this long must pass without a single frame
SCREEN_COLOR_MINIMUM=64   # distinct colours of a drawn desktop; a flat or blank screen has a handful
machine_check_checks=(
    "[MCE] 10 banks, machine-check exception on|machine-check banks and CR4.MCE enabled at boot"
    "[PANIC] Kernel panic - not syncing: Fatal exception #MC Machine Check|an injected uncorrected error ends in the panic path"
    "MCG_STATUS: 0000000000000005|the panic report shows MCG_STATUS"
    "[MCE] bank 1: status bd00000000000000 address 0000000000001000|the panic report shows the failing bank"
)
safe_mode_checks=(
    "[BOOT] command line: nosmp nomodeset noshim|safe entry passes its command line"
    "[SMP] disabled by command line|nosmp: application processors stay halted"
    "[GPU] nomodeset|nomodeset: no GPU driver, firmware framebuffer"
    "[linux] driver compatibility layer disabled by command line|noshim: Linux driver layer off"
    "[wayland] listening on wayland-0|the compositor runs on the firmware framebuffer"
)
SAFE_MODE_ENTRY=2   # second entry of distribution/boot/limine.conf
RECOVERY_ENTRY=3    # third entry
recovery_checks=(
    "[OcarinaOs] Starting /boot/sh|recovery entry starts the busybox shell on the console"
    "OcarinaOs version 0.5|a command typed on the PS/2 keyboard runs in the recovery shell"
)

# recovery_keystrokes <text>: one QMP send-key command per character (letters, digits, space, slash, newline).
recovery_keystrokes() {
    local text="$1" index character key
    for ((index = 0; index < ${#text}; index++)); do
        character="${text:index:1}"
        case "$character" in
            " ") key=spc ;;
            /) key=slash ;;
            $'\n') key=ret ;;
            *) key="$character" ;;
        esac
        echo "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [{\"type\": \"qcode\", \"data\": \"$key\"}]}}"
    done
}

PANIC_BACKGROUND_COLOR="43 0 0"   # PANIC_BACKGROUND_COLOR in kernel/core/panic/panic.c, as red green blue

# expect_panic_screen <PPM screendump> <test name>: the top-left pixel has the panic colour and text was drawn.
expect_panic_screen() {
    if python3 - "$1" "$PANIC_BACKGROUND_COLOR" <<'PYTHON'
import sys
data = open(sys.argv[1], "rb").read()
fields = data.split(maxsplit=4)
width, height, pixels = int(fields[1]), int(fields[2]), fields[4]
background = bytes(int(value) for value in sys.argv[2].split())
white = sum(1 for offset in range(0, width * height * 3, 3) if pixels[offset:offset + 3] == b"\xff\xff\xff")
sys.exit(0 if fields[0] == b"P6" and pixels[0:3] == background and white > 100 else 1)
PYTHON
    then report PASS "$2"; else report FAIL "$2"; fi
}

mesa_gl_checks=(
    "[VGPU] control queue completes through MSI-X|virtio-gpu: commands sleep until the MSI-X interrupt"
    ", host-visible memory|virtio-gpu: host-visible shared memory region found (hostmem)"
    "GL_RENDERER: virgl|OpenGL ES: Mesa picks its virgl driver through EGL surfaceless + libdrm discovery"
    "[gles-test] triangle rendered and read back correctly|OpenGL ES: triangle drawn on the host GPU, pixel read back"
)
mesa_venus_checks=(
    "[vulkan-test] device: Virtio-GPU Venus|Vulkan: Mesa Venus finds the virtio-gpu device"
    "[vulkan-test] triangle rendered and read back correctly|Vulkan: triangle drawn through Venus, pixel read back"
)
linux_mesa_gl_checks=(
    "[drm] features: +virgl|Linux virtio_gpu: host 3D (virgl) negotiated"
    "GL_RENDERER: virgl|OpenGL ES on Linux virtio_gpu: libdrm finds the card through /sys, Mesa picks virgl"
    "[gles-test] triangle rendered and read back correctly|OpenGL ES on Linux virtio_gpu: triangle drawn on the host GPU, pixel read back"
)
linux_mesa_venus_checks=(
    "+resource_blob +host_visible|Linux virtio_gpu: blob resources in the host-visible region"
    "[vulkan-test] device: Virtio-GPU Venus|Vulkan on Linux virtio_gpu: Mesa Venus finds the device"
    "[vulkan-test] triangle rendered and read back correctly|Vulkan on Linux virtio_gpu: triangle drawn through Venus, pixel read back"
)
stack_checks=(
    "[EXCEPTION] stack protector: kernel stack corrupted|stack protector: a corrupted canary is caught"
    "[EXCEPTION] kernel stack overflow|guard page: a kernel stack overflow is reported instead of a triple fault"
    "OCARINA-STACK-GUARD-OK|guard page: the overflow ran into the self-test thread's guard page"
)
# ocarina.self_test=faults: NVMe drops one command, USB storage sends one bad command block; both must recover and read on.
fault_checks=(
    "[NVMe] fault self-test: an I/O command is not announced to the controller|NVMe fault: one I/O command never reaches the controller"
    "[NVMe] command timed out, resetting the controller|NVMe: the lost command times out and the controller is reset"
    "[NVMe] controller reset done, queues rebuilt|NVMe: the reset controller gets its queues back"
    "[NVMe] sector 0: OCARINA-TEST-DISK-fault-nvme|NVMe: the command retried after the reset reads the disk"
    "[USB] fault self-test: sending a command block with a bad signature|USB storage fault: a bad command block stalls the device"
    "[USB] mass storage: Bulk-Only reset recovery done, retrying the command|USB storage: Bulk-Only reset recovery"
    "[USB-storage] sector 0: OCARINA-TEST-DISK-fault-usb|USB storage: the command retried after the reset reads the disk"
    "[ALSA] card 1: HDA Intel, playback|ALSA: the second HDA controller is card 1"
    "[alsa-test] card 1: mixer and playback|ALSA raw-ioctl test reaches card 1"
    "[alsa-test] all checks passed|ALSA raw-ioctl test on both HDA cards"
)
crash_checks=(
    "Kernel panic - not syncing: Fatal exception #PF Page Fault: kernel NULL pointer dereference|sysrq c panics the kernel; panic=-1 reboots it in the same QEMU"
    "OCARINA-PSTORE-ERASE-OK|pstore: unlinking the records erases their stored copies"
    "OCARINA-KEXEC-ERRNO-OK|kexec_load and reboot: Linux errno values for bad segments, flags and magic"
    "kexec_core: Starting new kernel|reboot(LINUX_REBOOT_CMD_KEXEC) stops the other CPU and enters the loaded image"
    "OCARINA-KEXEC-OK|kexec: the new image runs without firmware (it writes to the serial port)"
)
crash_bios_checks=("OCARINA-PSTORE-READ-OK dmesg-ramoops-|BIOS: the panic log survives the warm reboot in ramoops, read from /sys/fs/pstore" "${crash_checks[@]}")
crash_erst_checks=("OCARINA-PSTORE-READ-OK dmesg-erst-|BIOS with an acpi-erst device: the panic log survives the reboot as CPER records in the ERST, read from /sys/fs/pstore" "${crash_checks[@]}")
crash_uefi_checks=("OCARINA-PSTORE-READ-OK dmesg-efi_pstore-|UEFI: the panic log survives the reboot in EFI variables, read from /sys/fs/pstore" "${crash_checks[@]}")

# Step 20: a test SSDT adds a battery, AC, lid and C2; once a script printed them from /sys, QMP system_powerdown raises the
# ACPI fixed power button, nobody reads it, so the kernel powers off.
power_checks=(
    "[ACPI] events enabled, power button on /dev/input|ACPI: GPEs finalized, fixed power button is an evdev device"
    "[ACPI] AC adapter offline|AC adapter: _PSR read"
    "[ACPI] battery BAT0: 75%, Discharging|battery: _BIX and _BST read"
    "[ACPI] lid open|lid: _LID reported as SW_LID"
    "[IDLE] states: C1 (ACPI HLT), C2 (ACPI IOPORT 0x614)|idle driver: _CST from the SSDT, I/O C2 with ARAT"
    "OCARINA-POWER-SUPPLY BAT0 capacity=75 status=Discharging energy_now=36000000 AC online=0|/sys/class/power_supply in Linux units"
    "OCARINA-ACPI-DRIVERS battery=PNP0C0A:00 ac=ACPI0003:00|acpi bus: the battery and the AC adapter are bound to their drivers"
    "OCARINA-POWER-SUPPLY-UEVENT POWER_SUPPLY_NAME=BAT0 POWER_SUPPLY_TYPE=Battery POWER_SUPPLY_STATUS=Discharging POWER_SUPPLY_PRESENT=1 POWER_SUPPLY_TECHNOLOGY=Li-ion POWER_SUPPLY_CAPACITY=75|power_supply uevent: the variables UPower reads"
    "OCARINA-BACKLIGHT max=4 type=firmware before=2 after=3|backlight: _BCL levels, _BQC read and _BCM written through /sys/class/backlight/acpi_video0"
    "OCARINA-CPUIDLE state1=C2|/sys/devices/system/cpu/cpu0/cpuidle lists the C2 state"
    "OCARINA-DEVICE-POWER-AHCI-OK|device suspend/resume cycle on q35: the AHCI controller is reset and its port restarted, a sector read works after"
    "OCARINA-DEVICE-POWER-NVME-OK|device suspend/resume cycle: the NVMe controller shut down and its queues rebuilt, a sector read works after"
    "OCARINA-DEVICE-POWER-E1000E-OK|device suspend/resume cycle: the e1000e NIC reset and its rings programmed again, a ping works after"
    "OCARINA-DEVICE-POWER-RTL8139-OK|device suspend/resume cycle: the RTL8139 NIC restarted, a ping works after"
    "entered D3hot|device suspend/resume cycle: a PCI function with a driver resume enters D3hot (QEMU honours the power state)"
    "[ACPI] power button pressed|ACPI: QMP system_powerdown raises the power button event"
    "[device] shutdown hooks ran for|power-off: every bound driver with a shutdown hook is stopped before ACPI S5"
    "[POWER] no program reads the power button: shutting down|power button: kernel fallback when no program reads the key"
    "[ACPI] entering S5 (power off)|power button: SIGTERM, SIGKILL, sync, then ACPI S5"
)

expect_pattern() {        # expect_pattern <log> <extended regular expression> <test name>
    if grep -qE -- "$2" "$1" 2>/dev/null; then report PASS "$3"; else report FAIL "$3"; fi
}

# expect_idle_frames <log> <test name>: in the compositor's reports, one a second, start-up has settled at the first
# report after the shell's layer surfaces (taskbar, desktop) are mapped with no frame since the report before; the
# IDLE_SECONDS after it must show no frame. A window holding the taskbar clock's minute tick (it redraws just after
# second 0) is skipped for the next settled report.
expect_idle_frames() {
    local verdict
    verdict=$(grep -aoE '\[wayland\] (frames presented: [0-9]+ at second [0-9]+|layer surface (taskbar|desktop) mapped)' "$1" | awk -v idle="$IDLE_SECONDS" '
        /layer surface/ { mapped[$4] = 1; next }
        { reports++; count[reports] = $4; second[reports] = $7; shell[reports] = mapped["taskbar"] && mapped["desktop"] }
        END {
            for (report = 2; report + idle <= reports; report++) {
                if (!shell[report - 1] || count[report] != count[report - 1]) continue
                start = second[report]; end = second[report + idle]
                if (end < start || start <= 1) continue
                printf "%d frames in %d s from second %d\n", count[report + idle] - count[report], idle, start
                exit
            }
            print "start-up never settled (" reports " reports)"
        }')
    if [[ "$verdict" == "0 frames"* ]]; then report PASS "$2 ($verdict)"; else report FAIL "$2 ($verdict)"; fi
}

# expect_varied_screen <PPM screendump> <test name>: the screen shows a drawn desktop, not one flat colour.
expect_varied_screen() {
    local colors
    colors=$(python3 - "$1" 2>/dev/null <<'PYTHON'
import sys
data = open(sys.argv[1], "rb").read()
magic, size, depth, pixels = data.split(b"\n", 3)
print(len({pixels[index:index + 3] for index in range(0, len(pixels), 3)}))
PYTHON
)
    if [ "${colors:-0}" -ge "$SCREEN_COLOR_MINIMUM" ]; then report PASS "$2 ($colors colours)"; else report FAIL "$2 (${colors:-no} colours)"; fi
}

expect_period_interrupts() {  # expect_period_interrupts <log> <PCM node> <test name>
    expect_pattern "$1" "$2: stopped after [1-9][0-9]* period interrupts" "$3"
}

# Every [UBSAN] site in the logs must be in tools/test/ubsan_known.txt (kind and file, without the line); a new site fails.
check_ubsan() {           # check_ubsan <logs...>
    local found="$work_directory/ubsan.found" unknown
    cat "$@" 2>/dev/null | tr -d '\r' | grep -ao '^\[UBSAN\] .*' | sed -E 's/^\[UBSAN\] //; s/:[0-9]+$//' | sort -u >"$found"
    unknown=$(comm -23 "$found" <(sort -u tools/test/ubsan_known.txt))
    if [ -z "$unknown" ]; then report PASS "no new UBSAN site ($(wc -l <"$found") known sites hit, see tools/test/ubsan_known.txt)"; else report FAIL "new UBSAN sites"; printf '        %s\n' "$unknown"; fi
}

# The guest is killed right after its last fsync; every volume must pass the host's fsck and keep the fsynced file.
check_filesystem_images() {  # check_filesystem_images <directory>
    local directory="$1" partition="$1/partition.img"
    local tools="$directory/filesystem-tools"
    tool() { find "$tools" -name "$1" -type f | head -1; }
    extract() { dd if="$directory/$1" of="$partition" bs=512 skip="$2" count="$3" status=none; }
    passes() { if "$@" >/dev/null 2>&1; then report PASS "$name"; else report FAIL "$name"; fi; }
    export LD_LIBRARY_PATH="$tools/lib/x86_64-linux-gnu:$tools/usr/lib/x86_64-linux-gnu"
    name="host e2fsck: whole-disk ext4 (sda)" passes /usr/sbin/e2fsck -fn "$directory/filesystem-sda.img"
    name="host e2fsck: lazy mkfs.ext4 volume after fill and delete (sdb)" passes /usr/sbin/e2fsck -fn "$directory/filesystem-sdb.img"
    name="host e2fsck: ext4 written on a 4Kn disk (nvme1n1)" passes /usr/sbin/e2fsck -fn "$directory/filesystem-4kn.img"
    name="host e2fsck: ext4 with a 100000-entry htree and a 1 GiB file (vdd)" passes /usr/sbin/e2fsck -fn "$directory/filesystem-vdd.img"
    extract filesystem-nvme.img 2048 32768
    name="host e2fsck: ext4 after journal replay (nvme0n1p1)" passes /usr/sbin/e2fsck -fn "$partition"
    extract filesystem-nvme.img 34816 32768
    name="host fsck.exfat (nvme0n1p2)" passes "$(tool fsck.exfat)" -n "$partition"
    extract filesystem-vda.img 2048 32768
    name="host fsck.fat: FAT16 clean after the kill (vda1)" passes "$(tool fsck.fat)" -n "$partition"
    if [ "$(MTOOLS_SKIP_CHECK=1 "$(tool mtools)" -c mtype -i "$partition" ::durable.txt 2>/dev/null)" = "OCARINA-DURABLE-AFTER-FSYNC" ]; then
        report PASS "fsynced FAT file survives a QEMU kill"
    else
        report FAIL "fsynced FAT file survives a QEMU kill"
    fi
    if [ "$(LC_ALL=C.UTF-8 MTOOLS_SKIP_CHECK=1 "$(tool mtools)" -c mtype -i "$partition" "::Café.txt" 2>/dev/null)" = "café" ]; then
        report PASS "host mtools reads the guest's UTF-16 long name Café.txt"
    else
        report FAIL "host mtools reads the guest's UTF-16 long name Café.txt"
    fi
    rm -f "$partition"
    unset LD_LIBRARY_PATH
}

# FAT32 FAT[1] bit 27 is the clean-shutdown flag (fatgen103); the driver sets it when it syncs, so poweroff must leave it set.
fat32_clean() {           # fat32_clean <image>
    python3 - "$1" <<'PYTHON'
import struct, sys
with open(sys.argv[1], "rb") as image:
    boot = image.read(512)
    sector_size, reserved = struct.unpack_from("<HxH", boot, 11)
    image.seek(sector_size * reserved + 4)
    sys.exit(0 if struct.unpack("<I", image.read(4))[0] & 0x08000000 else 1)
PYTHON
}

# The step-6 disks (glibc test program, busybox, ext4 + FAT32 images) build while the kernel compiles.
run_bounded "$work_directory/disks" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/linux_abi/make_linux_disks.sh "$work_directory" >"$work_directory/disks.log" 2>&1 &
disks_process=$!
run_bounded "$work_directory/memory_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/memory/make_memory_disk.sh "$work_directory" >"$work_directory/memory_disk.log" 2>&1 &
memory_disk_process=$!
run_bounded "$work_directory/scheduler_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/system/make_scheduler_disk.sh "$work_directory" >"$work_directory/scheduler_disk.log" 2>&1 &
scheduler_disk_process=$!
run_bounded "$work_directory/filesystem_disks" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/storage/make_filesystem_disks.sh "$work_directory" >"$work_directory/filesystem_disks.log" 2>&1 &
filesystem_disks_process=$!
run_bounded "$work_directory/crash_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/system/make_crash_disk.sh "$work_directory" >"$work_directory/crash_disk.log" 2>&1 &
crash_disk_process=$!
run_bounded "$work_directory/acpi_tables" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/acpi/make_acpi_tables.sh "$work_directory" >"$work_directory/acpi_tables.log" 2>&1 &
acpi_tables_process=$!
# The step-13 Mesa disk builds in parallel too, and so does the probe for a host QEMU that can run Venus.
run_bounded "$work_directory/mesa_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/graphics/make_mesa_disk.sh "$work_directory" >"$work_directory/mesa_disk.log" 2>&1 &
mesa_disk_process=$!
# The step-18 Wine disk (unmodified Ubuntu Wine 9, hello.exe built with mingw-w64) builds in parallel too.
run_bounded "$work_directory/wine_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/wine/make_wine_disk.sh "$work_directory" >"$work_directory/wine_disk.log" 2>&1 &
wine_disk_process=$!
venus_available=0
(   # host OpenGL hangs when two QEMUs open it at once, so the probe shares the GPU boots' exclusive lock
    exec {probe_lock}>"$EXCLUSIVE_LOCK"
    flock "$probe_lock"
    SDL_VIDEODRIVER=offscreen run_bounded "$work_directory/venus_probe" 5 qemu-system-x86_64 -machine q35 -nodefaults -S -display sdl,gl=on \
        -device "$VENUS_DEVICE" >"$work_directory/venus_probe.log" 2>&1
) &
venus_probe_process=$!

echo "== 1. Build"
make clean >/dev/null 2>&1
if make -j"$(nproc)" >"$work_directory/build.log" 2>&1 && make iso >>"$work_directory/build.log" 2>&1 \
    && make iso-test >>"$work_directory/build.log" 2>&1 \
    && make iso-tsc-test >>"$work_directory/build.log" 2>&1 \
    && make boot-entry-iso ENTRY=$SAFE_MODE_ENTRY OUTPUT="$work_directory/safe.iso" >>"$work_directory/build.log" 2>&1 \
    && make boot-entry-iso ENTRY=$RECOVERY_ENTRY OUTPUT="$work_directory/recovery.iso" >>"$work_directory/build.log" 2>&1; then
    report PASS "kernel + userspace + ISO build"
else
    report FAIL "kernel + userspace + ISO build"
    grep -E 'error' "$work_directory/build.log" | head -20
    kill "$disks_process" "$memory_disk_process" "$scheduler_disk_process" "$filesystem_disks_process" "$acpi_tables_process" "$wine_disk_process" 2>/dev/null
    exit 1
fi
warning_count=$(grep 'warning:' "$work_directory/build.log" | grep -vc 'Clock skew')   # drvfs timestamps run slightly ahead of the WSL clock
if [ "$warning_count" -le "$WARNING_LIMIT" ]; then
    report PASS "warnings: $warning_count (limit $WARNING_LIMIT)"
else
    report FAIL "warnings: $warning_count (limit $WARNING_LIMIT)"
    grep 'warning:' "$work_directory/build.log" | grep -v 'Clock skew' | head -20
fi

make -j"$(nproc)" ubsan-iso >"$work_directory/ubsan_build.log" 2>&1 &   # UBSAN kernel, built while the other steps start (step 16)
ubsan_build_process=$!

linux_compatibility_available=0
if [ -f third_party/linux/source/.fetched ] && make linux-compatibility-fetch >/dev/null; then   # widens the checkout when a merge added Linux files
    if make -j"$(nproc)" linux-compatibility-iso >"$work_directory/linux_build.log" 2>&1; then
        report PASS "Linux 6.18 DRM, virtio drivers, Wi-Fi stack and Wi-Fi drivers build against the shim"
        linux_compatibility_available=1
    else
        report FAIL "Linux 6.18 DRM, virtio drivers, Wi-Fi stack and Wi-Fi drivers build against the shim"
        grep -E 'error' "$work_directory/linux_build.log" | head -20
    fi
fi
stack_self_test_available=0
if make iso-stack-self-test >"$work_directory/stack_build.log" 2>&1; then stack_self_test_available=1; fi
gpu_self_test_available=0
if make iso-gpu-self-test >"$work_directory/gpu_build.log" 2>&1; then gpu_self_test_available=1; fi
faults_self_test_available=0
if make iso-faults-self-test >"$work_directory/faults_build.log" 2>&1; then faults_self_test_available=1; fi
crash_test_available=0
if make iso-crash-test >"$work_directory/crash_build.log" 2>&1; then crash_test_available=1; fi
install_test_available=0
if make iso-install-test iso-install-command-line >"$work_directory/install_build.log" 2>&1; then install_test_available=1; fi
wayland_test_available=0
if make iso-wayland-test >"$work_directory/wayland_build.log" 2>&1; then wayland_test_available=1; fi
block_test_available=0
if make iso-block-test >"$work_directory/block_build.log" 2>&1; then block_test_available=1; fi
uefi_variables_available=0
if [ -f "$UEFI_CODE" ] && [ -f "$UEFI_VARIABLES_TEMPLATE" ]; then uefi_variables_available=1; fi
virgl_available=0
if [ -f "$FIRMWARE" ] && qemu-system-x86_64 -device help 2>/dev/null | grep -q '"virtio-vga-gl"'; then virgl_available=1; fi

for disk in nvme sata virtio usb fault-nvme fault-usb; do
    truncate -s 64M "$work_directory/$disk.img"
    printf 'OCARINA-TEST-DISK-%s' "$disk" | dd of="$work_directory/$disk.img" conv=notrunc status=none
done
write_expected_lines "$work_directory/bios.expected" "${bios_checks[@]}"
write_expected_lines "$work_directory/uefi.expected" "${uefi_checks[@]}"
write_expected_lines "$work_directory/hardware.expected" "${hardware_checks[@]}"
write_expected_lines "$work_directory/virgl.expected" "${virgl_checks[@]}"
write_expected_lines "$work_directory/linux.expected" "${linux_compatibility_checks[@]}"
write_expected_lines "$work_directory/wifi.expected" "${wifi_checks[@]}"
write_expected_lines "$work_directory/linux_graphics.expected" "${linux_graphics_checks[@]}"
write_expected_lines "$work_directory/linux_bochs.expected" "${linux_bochs_checks[@]}"
write_expected_lines "$work_directory/linux_prime.expected" "${linux_prime_checks[@]}"
write_expected_lines "$work_directory/interrupts.expected" "${interrupt_checks[@]}"
write_expected_lines "$work_directory/virtio_sound.expected" "${virtio_sound_checks[@]}"
write_expected_lines "$work_directory/power.expected" "${power_checks[@]}"
virtio_sound_available=0
if qemu-system-x86_64 -device help 2>/dev/null | grep -q '"virtio-sound-pci"'; then virtio_sound_available=1; fi
disks_ready=0
if wait "$disks_process"; then disks_ready=1; fi
memory_disk_ready=0
if wait "$memory_disk_process"; then memory_disk_ready=1; fi
scheduler_disk_ready=0
if wait "$scheduler_disk_process"; then scheduler_disk_ready=1; fi
filesystem_disks_ready=0
if wait "$filesystem_disks_process"; then filesystem_disks_ready=1; fi
crash_disk_ready=0
if wait "$crash_disk_process"; then crash_disk_ready=1; fi
wait "$venus_probe_process"
probe_status=$?
if [ "$probe_status" -eq 124 ] || [ "$probe_status" -eq 137 ]; then venus_available=1; fi   # still running when timeout stopped it: QEMU accepted the device
mesa_disk_ready=0
if wait "$mesa_disk_process"; then mesa_disk_ready=1; fi
wine_disk_ready=0
if wait "$wine_disk_process"; then wine_disk_ready=1; fi
ubsan_ready=0
if wait "$ubsan_build_process"; then ubsan_ready=1; fi
# The GAP-4 test SSDTs (tools/test/acpi/acpi_test_tables.asl): _PSS and thermal zones in step 10, _CPC in step 4, a critical zone in step 21.
thermal_table=() cppc_table=() critical_table=()
acpi_tables_ready=0
if wait "$acpi_tables_process"; then
    acpi_tables_ready=1
    thermal_table=(-acpitable file="$work_directory/acpi-thermal.aml")
    cppc_table=(-acpitable file="$work_directory/acpi-cppc.aml")
    critical_table=(-acpitable file="$work_directory/acpi-critical.aml")
fi

# Keep timing measurements away from the burst of short boots. Each background shell owns its lock.
write_expected_lines "$work_directory/scheduler.expected" "${scheduler_checks[@]}"
if [ "$scheduler_disk_ready" -eq 1 ]; then
    EXCLUSIVE=1 boot_until "$work_directory/scheduler.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/scheduler.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU,+rdtscp" -smp 4 -cdrom ocarina-tsc-test.iso -m 512M "${thermal_table[@]}" \
        -drive file="$work_directory/scheduler.img",if=none,id=scheduler0,format=raw -device ide-hd,drive=scheduler0,bus=ide.0 \
        -drive file="$work_directory/mount_races.img",if=none,id=mount0,format=raw -device ide-hd,drive=mount0,bus=ide.1 \
        -drive file="$work_directory/swap_races.img",if=none,id=swap0,format=raw -device ide-hd,drive=swap0,bus=ide.3 &
    wait "$!"
fi
write_expected_lines "$work_directory/abi.expected" "${abi_checks[@]}" "${abi_skippable_checks[@]}"
if [ "$disks_ready" -eq 1 ]; then
    for image in ext4 fat32; do cp --sparse=always "$work_directory/$image.img" "$work_directory/ubsan-$image.img"; done
    truncate -s 16M "$work_directory/ubsan-io.img"
fi
truncate -s 16M "$work_directory/io.img"   # the virtio-blk disk the cgroup io.max and io.weight throughput checks read
if [ "$disks_ready" -eq 1 ]; then
    EXCLUSIVE=1 boot_until "$work_directory/abi.log" "$ABI_TIMEOUT_SECONDS" "$work_directory/abi.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -smp 2 -cdrom ocarina-test.iso -m 512M -vga virtio \
        -drive file="$work_directory/io.img",if=none,id=io0,format=raw -device virtio-blk-pci,drive=io0 \
        -netdev user,id=network0,ipv4=on,ipv6=on,domainname=ocarina.test,guestfwd=tcp:10.0.2.100:7-cmd:cat -device e1000,netdev=network0 \
        -drive file="$work_directory/ext4.img",if=ide,index=0,format=raw \
        -drive file="$work_directory/fat32.img",if=ide,index=1,format=raw &
    wait "$!"
fi
echo "OCARINA-FILESYSTEM-TEST-DONE" >"$work_directory/filesystem.expected"
if [ "$filesystem_disks_ready" -eq 1 ]; then
    for image in sda nvme vda vdb; do cp --sparse=always "$work_directory/filesystem-$image.img" "$work_directory/ubsan-filesystem-$image.img"; done
fi
if [ "$filesystem_disks_ready" -eq 1 ]; then
    EXCLUSIVE=1 boot_until "$work_directory/filesystem.log" "$FILESYSTEM_TIMEOUT_SECONDS" "$work_directory/filesystem.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 2 -cdrom ocarina-test.iso -m 512M -nic none \
        -drive file="$work_directory/filesystem-sda.img",if=none,id=filesystem0,format=raw -device ide-hd,drive=filesystem0,bus=ide.0 \
        -drive file="$work_directory/filesystem-sdb.img",if=none,id=filesystem4,format=raw -device ide-hd,drive=filesystem4,bus=ide.1 \
        -drive file="$work_directory/filesystem-nvme.img",if=none,id=filesystem1,format=raw -device nvme,serial=ocarinafs,drive=filesystem1 \
        -drive file="$work_directory/filesystem-4kn.img",if=none,id=filesystem5,format=raw \
        -device nvme,serial=ocarina4kn,drive=filesystem5,logical_block_size=4096,physical_block_size=4096 \
        -drive file="$work_directory/filesystem-64k.img",if=none,id=filesystem6,format=raw \
        -device nvme,serial=ocarina64k,drive=filesystem6,logical_block_size=65536,physical_block_size=65536 \
        -drive file="$work_directory/filesystem-vda.img",if=none,id=filesystem2,format=raw -device virtio-blk-pci,drive=filesystem2 \
        -drive file="$work_directory/filesystem-vdb.img",if=none,id=filesystem3,format=raw -device virtio-blk-pci,drive=filesystem3 \
        -drive file="$work_directory/filesystem-vdc.img",if=none,id=filesystem7,format=raw -device virtio-blk-pci,drive=filesystem7 \
        -drive file="$work_directory/filesystem-vdd.img",if=none,id=filesystem8,format=raw -device virtio-blk-pci,drive=filesystem8 &
    wait "$!"
fi

echo "OCARINA-LEAK-TEST-" >"$work_directory/leak.expected"   # stops on OK or FAIL
if [ "$memory_disk_ready" -eq 1 ]; then
    boot_until "$work_directory/leak.log" "$LEAK_TIMEOUT_SECONDS" "$work_directory/leak.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -smp 4 -cdrom ocarina-test.iso -m 512M -nic none -vga virtio \
        -drive file="$work_directory/memory.img",if=ide,index=0,format=raw &
    echo "OCARINA-PRESSURE-TEST-DONE" >"$work_directory/pressure.expected"
    boot_until "$work_directory/pressure.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/pressure.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -cdrom ocarina-test.iso -m 256M -nic none \
        -drive file="$work_directory/pressure.img",if=ide,index=0,format=raw \
        -drive file="$work_directory/swap.img",if=ide,index=1,format=raw &
fi
if [ "$scheduler_disk_ready" -eq 1 ]; then
    write_expected_lines "$work_directory/drm_stress.expected" "${drm_stress_checks[@]}"
    boot_until "$work_directory/drm_stress.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/drm_stress.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 4 -cdrom ocarina-test.iso -m 2G -vga none -device virtio-vga,max_hostmem=4G \
        -drive file="$work_directory/drm_stress.img",if=none,id=drm_stress0,format=raw -device ide-hd,drive=drm_stress0,bus=ide.0 &
fi
wait

if [ "$disks_ready" -eq 1 ]; then
    boot_until_panic_screen "$work_directory/panic.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/panic.ppm" -- \
        -machine pc -smp 2 -cdrom ocarina-test.iso -m 512M -nic none \
        -drive file="$work_directory/panic.img",if=ide,index=0,format=raw &
fi
if [ "$acpi_tables_ready" -eq 1 ]; then
    write_expected_lines "$work_directory/thermal_shutdown.expected" "${thermal_shutdown_checks[@]}"
    boot_until "$work_directory/thermal_shutdown.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/thermal_shutdown.expected" -- \
        -machine q35 -m 512M -nic none -cdrom ocarina.iso "${critical_table[@]}" &
fi
write_expected_lines "$work_directory/safe.expected" "${safe_mode_checks[@]}"
boot_until "$work_directory/safe.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/safe.expected" -- \
    -machine q35 -smp 2 -bios "$FIRMWARE" -cdrom "$work_directory/safe.iso" -m 512M -vga virtio -nic none &
# Step 24: once the recovery shell runs, the keyboard types a command into it over QMP.
write_expected_lines "$work_directory/recovery.expected" "${recovery_checks[@]}"
mapfile -t recovery_commands < <(recovery_keystrokes $'cat /proc/version\n')
qmp_when_ready "$work_directory/recovery.log" "$work_directory/recovery-qmp.socket" "[OcarinaOs] Starting /boot/sh" 2 "${recovery_commands[@]}" &
boot_until "$work_directory/recovery.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/recovery.expected" -- \
    -machine pc -cdrom "$work_directory/recovery.iso" -m 512M -nic none -qmp unix:"$work_directory/recovery-qmp.socket",server,nowait &
# Step 25: QEMU injects an uncorrected machine check (bank 1, address 0x1000) once the system is up.
write_expected_lines "$work_directory/machine_check.expected" "${machine_check_checks[@]}"
qmp_when_ready "$work_directory/machine_check.log" "$work_directory/machine_check-qmp.socket" "[OcarinaOs] All subsystems ready." \
    '{"execute": "human-monitor-command", "arguments": {"command-line": "mce 0 1 0xbd00000000000000 0x5 0x1000 0"}}' &
EXPECT_PANIC=1 boot_until "$work_directory/machine_check.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/machine_check.expected" -- \
    -machine pc -smp 2 -cdrom ocarina.iso -m 512M -nic none -qmp unix:"$work_directory/machine_check-qmp.socket",server,nowait &
# Step 29: an upstream libwayland client on the compositor: on /dev/fb0 (standard VGA), then on KMS (virtio-gpu) with a screendump.
if [ "$wayland_test_available" -eq 1 ]; then
    write_expected_lines "$work_directory/wayland.expected" "${wayland_checks[@]}"
    boot_until "$work_directory/wayland.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/wayland.expected" -- \
        -machine pc -cdrom ocarina-wayland-test.iso -m 512M -nic none &
    write_expected_lines "$work_directory/wayland_kms.expected" "${wayland_kms_checks[@]}"
    qmp_when_ready "$work_directory/wayland_kms.log" "$work_directory/wayland_kms-qmp.socket" "[wayland-test] window shown" 1 \
        '{"execute": "screendump", "arguments": {"filename": "'"$work_directory/wayland_kms.ppm"'"}}' &
    boot_until "$work_directory/wayland_kms.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/wayland_kms.expected" -- \
        -machine pc -cdrom ocarina-wayland-test.iso -m 512M -nic none -vga virtio \
        -qmp unix:"$work_directory/wayland_kms-qmp.socket",server,nowait &
fi
wait

# Step 18: each boot panics once through sysrq, reboots, reads and removes the pstore record, then boots a payload with kexec.
if [ "$crash_disk_ready" -eq 1 ] && [ "$crash_test_available" -eq 1 ]; then
    write_expected_lines "$work_directory/crash_bios.expected" "${crash_bios_checks[@]}"
    EXPECT_PANIC=1 boot_until "$work_directory/crash_bios.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/crash_bios.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -smp 2 -cdrom ocarina-crash-test.iso -m 512M -nic none \
        -drive file="$work_directory/crash.img",if=ide,index=0,format=raw &
fi
if [ "$crash_disk_ready" -eq 1 ] && [ "$crash_test_available" -eq 1 ] && [ "$uefi_variables_available" -eq 1 ]; then
    cp --sparse=always "$work_directory/crash.img" "$work_directory/crash-uefi.img"
    cp "$UEFI_VARIABLES_TEMPLATE" "$work_directory/uefi-variables.fd"
    write_expected_lines "$work_directory/crash_uefi.expected" "${crash_uefi_checks[@]}"
    EXPECT_PANIC=1 boot_until "$work_directory/crash_uefi.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/crash_uefi.expected" -- \
        -machine q35 -smp 2 -m 512M -nic none -cdrom ocarina-crash-test.iso \
        -drive if=pflash,format=raw,readonly=on,file="$UEFI_CODE" -drive if=pflash,format=raw,file="$work_directory/uefi-variables.fd" \
        -drive file="$work_directory/crash-uefi.img",if=none,id=crash0,format=raw -device ide-hd,drive=crash0,bus=ide.0 &
fi
if [ "$crash_disk_ready" -eq 1 ] && [ "$crash_test_available" -eq 1 ]; then
    cp --sparse=always "$work_directory/crash.img" "$work_directory/crash-erst.img"
    truncate -s 64k "$work_directory/erst.bin"
    write_expected_lines "$work_directory/crash_erst.expected" "${crash_erst_checks[@]}"
    EXPECT_PANIC=1 boot_until "$work_directory/crash_erst.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/crash_erst.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -smp 2 -cdrom ocarina-crash-test.iso -m 512M -nic none \
        -object memory-backend-file,id=erst0,share=on,mem-path="$work_directory/erst.bin",size=0x10000 -device acpi-erst,memdev=erst0 \
        -drive file="$work_directory/crash-erst.img",if=ide,index=0,format=raw &
fi
if [ "$stack_self_test_available" -eq 1 ]; then
    write_expected_lines "$work_directory/stack.expected" "${stack_checks[@]}"
    STOP_PATTERN= boot_until "$work_directory/stack.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/stack.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -m 512M -nic none -cdrom ocarina-stack-self-test.iso &
fi
# Step 17: injected faults on NVMe and USB storage, and a second HDA controller without MSI, so its INTx comes from ACPI _PRT.
if [ "$faults_self_test_available" -eq 1 ]; then
    write_expected_lines "$work_directory/faults.expected" "${fault_checks[@]}"
    boot_until "$work_directory/faults.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/faults.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 2 -m 1G -cdrom ocarina-faults-self-test.iso -nic none \
        -device qemu-xhci,id=xhci \
        -drive file="$work_directory/fault-usb.img",if=none,id=faultusb,format=raw -device usb-storage,bus=xhci.0,drive=faultusb \
        -drive file="$work_directory/fault-nvme.img",if=none,id=faultnvme,format=raw -device nvme,serial=ocarinafault,drive=faultnvme \
        -audiodev none,id=audio0 -device intel-hda,id=hda0 -device hda-duplex,audiodev=audio0,bus=hda0.0 \
        -device ich9-intel-hda,msi=off,id=hda1 -device hda-output,audiodev=audio0,bus=hda1.0 &
fi
wait

# Step 2 bounces the e1000 link over QMP once DHCP has a lease: the client must re-request it (INIT-REBOOT).
# Then Enter on the setup wizard's first page must open the next page (one QMP client at a time, so in turn).
{
    qmp_when_ready "$work_directory/bios.log" "$work_directory/bios-qmp.socket" "[DHCP] eth0 (e1000): IP=" \
        '{"execute": "set_link", "arguments": {"name": "network0", "up": false}}' 2 \
        '{"execute": "set_link", "arguments": {"name": "network0", "up": true}}'
    qmp_when_ready "$work_directory/bios.log" "$work_directory/bios-qmp.socket" "[setup] page 1: Language" 3 \
        '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "ret"}]}}'
} &
boot_until "$work_directory/bios.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/bios.expected" -- \
    -machine pc -cdrom ocarina.iso -m 512M -qmp unix:"$work_directory/bios-qmp.socket",server,nowait \
    -netdev user,id=network0 -device e1000,netdev=network0 &
boot_until "$work_directory/uefi.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/uefi.expected" -- \
    -machine q35 -cpu "$PROTECTED_CPU" -smp 4 -bios "$FIRMWARE" -cdrom ocarina.iso -m 512M -vga virtio &
boot_until "$work_directory/hardware.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/hardware.expected" -- \
    -machine q35 -smp 4 -m 6G -cdrom ocarina.iso "${cppc_table[@]}" \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
    -drive file="$work_directory/nvme.img",if=none,id=nvme0,format=raw,discard=unmap -device nvme,serial=ocarina0,drive=nvme0 \
    -drive file="$work_directory/sata.img",if=none,id=sata0,format=raw,discard=unmap -device ide-hd,drive=sata0,bus=ide.0 \
    -drive file="$work_directory/virtio.img",if=none,id=virtio0,format=raw,discard=unmap -device virtio-blk-pci,drive=virtio0 \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1 -device rtl8139,netdev=network1 \
    -netdev user,id=network2 -device e1000e,netdev=network2 \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 &
wait

# Step 11: every interrupt-driven driver at once; the USB disk and tablet are unplugged over QMP after the ALSA test.
for disk in nvme sata virtio; do truncate -s 64M "$work_directory/interrupts_$disk.img"; done
qmp_when_ready "$work_directory/interrupts.log" "$work_directory/qmp.socket" "[alsa-test] all checks passed" \
    '{"execute": "device_del", "arguments": {"id": "usbdisk"}}' '{"execute": "device_del", "arguments": {"id": "usbtablet"}}' &
boot_until "$work_directory/interrupts.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/interrupts.expected" -- \
    -machine q35 -cpu "$PROTECTED_CPU" -smp 2 -m 1G -cdrom ocarina.iso -qmp unix:"$work_directory/qmp.socket",server,nowait \
    -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0,id=usbtablet \
    -drive file="$work_directory/usb.img",if=none,id=usbdrive,format=raw -device usb-storage,bus=xhci.0,drive=usbdrive,id=usbdisk,removable=on \
    -drive file="$work_directory/interrupts_nvme.img",if=none,id=nvme0,format=raw -device nvme,serial=ocarina1,drive=nvme0 \
    -drive file="$work_directory/interrupts_sata.img",if=none,id=sata0,format=raw -device ide-hd,drive=sata0,bus=ide.0 \
    -drive file="$work_directory/interrupts_virtio.img",if=none,id=virtio0,format=raw -device virtio-blk-pci,drive=virtio0 \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1 -device rtl8139,netdev=network1 \
    -netdev user,id=network2 -device e1000e,netdev=network2 \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 &
if [ "$disks_ready" -eq 1 ] && [ "$acpi_tables_ready" -eq 1 ]; then
    qmp_when_ready "$work_directory/power.log" "$work_directory/power-qmp.socket" "OCARINA-CPUIDLE" '{"execute": "system_powerdown"}' &
    boot_until "$work_directory/power.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/power.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU,+arat" -m 512M -cdrom ocarina-test.iso -nic none -qmp unix:"$work_directory/power-qmp.socket",server,nowait \
        -acpitable file="$work_directory/acpi-power.aml" -nic user,model=e1000e -nic user,model=rtl8139 \
        -drive file="$work_directory/power-nvme.img",if=none,id=powernvme,format=raw -device nvme,serial=ocarinapower,drive=powernvme \
        -drive file="$work_directory/power.img",if=none,id=powerdisk,format=raw -device ide-hd,drive=powerdisk,bus=ide.0 &
fi
if [ "$virtio_sound_available" -eq 1 ]; then
    boot_until "$work_directory/virtio_sound.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/virtio_sound.expected" -- \
        -machine q35 -m 512M -cdrom ocarina.iso -audiodev none,id=audio0 -device virtio-sound-pci,audiodev=audio0 &
fi
wait

if [ "$virgl_available" -eq 1 ]; then
    # virgl renders with host OpenGL; SDL's offscreen driver provides it headless (WSLg or a desktop session).
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work_directory/virgl.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/virgl.expected" -- \
        -machine q35 -bios "$FIRMWARE" -cdrom ocarina.iso -m 512M -vga none -device virtio-vga-gl -display sdl,gl=on &
fi
if [ "$linux_compatibility_available" -eq 1 ]; then
    boot_until "$work_directory/linux.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux.expected" -- \
        -machine q35 -m 512M -cdrom third_party/linux/build/ocarina-linux-compatibility.iso -device virtio-rng-pci,vectors=0 &
    boot_until "$work_directory/wifi.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/wifi.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -m 512M -nic none -cdrom third_party/linux/build/ocarina-linux-compatibility.iso \
        -drive file="$work_directory/wifi.img",if=none,id=wifi0,format=raw -device ide-hd,drive=wifi0,bus=ide.0 &
    boot_until "$work_directory/linux_graphics.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux_graphics.expected" -- \
        -machine q35 -smp 4 -bios "$FIRMWARE" -m 512M -vga virtio -cdrom third_party/linux/build/ocarina-linux-graphics.iso &
    boot_until "$work_directory/linux_bochs.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux_bochs.expected" -- \
        -machine q35 -bios "$FIRMWARE" -m 512M -vga std -cdrom third_party/linux/build/ocarina-linux-graphics.iso &
    boot_until "$work_directory/linux_prime.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux_prime.expected" -- \
        -machine q35 -bios "$FIRMWARE" -m 512M -vga none -device cirrus-vga -device virtio-gpu-pci \
        -cdrom third_party/linux/build/ocarina-linux-graphics.iso &
fi
if [ "$venus_available" -eq 1 ]; then
    mesa_gpu_device=$VENUS_DEVICE
    write_expected_lines "$work_directory/mesa.expected" "${mesa_gl_checks[@]}" "${mesa_venus_checks[@]}"
    write_expected_lines "$work_directory/linux_mesa.expected" "${linux_mesa_gl_checks[@]}" "${linux_mesa_venus_checks[@]}"
else
    mesa_gpu_device=virtio-vga-gl,hostmem=256M
    write_expected_lines "$work_directory/mesa.expected" "${mesa_gl_checks[@]}"
    write_expected_lines "$work_directory/linux_mesa.expected" "${linux_mesa_gl_checks[@]}"
fi
if [ "$virgl_available" -eq 1 ] && [ "$mesa_disk_ready" -eq 1 ]; then
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work_directory/mesa.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/mesa.expected" -- \
        -machine q35 -bios "$FIRMWARE" -cdrom ocarina-test.iso -m 2G -vga none -device "$mesa_gpu_device" -display sdl,gl=on \
        -drive file="$work_directory/mesa.img",if=none,id=mesa0,format=raw -device ide-hd,drive=mesa0,bus=ide.0 &
fi
if [ "$virgl_available" -eq 1 ] && [ "$mesa_disk_ready" -eq 1 ] && [ "$linux_compatibility_available" -eq 1 ]; then
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work_directory/linux_mesa.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux_mesa.expected" -- \
        -machine q35 -bios "$FIRMWARE" -cdrom third_party/linux/build/ocarina-linux-graphics.iso -m 2G -vga none \
        -device "$mesa_gpu_device" -display sdl,gl=on \
        -drive file="$work_directory/mesa.img",if=none,id=mesa0,format=raw -device ide-hd,drive=mesa0,bus=ide.0 &
fi
echo "OCARINA-WINE-HELLO-OK" >"$work_directory/wine.expected"
if [ "$wine_disk_ready" -eq 1 ]; then
    boot_until "$work_directory/wine.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/wine.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -cdrom ocarina-test.iso -m 1G -nic none \
        -drive file="$work_directory/wine.img",if=ide,index=0,format=raw &
fi
wait

ubsan_boots_started=0
if [ "$ubsan_ready" -eq 1 ]; then
    if [ "$disks_ready" -eq 1 ]; then
        boot_until "$work_directory/ubsan_abi.log" "$ABI_TIMEOUT_SECONDS" "$work_directory/abi.expected" -- \
            -machine pc -smp 2 -cdrom ubsan/ocarina-ubsan.iso -m 512M -vga virtio \
            -drive file="$work_directory/ubsan-io.img",if=none,id=io0,format=raw -device virtio-blk-pci,drive=io0 \
            -netdev user,id=network0,ipv4=on,ipv6=on,domainname=ocarina.test,guestfwd=tcp:10.0.2.100:7-cmd:cat -device e1000,netdev=network0 \
            -drive file="$work_directory/ubsan-ext4.img",if=ide,index=0,format=raw \
            -drive file="$work_directory/ubsan-fat32.img",if=ide,index=1,format=raw &
    fi
    if [ "$filesystem_disks_ready" -eq 1 ]; then
        boot_until "$work_directory/ubsan_filesystem.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/filesystem.expected" -- \
            -machine q35 -smp 4 -cdrom ubsan/ocarina-ubsan.iso -m 1G \
            -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
            -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
            -netdev user,id=network1 -device rtl8139,netdev=network1 \
            -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 \
            -drive file="$work_directory/ubsan-filesystem-sda.img",if=none,id=filesystem0,format=raw -device ide-hd,drive=filesystem0,bus=ide.0 \
            -drive file="$work_directory/ubsan-filesystem-nvme.img",if=none,id=filesystem1,format=raw -device nvme,serial=ocarinafs,drive=filesystem1 \
            -drive file="$work_directory/ubsan-filesystem-vda.img",if=none,id=filesystem2,format=raw -device virtio-blk-pci,drive=filesystem2 \
            -drive file="$work_directory/ubsan-filesystem-vdb.img",if=none,id=filesystem3,format=raw -device virtio-blk-pci,drive=filesystem3 &
    fi
    ubsan_boots_started=1
fi
if [ "$gpu_self_test_available" -eq 1 ]; then
    OCARINA_TEST_SLOT_HELD=1 bash tools/test/graphics/gpu_test.sh --quick >"$work_directory/gpu.report" 2>&1 &
fi
if [ "$install_test_available" -eq 1 ] && [ "$uefi_variables_available" -eq 1 ]; then
    bash tools/test/system/install_test.sh "$work_directory" "$UEFI_CODE" "$UEFI_VARIABLES_TEMPLATE" "$PROTECTED_CPU" >"$work_directory/install.report" 2>&1 &
fi
bash tools/test/storage/storage_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/storage.report" 2>&1 &
bash tools/test/hardware/system_sleep.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/sleep.report" 2>&1 &
bash tools/test/hardware/usb/usb_audio.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/usb_audio.report" 2>&1 &
bash tools/test/hardware/usb/webcam.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/webcam.report" 2>&1 &
if [ "$block_test_available" -eq 1 ]; then   # steps 33-36 one after another: each boots a 4-CPU guest with several disks
    {
        bash tools/test/storage/block_queue_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/block_queue.report" 2>&1
        bash tools/test/storage/block_power_cut_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/block_power_cut.report" 2>&1
        bash tools/test/storage/sata_hotplug_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/sata_hotplug.report" 2>&1
        bash tools/test/storage/disk_health_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/disk_health.report" 2>&1
    } &
fi
if [ "$linux_compatibility_available" -eq 1 ]; then
    bash tools/test/bluetooth/bluetooth_test.sh "$work_directory" "$PROTECTED_CPU" >"$work_directory/bluetooth.report" 2>&1 &
fi
if [ "$uefi_variables_available" -eq 1 ]; then
    OCARINA_TEST_SLOT_HELD=1 bash tools/test/system/setup_install_test.sh "$UEFI_CODE" "$UEFI_VARIABLES_TEMPLATE" "$PROTECTED_CPU" >"$work_directory/setup_install.report" 2>&1 &
fi
wait

echo "== 2. BIOS boot (e1000 network)"
report_checks "$work_directory/bios.log" "${bios_checks[@]}"
expect_line_count "$work_directory/bios.log" "OCARINA-NT-SECURITY-OK" 2 "NT: both wintest processes passed"
expect_no_crash "$work_directory/bios.log" "no CPU exception"

echo "== 3. UEFI boot (VirtIO-GPU, DRM/KMS)"
report_checks "$work_directory/uefi.log" "${uefi_checks[@]}"
expect_no_crash "$work_directory/uefi.log" "no CPU exception (UEFI)"

echo "== 4. Hardware boot (q35, 4 CPUs, USB, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, HD Audio)"
report_checks "$work_directory/hardware.log" "${hardware_checks[@]}"
expect_line_count "$work_directory/hardware.log" "OCARINA-NT-RACES-OK" 2 "NT: both wintest processes passed the race loop (4 CPUs)"
expect_no_crash "$work_directory/hardware.log" "no CPU exception (q35)"

echo "== 5. 3D graphics (virgl on virtio-vga-gl)"
if [ "$virgl_available" -eq 1 ] && grep -qF "[OcarinaOs] All subsystems ready." "$work_directory/virgl.log"; then
    report_checks "$work_directory/virgl.log" "${virgl_checks[@]}"
    expect_no_crash "$work_directory/virgl.log" "no CPU exception (virgl)"
else
    echo "  SKIP virgl: no OVMF, no virtio-vga-gl, or QEMU could not start with host OpenGL"
fi

echo "== 6. Linux ABI + filesystems (ext4 + FAT32 IDE disks, busybox, glibc ABI test)"
if [ "$disks_ready" -eq 1 ]; then
    report_checks "$work_directory/abi.log" "${abi_checks[@]}"
    report_skippable_checks "$work_directory/abi.log" "${abi_skippable_checks[@]}"
    grep -a -E 'OCARINA-(ABI|NET)-.*FAIL' "$work_directory/abi.log" | sed 's/^/    /'   # names the check that failed
    expect_no_crash "$work_directory/abi.log" "no CPU exception (Linux ABI)"
    if fat32_clean "$work_directory/fat32.img"; then report PASS "FAT32 clean flag set after poweroff -f"; else report FAIL "FAT32 clean flag set after poweroff -f"; fi
    if "$(find "$work_directory/tools" -name fsck.fat -type f | head -1)" -n "$work_directory/fat32.img" >/dev/null 2>&1; then
        report PASS "host fsck.fat: FAT32 volume clean after poweroff -f"
    else
        report FAIL "host fsck.fat: FAT32 volume clean after poweroff -f"
    fi
else
    report FAIL "test disk images (see tools/test/linux_abi/make_linux_disks.sh)"
    tail -5 "$work_directory/disks.log"
fi

echo "== 7. Linux driver compatibility"
if [ "$linux_compatibility_available" -eq 1 ]; then
    report_checks "$work_directory/linux.log" "${linux_compatibility_checks[@]}"
    expect_no_crash "$work_directory/linux.log" "no CPU exception or panic"
    report_checks "$work_directory/linux_graphics.log" "${linux_graphics_checks[@]}"
    expect_no_crash "$work_directory/linux_graphics.log" "no CPU exception or panic (Linux DRM, ocarina.drm=linux)"
    report_checks "$work_directory/linux_bochs.log" "${linux_bochs_checks[@]}"
    expect_no_crash "$work_directory/linux_bochs.log" "no CPU exception or panic (Linux bochs)"
    report_checks "$work_directory/linux_prime.log" "${linux_prime_checks[@]}"
    expect_no_crash "$work_directory/linux_prime.log" "no CPU exception or panic (Linux PRIME offload)"
else
    echo "  SKIP Linux driver compatibility (run make linux-compatibility-fetch first)"
fi

echo "== 9. Memory leaks (glibc stress program, MemAvailable and heap back to baseline)"
if [ "$memory_disk_ready" -eq 1 ]; then
    report_checks "$work_directory/leak.log" "${leak_checks[@]}"
    expect_no_crash "$work_directory/leak.log" "no CPU exception (leak test)"
    grep -qF "OCARINA-LEAK-TEST-OK" "$work_directory/leak.log" || grep -E 'leak-test|LEAK' "$work_directory/leak.log" | tail -8
    report_checks "$work_directory/pressure.log" "${pressure_checks[@]}"
    expect_no_crash "$work_directory/pressure.log" "no CPU exception (memory pressure test, 256 MiB)"
    grep -E '\[pressure\]|\[OOM\]|\[SWAP\]' "$work_directory/pressure.log" | tail -10
else
    report FAIL "leak test disk image (see tools/test/memory/make_memory_disk.sh)"
    tail -5 "$work_directory/memory_disk.log"
fi

echo "== 10. Scheduler + SMP + timers (q35, 4 CPUs, glibc scheduler test)"
if [ "$scheduler_disk_ready" -eq 1 ]; then
    report_checks "$work_directory/scheduler.log" "${scheduler_checks[@]}"
    grep -ao 'OCARINA-SCHED-[A-Z-]*-[A-Z]* .*' "$work_directory/scheduler.log" | sed 's/^/        /'
    expect_no_crash "$work_directory/scheduler.log" "no CPU exception (scheduler)"
    report_checks "$work_directory/drm_stress.log" "${drm_stress_checks[@]}"
    grep -ao 'OCARINA-DRM-[A-Z]*-[A-Z]* .*' "$work_directory/drm_stress.log" | sed 's/^/        /'
    expect_no_crash "$work_directory/drm_stress.log" "no CPU exception (DRM stress)"
else
    report FAIL "scheduler test disk (see tools/test/system/make_scheduler_disk.sh)"
    tail -5 "$work_directory/scheduler_disk.log"
fi

echo "== 11. Interrupt-driven drivers, USB, ALSA"
report_checks "$work_directory/interrupts.log" "${interrupt_checks[@]}"
expect_period_interrupts "$work_directory/interrupts.log" pcmC0D0p "HD Audio: playback driven by period interrupts"
expect_no_crash "$work_directory/interrupts.log" "no CPU exception (interrupts, USB unplug)"
if [ "$virtio_sound_available" -eq 1 ]; then
    report_checks "$work_directory/virtio_sound.log" "${virtio_sound_checks[@]}"
    expect_period_interrupts "$work_directory/virtio_sound.log" pcmC0D0p "virtio-snd: playback driven by period interrupts"
    expect_no_crash "$work_directory/virtio_sound.log" "no CPU exception (virtio-snd)"
else
    echo "  SKIP virtio-snd: this QEMU has no virtio-sound-pci"
fi

echo "== 12. Filesystems (q35: GPT on NVMe, MBR on virtio-blk, ext4 on AHCI; ext4 journal, exFAT, NTFS, FAT)"
if [ "$filesystem_disks_ready" -eq 1 ]; then
    grep -aE '\[ext2\] vdd:|\[virtio-blk\] request timed out' "$work_directory/filesystem.log" || true
    report_checks "$work_directory/filesystem.log" "${filesystem_checks[@]}"
    grep -ao 'OCARINA-[A-Z0-9-]*-FAIL.*' "$work_directory/filesystem.log" | sed 's/^/        /'
    grep -ao '\[filesystem-test\].*' "$work_directory/filesystem.log" | tr -d '\r' | sed 's/^/        /'
    expect_no_crash "$work_directory/filesystem.log" "no CPU exception (filesystems)"
    check_filesystem_images "$work_directory"
else
    report FAIL "filesystem test disks (see tools/test/storage/make_filesystem_disks.sh)"
    tail -5 "$work_directory/filesystem_disks.log"
fi

echo "== 13. Vulkan (Venus) + OpenGL (virgl) through Mesa"
if [ "$virgl_available" -eq 1 ] && [ "$mesa_disk_ready" -eq 1 ] && grep -qF "[OcarinaOs] All subsystems ready." "$work_directory/mesa.log"; then
    report_checks "$work_directory/mesa.log" "${mesa_gl_checks[@]}"
    if [ "$venus_available" -eq 1 ]; then
        report_checks "$work_directory/mesa.log" "${mesa_venus_checks[@]}"
    else
        echo "  SKIP Venus: host QEMU cannot run -device $VENUS_DEVICE (needs QEMU 9.2+ and virglrenderer with Venus and its render server, see docs/testing.md)"
    fi
    expect_no_crash "$work_directory/mesa.log" "no CPU exception (Mesa)"
    if [ "$linux_compatibility_available" -eq 1 ]; then
        report_checks "$work_directory/linux_mesa.log" "${linux_mesa_gl_checks[@]}"
        if [ "$venus_available" -eq 1 ]; then report_checks "$work_directory/linux_mesa.log" "${linux_mesa_venus_checks[@]}"; fi
        expect_no_crash "$work_directory/linux_mesa.log" "no CPU exception or panic (Mesa on Linux virtio_gpu)"
    fi
elif [ "$mesa_disk_ready" -ne 1 ]; then
    report FAIL "Mesa test disk (see tools/test/graphics/make_mesa_disk.sh)"
    tail -5 "$work_directory/mesa_disk.log"
else
    echo "  SKIP Mesa: no OVMF, no virtio-vga-gl, or QEMU could not start with host OpenGL"
fi

echo "== 14. Wi-Fi (cfg80211, mac80211, two mac80211_hwsim radios)"
if [ "$linux_compatibility_available" -eq 1 ]; then
    report_checks "$work_directory/wifi.log" "${wifi_checks[@]}"
    expect_no_crash "$work_directory/wifi.log" "no CPU exception or panic (Wi-Fi)"
else
    echo "  SKIP Wi-Fi (run make linux-compatibility-fetch first)"
fi

echo "== 15. Kernel stack protection (ocarina.self_test=stack: canary, guard page, IST double-fault stack)"
if [ "$stack_self_test_available" -eq 1 ]; then
    report_checks "$work_directory/stack.log" "${stack_checks[@]}"
else
    report FAIL "stack self-test ISO build"
    tail -5 "$work_directory/stack_build.log"
fi

echo "== 16. UBSAN kernel (every Linux ABI and filesystem test and the main drivers, undefined behaviour reported once per site)"
if [ "$ubsan_boots_started" -eq 1 ]; then
    expect_line "$work_directory/ubsan_abi.log" "OCARINA-BUSYBOX-OK" "UBSAN kernel: Linux ABI test, ext4, FAT32 and busybox ran to the end"
    expect_line "$work_directory/ubsan_filesystem.log" "OCARINA-FILESYSTEM-TEST-DONE" "UBSAN kernel: filesystem test finished"
    expect_no_crash "$work_directory/ubsan_abi.log" "no CPU exception (UBSAN, Linux ABI)"
    expect_no_crash "$work_directory/ubsan_filesystem.log" "no CPU exception (UBSAN, filesystems)"
    check_ubsan "$work_directory/ubsan_abi.log" "$work_directory/ubsan_filesystem.log"
else
    report FAIL "UBSAN kernel build (make ubsan-iso)"
    tail -5 "$work_directory/ubsan_build.log"
fi

echo "== 17. Fault recovery (ocarina.self_test=faults: NVMe timeout, USB Bulk-Only reset, ACPI _PRT INTx, two HDA controllers)"
if [ "$faults_self_test_available" -eq 1 ]; then
    report_checks "$work_directory/faults.log" "${fault_checks[@]}"
    expect_pattern "$work_directory/faults.log" '\(8086:293e\) interrupt: INTx vector [0-9]+ GSI [0-9]+ \(ACPI _PRT, level' \
        "PCI: the MSI-less HDA controller's INTx line comes from the ACPI _PRT table"
    expect_period_interrupts "$work_directory/faults.log" pcmC0D0p "HD Audio: card 0 plays on period interrupts"
    expect_period_interrupts "$work_directory/faults.log" pcmC1D0p "HD Audio: card 1 (second controller, INTx) plays on period interrupts"
    expect_no_crash "$work_directory/faults.log" "no CPU exception (fault recovery)"
else
    report FAIL "fault self-test ISO build"
    tail -5 "$work_directory/faults_build.log"
fi

echo "== 18. Crash capture and kexec (sysrq panic, /sys/fs/pstore after the reboot, kexec_load + reboot(KEXEC))"
if [ "$crash_disk_ready" -ne 1 ]; then
    report FAIL "crash test disk (see tools/test/system/make_crash_disk.sh)"
    tail -5 "$work_directory/crash_disk.log"
elif [ "$crash_test_available" -ne 1 ]; then
    report FAIL "crash test ISO build (make iso-crash-test)"
    tail -5 "$work_directory/crash_build.log"
else
    report_checks "$work_directory/crash_bios.log" "${crash_bios_checks[@]}"
    grep -a 'OCARINA-CRASH-TEST-FAIL' "$work_directory/crash_bios.log" | sed 's/^/        /'
    report_checks "$work_directory/crash_erst.log" "${crash_erst_checks[@]}"
    grep -a 'OCARINA-CRASH-TEST-FAIL' "$work_directory/crash_erst.log" | sed 's/^/        /'
    if [ "$uefi_variables_available" -eq 1 ]; then
        report_checks "$work_directory/crash_uefi.log" "${crash_uefi_checks[@]}"
        grep -a 'OCARINA-CRASH-TEST-FAIL' "$work_directory/crash_uefi.log" | sed 's/^/        /'
    else
        echo "  SKIP UEFI crash capture: no $UEFI_CODE or $UEFI_VARIABLES_TEMPLATE"
    fi
fi

echo "== 19. Kernel panic diagnostics (sysrq crash: registers, call trace, panic screen)"
if [ "$disks_ready" -eq 1 ]; then
    report_checks "$work_directory/panic.log" "${panic_checks[@]}"
    expect_panic_screen "$work_directory/panic.ppm" "panic report drawn on the framebuffer"
else
    report FAIL "panic test disk (see tools/test/linux_abi/make_linux_disks.sh)"
fi

echo "== 20. ACPI power button and power-off (q35: QMP system_powerdown)"
if [ "$disks_ready" -eq 1 ] && [ "$acpi_tables_ready" -eq 1 ]; then
    report_checks "$work_directory/power.log" "${power_checks[@]}"
    expect_no_crash "$work_directory/power.log" "no CPU exception (ACPI events)"
else
    report FAIL "test disk images (see tools/test/linux_abi/make_linux_disks.sh)"
fi

echo "== 21. Thermal shutdown (test SSDT: a zone above _CRT)"
if [ "$acpi_tables_ready" -eq 1 ]; then
    report_checks "$work_directory/thermal_shutdown.log" "${thermal_shutdown_checks[@]}"
    expect_no_crash "$work_directory/thermal_shutdown.log" "no CPU exception (thermal shutdown)"
else
    report FAIL "ACPI test tables (see tools/test/acpi/make_acpi_tables.sh)"
    tail -5 "$work_directory/acpi_tables.log"
fi

echo "== 22. Windows program through unmodified Wine (wine64 runs a mingw-w64 console hello.exe)"
if [ "$wine_disk_ready" -eq 1 ]; then
    expect_line "$work_directory/wine.log" "OCARINA-WINE-HELLO-OK" "Wine: wineserver starts, ntdll and kernel32 load, hello.exe writes to the console"
    expect_no_crash "$work_directory/wine.log" "no CPU exception (Wine)"
else
    report FAIL "Wine test disk (see tools/test/wine/make_wine_disk.sh)"
    tail -5 "$work_directory/wine_disk.log"
fi
echo "== 23. Safe mode boot entry (nosmp nomodeset noshim, UEFI, 2 CPUs)"
report_checks "$work_directory/safe.log" "${safe_mode_checks[@]}"
expect_no_crash "$work_directory/safe.log" "no CPU exception (safe mode)"

echo "== 24. Recovery boot entry (busybox shell on the framebuffer console, PS/2 keyboard input)"
report_checks "$work_directory/recovery.log" "${recovery_checks[@]}"
expect_no_crash "$work_directory/recovery.log" "no CPU exception (recovery)"

echo "== 25. Machine check (QEMU mce injection: banks enabled at boot, an uncorrected error panics with the bank report)"
report_checks "$work_directory/machine_check.log" "${machine_check_checks[@]}"

echo "== 26. Installer (GPT, FAT32 ESP with Limine, ext4 root; boot from the disk alone with root=PARTUUID=; virtio-blk and NVMe)"
if [ "$install_test_available" -ne 1 ]; then
    report FAIL "installer test ISO build (make iso-install-test)"
    tail -5 "$work_directory/install_build.log"
elif [ "$uefi_variables_available" -ne 1 ]; then
    echo "  SKIP installer: no $UEFI_CODE or $UEFI_VARIABLES_TEMPLATE"
else
    cat "$work_directory/install.report"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/install.report")))
fi

echo "== 27. GPU suite (ocarina.self_test=gpu: virtio-gpu, idle virtio-gpu FLR, edu MSI/DMA, ivshmem BAR, VT-d and AMD-Vi present; docs/drivers/gpu-testing.md)"
if [ "$gpu_self_test_available" -ne 1 ]; then
    report FAIL "GPU self-test ISO build (make iso-gpu-self-test)"
    tail -5 "$work_directory/gpu_build.log"
else
    cat "$work_directory/gpu.report"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/gpu.report")))
fi
echo "== 28. Storage (QEMU: mounted USB disk unplugged and its slot reused)"
cat "$work_directory/storage.report"
failures=$((failures + $(grep -c '^  FAIL' "$work_directory/storage.report")))

echo "== 29. Wayland client (upstream libwayland client on the compositor: /dev/fb0, then KMS on virtio-gpu)"
if [ "$wayland_test_available" -ne 1 ]; then
    report FAIL "Wayland test ISO build (make iso-wayland-test)"
    tail -5 "$work_directory/wayland_build.log"
else
    report_checks "$work_directory/wayland.log" "${wayland_checks[@]}"
    expect_idle_frames "$work_directory/wayland.log" "fbdev: no repaint while the desktop is idle"
    expect_no_crash "$work_directory/wayland.log" "no CPU exception (Wayland)"
    report_checks "$work_directory/wayland_kms.log" "${wayland_kms_checks[@]}"
    expect_idle_frames "$work_directory/wayland_kms.log" "KMS: page flips only on damage, none while the desktop is idle"
    expect_varied_screen "$work_directory/wayland_kms.ppm" "KMS: the scanout shows the drawn desktop (QMP screendump)"
    expect_no_crash "$work_directory/wayland_kms.log" "no CPU exception (Wayland on KMS)"
fi

echo "== 30. System sleep (q35, 4 CPUs: S3 and s2idle woken by the RTC alarm, QMP, a USB key and the power button)"
cat "$work_directory/sleep.report"
failures=$((failures + $(grep -c '^  FAIL' "$work_directory/sleep.report")))
echo "== 31. USB audio (QEMU usb-audio UAC1 multi=on, usb-redir UAC2 headset and UAC1 microphone, unplug while streaming)"
cat "$work_directory/usb_audio.report"
failures=$((failures + $(grep -c '^  FAIL' "$work_directory/usb_audio.report")))

echo "== 32. USB webcams (usb-redir UVC cameras: isochronous, bulk, malformed; V4L2 streaming, unplug while streaming)"
cat "$work_directory/webcam.report"
failures=$((failures + $(grep -c '^  FAIL' "$work_directory/webcam.report")))

block_steps=(
    "33|block_queue|Block queues (QEMU -smp 4: NCQ SATA, non-NCQ SATA, per-CPU NVMe queues; concurrent I/O, NCQ error, timeouts)"
    "34|block_power_cut|Block power cut (SIGKILL while NCQ SATA and NVMe write; flushed data before every commit record)"
    "35|sata_hotplug|SATA hot-plug (a mounted disk deleted and rescanned through sysfs; old handles get EIO)"
    "36|disk_health|Disk health (SMART through SG_IO and HDIO_DRIVE_CMD, the NVMe health log through NVME_IOCTL_ADMIN_CMD)"
)
for step in "${block_steps[@]}"; do
    IFS='|' read -r number report title <<<"$step"
    echo "== $number. $title"
    if [ "$block_test_available" -ne 1 ]; then
        report FAIL "block test ISO build (make iso-block-test)"
        continue
    fi
    cat "$work_directory/$report.report"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/$report.report")))
done
[ "$block_test_available" -eq 1 ] || tail -5 "$work_directory/block_build.log"

echo "== 37. Bluetooth (Linux net/bluetooth, two BlueZ btvirt controllers on hci_vhci; docs/drivers/bluetooth.md)"
if [ "$linux_compatibility_available" -eq 1 ]; then
    cat "$work_directory/bluetooth.report"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/bluetooth.report")))
else
    echo "  SKIP Bluetooth (run make linux-compatibility-fetch first)"
fi

echo "== 38. Setup wizard end to end (every page by keyboard, install onto an empty disk, boot it with the answers; docs/desktop/setup-wizard.md#end-to-end-test)"
if [ "$uefi_variables_available" -ne 1 ]; then
    echo "  SKIP setup wizard: no $UEFI_CODE or $UEFI_VARIABLES_TEMPLATE"
else
    cat "$work_directory/setup_install.report"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/setup_install.report")))
fi

echo
report_stuck_processes "$work_directory"
echo "Finished in $((SECONDS - started_at)) s"
if [ "$failures" -eq 0 ]; then echo "ALL TESTS PASSED"; else echo "$failures TEST(S) FAILED"; fi
exit $((failures > 0))
