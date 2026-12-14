#!/usr/bin/env bash
# OcarinaOs smoke tests: clean parallel build, then every QEMU boot in parallel, each stopping as soon as its lines appear (docs/testing.md).
set -u
cd "$(dirname "$0")/../.."
source tools/test/boot_helpers.sh

WARNING_LIMIT=0          # ratchet: lower it whenever warnings are fixed, never raise it
BOOT_TIMEOUT_SECONDS=480 # upper bound only (a loaded host needs it: step 12 takes 160 s alone); a healthy boot stops after its last expected line
LEAK_TIMEOUT_SECONDS=240 # the step-9 leak test runs 3 rounds of 200 iterations
ABI_TIMEOUT_SECONDS=360  # step 6 echoes 64 MiB through the host over TCG e1000 (about 2 minutes)
STACK_SELF_TEST_TIMEOUT_SECONDS=60   # the guest halts after its self-test, so QEMU always runs until this timeout
QMP_TIMEOUT_SECONDS=60   # a QMP session (link bounce) takes seconds; a stuck socket must not hang the run
FIRMWARE=/usr/share/ovmf/OVMF.fd
PROTECTED_CPU=qemu64,+smep,+smap,+umip,+rdrand,+rdseed   # catches kernel accesses to user memory outside the copy helpers; seeds from RDSEED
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
    "[DHCP] self-test: unicast renewal at T1, renewed, lease expired|DHCP renewal and expiry (scripted server)"
    "[DHCP] eth0 (e1000): IP=10.0.2.15/24 gateway 10.0.2.2|e1000: DHCP lease"
    "[DHCP] eth0 (e1000): INIT-REBOOT, requesting 10.0.2.15|DHCP: link bounce (QMP set_link) re-requests the lease"
    "[DHCP] eth0 (e1000): confirmed, IP=10.0.2.15/24|DHCP: lease confirmed after INIT-REBOOT"
    "[comp] listening on|compositor started"
    "[setup] framebuffer mapped|setup wizard rendering"
)
uefi_checks=(
    "[VGPU] VirtIO-GPU ready.|VirtIO-GPU driver"
    "OCARINA-WX-OK|kernel page tables: W^X self-test (UEFI)"
    "[comp] listening on|compositor started (UEFI)"
    "[DRM] /dev/dri/card0 and /dev/dri/renderD128 registered|DRM device nodes"
    "[drm-test] page flip event received|KMS: dumb buffer scanout + page flip"
    "[drm-test] KMS test passed, console restored|KMS: CRTC restored"
    "[drm-test] a second client cannot map or close the first one's buffer, PRIME shares it|DRM: handles and mmap offsets per open file, PRIME across files"
    "[drm-test] only the DRM master modesets, master moves after DROP_MASTER|DRM master: SETCRTC from a non-master is EACCES, SET_MASTER is EBUSY"
    "[drm-test] the master authenticates a GET_MAGIC token once, leases are refused|DRM: GET_MAGIC and AUTH_MAGIC as in Linux, leases EOPNOTSUPP"
    "[drm-test] 64 MiB buffer in scatter-gather runs mapped and written|DRM: 64 MiB buffer object backed by scatter-gather runs"
    "[drm-test] 10000 buffer objects in one file, released on close|DRM: 10000 buffer objects in one file"
)
hardware_checks=(
    "[OcarinaOs] All subsystems ready.|kernel initialization (q35)"
    "[ACPI] MADT: 4 CPUs|ACPI: MADT lists 4 CPUs"
    "[APIC] IOAPIC routing active|IOAPIC replaces the 8259 PIC"
    "[TIMER] tickless: no periodic tick on idle CPUs|one-shot LAPIC timer, no periodic tick when idle"
    "[PCI] ECAM configuration access|PCIe ECAM configuration access (MCFG)"
    "[SMP] 4 CPUs online|SMP: all 4 CPUs started"
    "[xHCI] controller ready|xHCI host controller"
    "[USB] HID keyboard ready|USB HID keyboard"
    "[USB] HID mouse ready|USB HID mouse"
    "[AHCI] sector 0: OCARINA-TEST-DISK-sata|AHCI: SATA disk read"
    "[NVMe] sector 0: OCARINA-TEST-DISK-nvme|NVMe: disk read"
    "[virtio-blk] sector 0: OCARINA-TEST-DISK-virtio|virtio-blk: disk read"
    "[HDA] codec 0 vendor=|HD Audio: codec found"
    "[HDA] playback DMA running|HD Audio: playback DMA"
    "[HDA] capture DMA running|HD Audio: capture DMA"
    "(virtio-net): IP=10.0.2.15|virtio-net: DHCP lease"
    "(rtl8139): IP=10.0.2.15|RTL8139: DHCP lease"
    "(e1000e): IP=10.0.2.15|e1000e: DHCP lease"
)
virgl_checks=(
    "[VGPU] virgl 3D enabled|virgl feature negotiated"
    "[DRM] 3D context 1 created|virgl: CTX_CREATE"
    "[drm-test] virgl fenced execbuffer + transfer passed|virgl: SUBMIT_3D + fence + TRANSFER_TO_HOST_3D"
    "[comp] listening on|compositor started (virgl)"
)
linux_compatibility_checks=(
    "[linux] driver compatibility layer (Linux 6.18 API)|shim started with built-in Linux drivers"
    "[linux] self-test: 64 workqueues ran their work on 64 worker threads|shim: 64 workqueues, each with its own worker thread"
    "[linux] self-test: free_irq during an interrupt storm waited for the sleeping handler|shim: free_irq waits for a sleeping threaded handler in an interrupt storm"
    ": bound to driver virtio-pci|Linux virtio-pci probed the device"
    ": bound to driver virtio_rng|Linux virtio-rng probed the virtio device"
    "(1af4:1005) interrupt: INTx|Linux virtio-pci handler runs on the device interrupt (INTx)"
    "registered, read 16 random bytes|random bytes read through the Linux driver"
)
wifi_checks=(
    "[linux] genetlink: family nl80211 registered|cfg80211 registers nl80211"
    "[linux] genetlink: family MAC80211_HWSIM registered|mac80211_hwsim registers its netlink family"
    "[linux] ieee80211 phy0: Selected rate control algorithm 'minstrel_ht'|mac80211: radio phy0 with minstrel_ht"
    "[linux] ieee80211 phy1: Selected rate control algorithm 'minstrel_ht'|mac80211: radio phy1 with minstrel_ht"
    "[linux] net wlan0: registered|station interface wlan0"
    "[linux] net wlan1: registered|station interface wlan1"
    "(linux) MAC=02:00:00:00:01:00|wlan1 is an interface of the OcarinaOs network stack"
)
abi_checks=(
    "OCARINA-ABI-THREADS-OK|Linux ABI: threads, futex, TLS"
    "OCARINA-ABI-PROCESS-OK|Linux ABI: fork, execve, wait4"
    "OCARINA-ABI-SIGNALS-OK|Linux ABI: signals"
    "OCARINA-ABI-SIGNALS2-OK|Linux ABI: saturated sleep, blocked SIGCHLD, sigqueue values, force_sig, restart marker"
    "OCARINA-ABI-EVENTS-OK|Linux ABI: poll, epoll, eventfd, timerfd, SCM_RIGHTS"
    "OCARINA-ABI-MEMORY-OK|Linux ABI: mmap, mprotect, memfd, brk"
    "OCARINA-ABI-COW-OK|Linux ABI: copy-on-write fork, private file mappings"
    "OCARINA-ABI-TIME-OK|Linux ABI: clock_gettime, nanosleep"
    "OCARINA-ABI-LOCKS-OK|Linux ABI: flock, POSIX and OFD locks"
    "OCARINA-ABI-DURABILITY-OK|Linux ABI: fsync, msync of shared file mappings, unlink and rename while open"
    "OCARINA-ABI-DESCRIPTORS-OK|Linux ABI: close during a blocking read, pread/pwrite, close_range, atomic pipe writes"
    "OCARINA-ABI-EPOLL-OK|Linux ABI: epoll loops, edge-triggered wake-ups, epoll set outliving its creator"
    "OCARINA-ABI-PATHS-OK|Linux ABI: dot names, symlinks and .., rename rules, removed open directory"
    "OCARINA-NET-DHCP-OK|network: DHCP writes resolv.conf (name server, search domain) and the default route"
    "OCARINA-NET-IOCTL-OK|network: SIOCGIF* ioctls, if_nametoindex"
    "OCARINA-NET-ICMP-OK|network: raw-socket ping to 127.0.0.1 and the gateway"
    "OCARINA-NET-UDP-OK|network: UDP loopback, MSG_PEEK/TRUNC, sendmmsg/recvmmsg, ECONNREFUSED"
    "OCARINA-NET-DNS-OK|network: glibc getaddrinfo through a local DNS responder"
    "OCARINA-NET-TCP-OK|network: TCP loopback, 5% loss, half-close, refused connect, 64 MiB host echo"
    "OCARINA-NET-CLOCK-OK|network time: clock_settime, settimeofday, adjtimex, clock_adjtime"
    "OCARINA-NET-NETLINK-OK|network: AF_NETLINK route dumps (getifaddrs, if_nameindex) and RTM_NEWADDR notifications"
    "OCARINA-BUSYBOX-PING-OK|network: busybox ping 10.0.2.2"
    "OCARINA-ABI-USER-MEMORY-OK|Linux ABI: bad user pointers return EFAULT"
    "OCARINA-ABI-HARDENING-OK|Linux ABI: hostile registers, TLS, clone flags, mmap at 0, bad ELF entry"
    "OCARINA-ABI-RANDOM-OK|Linux ABI: /dev/urandom chi-square, getrandom, AT_RANDOM differs after exec"
    "OCARINA-ABI-ASLR-OK|Linux ABI: five bases differ per exec, ADDR_NO_RANDOMIZE fixes them"
    "OCARINA-ABI-EXIT-OK|Linux ABI: bad clear_child_tid at exit, robust mutex owner death"
    "OCARINA-ABI-IOVEC-OK|Linux ABI: iovec, msghdr and cmsg read once, IOV_MAX and cmsg_len limits"
    "[RANDOM] generator seeded with 256 bits of entropy|random generator seeded from RDSEED"
    "[CPU] SMEP SMAP UMIP on|CPU: SMEP, SMAP and UMIP enabled"
    "OCARINA-EXT4-SYMLINK-OK|ext4: read through a symlink"
    "OCARINA-FAT32-READ-OK|FAT32: read a long-name file"
    "OCARINA-FAT-WRITE-OK|FAT32: write and read back"
    "OCARINA-BUSYBOX-OK|busybox sh runs"
    "OCARINA-DMESG-OK|busybox dmesg (syslog(2)) shows the timestamped boot log"
    "OCARINA-KMSG-READ-OK|/dev/kmsg returns the first record in the Linux format"
    "OCARINA-KMSG-WRITE-OK|a /dev/kmsg write lands in the kernel log with the user facility"
)
leak_checks=(
    "OCARINA-LEAK-TEST-OK|no leak after 200 rounds of fork/exec, threads, pipes, sockets, TCP and UDP on loopback, mmap, files, file locks, DRM buffers, threads racing on one DRM file"
)
scheduler_checks=(
    "[SMP] 4 CPUs online|SMP: 4 CPUs schedule threads"
    "[SCHED] self-test: interrupt flag kept per thread|no interrupt-flag leak across context switches"
    "OCARINA-SCHED-PARALLEL-OK|threads run on several CPUs at once (sched_getcpu)"
    "OCARINA-SCHED-AFFINITY-OK|sched_setaffinity / sched_getaffinity"
    "OCARINA-SCHED-NICE-OK|EEVDF nice weights share one CPU"
    "OCARINA-SCHED-SLEEP-OK|nanosleep(1 ms): no early wake, median under 2 ms"
    "OCARINA-SCHED-REALTIME-OK|CLOCK_REALTIME from the CMOS clock"
    "OCARINA-SCHED-TEARDOWN-OK|fork/exec/exit storm of multithreaded children on 4 CPUs, two execs at once, no leak"
    "OCARINA-SCHED-SHOOTDOWN-OK|mprotect TLB shootdown storm while threads wake each other"
    "OCARINA-SCHED-FUTEX-OK|4 threads on one FUTEX_WAKE_OP word, op encoding, CMP_REQUEUE counts"
)
drm_stress_checks=(
    "OCARINA-DRM-STRESS-OK|DRM: 4 threads on 4 CPUs race GEM_CLOSE, mmap and buffer churn on one file"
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
    "[USB-storage] sector 1 write verified|USB mass storage: write through the block layer"
    "USB HID 0627:0001 abs 0=0..32767, 1=0..32767|usb-tablet: own evdev node with EV_ABS ranges"
    "[ALSA] card 0: HDA Intel, playback, capture|ALSA: HDA card with playback and capture"
    "[alsa-test] control:|ALSA control: elements, volume write/read, dB TLV"
    "[alsa-test] playback:|ALSA PCM: WRITEI + DRAIN on period interrupts"
    "[alsa-test] timer:|ALSA timer: system timer tick read after poll"
    "[alsa-test] all checks passed|ALSA raw-ioctl test (HDA)"
    "[USB-storage] sdb removed|USB hot-unplug: block device unregistered"
    "[evdev] /dev/input/event2 removed|USB hot-unplug: evdev node removed"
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
    "OCARINA-NTFS-READ-OK|NTFS: resident file"
    "OCARINA-NTFS-DIRECTORY-OK|NTFS: index listing, read-only"
    "OCARINA-NTFS-LARGE-FILE-OK|NTFS: non-resident file"
    "OCARINA-FAT-RENAME-UNLINK-OK|FAT: rename over an existing file, unlink while open"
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
safe_mode_checks=(
    "[BOOT] command line: nosmp nomodeset noshim|safe entry passes its command line"
    "[SMP] disabled by command line|nosmp: application processors stay halted"
    "[GPU] nomodeset|nomodeset: no GPU driver, firmware framebuffer"
    "[linux] driver compatibility layer disabled by command line|noshim: Linux driver layer off"
    "[setup] framebuffer mapped|setup wizard renders on the firmware framebuffer"
)
SAFE_MODE_ENTRY=2   # second entry of boot/limine.conf
RECOVERY_ENTRY=3    # third entry
recovery_checks=(
    "[BOOT] recovery shell: /boot/sh|recovery entry starts the busybox shell on the console"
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

PANIC_BACKGROUND_COLOR="43 0 0"   # PANIC_BACKGROUND_COLOR in kernel/core/panic.c, as red green blue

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
VENUS_DEVICE="virtio-vga-gl,blob=true,hostmem=1G,venus=true"

write_expected_lines() {  # write_expected_lines <file> <checks...>
    local file="$1"; shift
    : >"$file"
    for check in "$@"; do printf '%s\n' "${check%%|*}" >>"$file"; done
}

report_checks() {         # report_checks <log> <checks...>
    local log="$1"; shift
    for check in "$@"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
}

expect_pattern() {        # expect_pattern <log> <extended regular expression> <test name>
    if grep -qE -- "$2" "$1" 2>/dev/null; then report PASS "$3"; else report FAIL "$3"; fi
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

# qmp_when_ready <log> <QMP socket> <ready line> <command>...: once the line is logged, sends each QMP command
# (JSON text); a number instead of a command waits that many seconds.
qmp_when_ready() {
    local log="$1" socket="$2" ready="$3"; shift 3
    local deadline=$((SECONDS + BOOT_TIMEOUT_SECONDS))
    until grep -qF -- "$ready" "$log" 2>/dev/null; do
        [ "$SECONDS" -lt "$deadline" ] && ! grep -qE '\[EXCEPTION\]|PANIC' "$log" 2>/dev/null || return 0
        sleep "$POLL_INTERVAL_SECONDS"
    done
    run_bounded "$log.qmp" "$QMP_TIMEOUT_SECONDS" python3 - "$socket" "$@" <<'PYTHON'
import json, socket, sys, time
connection = socket.socket(socket.AF_UNIX)
connection.connect(sys.argv[1])
stream = connection.makefile("rw")
stream.readline()
for command in ['{"execute": "qmp_capabilities"}'] + sys.argv[2:]:
    if command.isdigit():
        time.sleep(int(command))
        continue
    stream.write(command + "\n")
    stream.flush()
    while "event" in json.loads(stream.readline()): pass   # wait for the reply: QEMU drops queued commands on disconnect
PYTHON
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
    rm -f "$partition"
    unset LD_LIBRARY_PATH
}

# The step-6 disks (glibc test program, busybox, ext4 + FAT32 images) build while the kernel compiles.
run_bounded "$work_directory/disks" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/make_linux_disks.sh "$work_directory" >"$work_directory/disks.log" 2>&1 &
disks_process=$!
run_bounded "$work_directory/memory_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/make_memory_disk.sh "$work_directory" >"$work_directory/memory_disk.log" 2>&1 &
memory_disk_process=$!
run_bounded "$work_directory/scheduler_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/make_scheduler_disk.sh "$work_directory" >"$work_directory/scheduler_disk.log" 2>&1 &
scheduler_disk_process=$!
run_bounded "$work_directory/filesystem_disks" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/make_filesystem_disks.sh "$work_directory" >"$work_directory/filesystem_disks.log" 2>&1 &
filesystem_disks_process=$!
# The step-13 Mesa disk builds in parallel too, and so does the probe for a host QEMU that can run Venus.
run_bounded "$work_directory/mesa_disk" "$DISK_SETUP_TIMEOUT_SECONDS" bash tools/test/make_mesa_disk.sh "$work_directory" >"$work_directory/mesa_disk.log" 2>&1 &
mesa_disk_process=$!
venus_available=0
SDL_VIDEODRIVER=offscreen run_bounded "$work_directory/venus_probe" 5 qemu-system-x86_64 -machine q35 -nodefaults -S -display sdl,gl=on \
    -device "$VENUS_DEVICE" >"$work_directory/venus_probe.log" 2>&1 &
venus_probe_process=$!

echo "== 1. Build"
make clean >/dev/null 2>&1
if make -j"$(nproc)" >"$work_directory/build.log" 2>&1 && make iso >>"$work_directory/build.log" 2>&1 \
    && make boot-entry-iso ENTRY=$SAFE_MODE_ENTRY OUTPUT="$work_directory/safe.iso" >>"$work_directory/build.log" 2>&1 \
    && make boot-entry-iso ENTRY=$RECOVERY_ENTRY OUTPUT="$work_directory/recovery.iso" >>"$work_directory/build.log" 2>&1; then
    report PASS "kernel + userspace + ISO build"
else
    report FAIL "kernel + userspace + ISO build"
    grep -E 'error' "$work_directory/build.log" | head -20
    kill "$disks_process" "$memory_disk_process" "$scheduler_disk_process" "$filesystem_disks_process" 2>/dev/null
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
if [ -f third_party/linux/source/.fetched ]; then
    if make -j"$(nproc)" linux-compatibility-iso >"$work_directory/linux_build.log" 2>&1; then
        report PASS "Linux 6.18 virtio drivers and Wi-Fi stack build against the shim"
        linux_compatibility_available=1
        if make -j"$(nproc)" linux-compatibility-wifi-drivers >"$work_directory/wifi_drivers.log" 2>&1; then
            report PASS "iwlwifi, rtw88, rtw89 and mt76 build against the shim (not linked yet)"
        else
            report FAIL "iwlwifi, rtw88, rtw89 and mt76 build against the shim (not linked yet)"
            grep -E 'error' "$work_directory/wifi_drivers.log" | head -20
        fi
    else
        report FAIL "Linux 6.18 virtio drivers and Wi-Fi stack build against the shim"
        grep -E 'error' "$work_directory/linux_build.log" | head -20
    fi
fi
stack_self_test_available=0
if make iso-stack-self-test >"$work_directory/stack_build.log" 2>&1; then stack_self_test_available=1; fi
faults_self_test_available=0
if make iso-faults-self-test >"$work_directory/faults_build.log" 2>&1; then faults_self_test_available=1; fi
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
write_expected_lines "$work_directory/interrupts.expected" "${interrupt_checks[@]}"
write_expected_lines "$work_directory/virtio_sound.expected" "${virtio_sound_checks[@]}"
virtio_sound_available=0
if qemu-system-x86_64 -device help 2>/dev/null | grep -q '"virtio-sound-pci"'; then virtio_sound_available=1; fi
disks_ready=0
if wait "$disks_process"; then disks_ready=1; fi
memory_disk_ready=0
if wait "$memory_disk_process"; then memory_disk_ready=1; fi
echo "OCARINA-LEAK-TEST-" >"$work_directory/leak.expected"   # stops on OK or FAIL
if [ "$memory_disk_ready" -eq 1 ]; then
    boot_until "$work_directory/leak.log" "$LEAK_TIMEOUT_SECONDS" "$work_directory/leak.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -cdrom ocarina.iso -m 512M -nic none -vga virtio \
        -drive file="$work_directory/memory.img",if=ide,index=0,format=raw &
fi
write_expected_lines "$work_directory/abi.expected" "${abi_checks[@]}"
if [ "$disks_ready" -eq 1 ]; then
    for image in ext4 fat32; do cp --sparse=always "$work_directory/$image.img" "$work_directory/ubsan-$image.img"; done
fi
if [ "$disks_ready" -eq 1 ]; then
    boot_until_panic_screen "$work_directory/panic.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/panic.ppm" -- \
        -machine pc -smp 2 -cdrom ocarina.iso -m 512M -nic none \
        -drive file="$work_directory/panic.img",if=ide,index=0,format=raw &
    boot_until "$work_directory/abi.log" "$ABI_TIMEOUT_SECONDS" "$work_directory/abi.expected" -- \
        -machine pc -cpu "$PROTECTED_CPU" -cdrom ocarina.iso -m 512M \
        -netdev user,id=network0,domainname=ocarina.test,guestfwd=tcp:10.0.2.100:7-cmd:cat -device e1000,netdev=network0 \
        -drive file="$work_directory/ext4.img",if=ide,index=0,format=raw \
        -drive file="$work_directory/fat32.img",if=ide,index=1,format=raw &
fi
scheduler_disk_ready=0
if wait "$scheduler_disk_process"; then scheduler_disk_ready=1; fi
write_expected_lines "$work_directory/scheduler.expected" "${scheduler_checks[@]}"
if [ "$scheduler_disk_ready" -eq 1 ]; then
    EXCLUSIVE=1 boot_until "$work_directory/scheduler.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/scheduler.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 4 -cdrom ocarina.iso -m 512M \
        -drive file="$work_directory/scheduler.img",if=none,id=scheduler0,format=raw -device ide-hd,drive=scheduler0,bus=ide.0 &
    write_expected_lines "$work_directory/drm_stress.expected" "${drm_stress_checks[@]}"
    boot_until "$work_directory/drm_stress.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/drm_stress.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 4 -cdrom ocarina.iso -m 512M -vga virtio \
        -drive file="$work_directory/drm_stress.img",if=none,id=drm_stress0,format=raw -device ide-hd,drive=drm_stress0,bus=ide.0 &
fi
filesystem_disks_ready=0
if wait "$filesystem_disks_process"; then filesystem_disks_ready=1; fi
echo "OCARINA-FILESYSTEM-TEST-DONE" >"$work_directory/filesystem.expected"
if [ "$filesystem_disks_ready" -eq 1 ]; then
    for image in sda nvme vda vdb; do cp --sparse=always "$work_directory/filesystem-$image.img" "$work_directory/ubsan-filesystem-$image.img"; done
fi
if [ "$filesystem_disks_ready" -eq 1 ]; then
    boot_until "$work_directory/filesystem.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/filesystem.expected" -- \
        -machine q35 -cpu "$PROTECTED_CPU" -smp 2 -cdrom ocarina.iso -m 512M -nic none \
        -drive file="$work_directory/filesystem-sda.img",if=none,id=filesystem0,format=raw -device ide-hd,drive=filesystem0,bus=ide.0 \
        -drive file="$work_directory/filesystem-sdb.img",if=none,id=filesystem4,format=raw -device ide-hd,drive=filesystem4,bus=ide.1 \
        -drive file="$work_directory/filesystem-nvme.img",if=none,id=filesystem1,format=raw -device nvme,serial=ocarinafs,drive=filesystem1 \
        -drive file="$work_directory/filesystem-4kn.img",if=none,id=filesystem5,format=raw \
        -device nvme,serial=ocarina4kn,drive=filesystem5,logical_block_size=4096,physical_block_size=4096 \
        -drive file="$work_directory/filesystem-64k.img",if=none,id=filesystem6,format=raw \
        -device nvme,serial=ocarina64k,drive=filesystem6,logical_block_size=65536,physical_block_size=65536 \
        -drive file="$work_directory/filesystem-vda.img",if=none,id=filesystem2,format=raw -device virtio-blk-pci,drive=filesystem2 \
        -drive file="$work_directory/filesystem-vdb.img",if=none,id=filesystem3,format=raw -device virtio-blk-pci,drive=filesystem3 &
fi

write_expected_lines "$work_directory/safe.expected" "${safe_mode_checks[@]}"
boot_until "$work_directory/safe.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/safe.expected" -- \
    -machine q35 -smp 2 -bios "$FIRMWARE" -cdrom "$work_directory/safe.iso" -m 512M -vga virtio -nic none &
# Step 20: once the recovery shell runs, the keyboard types a command into it over QMP.
write_expected_lines "$work_directory/recovery.expected" "${recovery_checks[@]}"
mapfile -t recovery_commands < <(recovery_keystrokes $'cat /proc/version\n')
qmp_when_ready "$work_directory/recovery.log" "$work_directory/recovery-qmp.socket" "[BOOT] recovery shell" 2 "${recovery_commands[@]}" &
boot_until "$work_directory/recovery.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/recovery.expected" -- \
    -machine pc -cdrom "$work_directory/recovery.iso" -m 512M -nic none -qmp unix:"$work_directory/recovery-qmp.socket",server,nowait &
# Step 2 bounces the e1000 link over QMP once DHCP has a lease: the client must re-request it (INIT-REBOOT).
qmp_when_ready "$work_directory/bios.log" "$work_directory/bios-qmp.socket" "[DHCP] eth0 (e1000): IP=" \
    '{"execute": "set_link", "arguments": {"name": "network0", "up": false}}' 2 \
    '{"execute": "set_link", "arguments": {"name": "network0", "up": true}}' &
if [ "$stack_self_test_available" -eq 1 ]; then
    run_bounded "$work_directory/stack" "$STACK_SELF_TEST_TIMEOUT_SECONDS" qemu-system-x86_64 -machine pc -cpu "$PROTECTED_CPU" -m 512M -nic none \
        -cdrom ocarina-stack-self-test.iso -display none -no-reboot -serial file:"$work_directory/stack.log" >/dev/null 2>&1 &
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
boot_until "$work_directory/bios.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/bios.expected" -- \
    -machine pc -cdrom ocarina.iso -m 512M -qmp unix:"$work_directory/bios-qmp.socket",server,nowait \
    -netdev user,id=network0 -device e1000,netdev=network0 &
boot_until "$work_directory/uefi.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/uefi.expected" -- \
    -machine q35 -cpu "$PROTECTED_CPU" -bios "$FIRMWARE" -cdrom ocarina.iso -m 512M -vga virtio &
boot_until "$work_directory/hardware.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/hardware.expected" -- \
    -machine q35 -smp 4 -m 1G -cdrom ocarina.iso \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
    -drive file="$work_directory/nvme.img",if=none,id=nvme0,format=raw -device nvme,serial=ocarina0,drive=nvme0 \
    -drive file="$work_directory/sata.img",if=none,id=sata0,format=raw -device ide-hd,drive=sata0,bus=ide.0 \
    -drive file="$work_directory/virtio.img",if=none,id=virtio0,format=raw -device virtio-blk-pci,drive=virtio0 \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1 -device rtl8139,netdev=network1 \
    -netdev user,id=network2 -device e1000e,netdev=network2 \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 &
# Step 11: every interrupt-driven driver at once; the USB disk and tablet are unplugged over QMP after the ALSA test.
for disk in nvme sata virtio; do truncate -s 64M "$work_directory/interrupts_$disk.img"; done
qmp_when_ready "$work_directory/interrupts.log" "$work_directory/qmp.socket" "[alsa-test] all checks passed" \
    '{"execute": "device_del", "arguments": {"id": "usbdisk"}}' '{"execute": "device_del", "arguments": {"id": "usbtablet"}}' &
boot_until "$work_directory/interrupts.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/interrupts.expected" -- \
    -machine q35 -cpu "$PROTECTED_CPU" -smp 2 -m 1G -cdrom ocarina.iso -qmp unix:"$work_directory/qmp.socket",server,nowait \
    -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0,id=usbtablet \
    -drive file="$work_directory/usb.img",if=none,id=usbdrive,format=raw -device usb-storage,bus=xhci.0,drive=usbdrive,id=usbdisk \
    -drive file="$work_directory/interrupts_nvme.img",if=none,id=nvme0,format=raw -device nvme,serial=ocarina1,drive=nvme0 \
    -drive file="$work_directory/interrupts_sata.img",if=none,id=sata0,format=raw -device ide-hd,drive=sata0,bus=ide.0 \
    -drive file="$work_directory/interrupts_virtio.img",if=none,id=virtio0,format=raw -device virtio-blk-pci,drive=virtio0 \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1 -device rtl8139,netdev=network1 \
    -netdev user,id=network2 -device e1000e,netdev=network2 \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 &
if [ "$virtio_sound_available" -eq 1 ]; then
    boot_until "$work_directory/virtio_sound.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/virtio_sound.expected" -- \
        -machine q35 -m 512M -cdrom ocarina.iso -audiodev none,id=audio0 -device virtio-sound-pci,audiodev=audio0 &
fi
if [ "$virgl_available" -eq 1 ]; then
    # virgl renders with host OpenGL; SDL's offscreen driver provides it headless (WSLg or a desktop session).
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work_directory/virgl.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/virgl.expected" -- \
        -machine q35 -bios "$FIRMWARE" -cdrom ocarina.iso -m 512M -vga none -device virtio-vga-gl -display sdl,gl=on &
fi
if [ "$linux_compatibility_available" -eq 1 ]; then
    boot_until "$work_directory/linux.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/linux.expected" -- \
        -machine q35 -m 512M -cdrom third_party/linux/build/ocarina-linux-compatibility.iso -device virtio-rng-pci &
    boot_until "$work_directory/wifi.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/wifi.expected" -- \
        -machine q35 -m 512M -nic none -cdrom third_party/linux/build/ocarina-linux-compatibility.iso &
fi
wait "$venus_probe_process"
probe_status=$?
if [ "$probe_status" -eq 124 ] || [ "$probe_status" -eq 137 ]; then venus_available=1; fi   # still running when timeout stopped it: QEMU accepted the device
mesa_disk_ready=0
if wait "$mesa_disk_process"; then mesa_disk_ready=1; fi
if [ "$venus_available" -eq 1 ]; then
    mesa_gpu_device=$VENUS_DEVICE
    write_expected_lines "$work_directory/mesa.expected" "${mesa_gl_checks[@]}" "${mesa_venus_checks[@]}"
else
    mesa_gpu_device=virtio-vga-gl,hostmem=256M
    write_expected_lines "$work_directory/mesa.expected" "${mesa_gl_checks[@]}"
fi
if [ "$virgl_available" -eq 1 ] && [ "$mesa_disk_ready" -eq 1 ]; then
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work_directory/mesa.log" "$BOOT_TIMEOUT_SECONDS" "$work_directory/mesa.expected" -- \
        -machine q35 -bios "$FIRMWARE" -cdrom ocarina.iso -m 2G -vga none -device "$mesa_gpu_device" -display sdl,gl=on \
        -drive file="$work_directory/mesa.img",if=none,id=mesa0,format=raw -device ide-hd,drive=mesa0,bus=ide.0 &
fi
ubsan_boots_started=0
if wait "$ubsan_build_process"; then
    if [ "$disks_ready" -eq 1 ]; then
        boot_until "$work_directory/ubsan_abi.log" "$ABI_TIMEOUT_SECONDS" "$work_directory/abi.expected" -- \
            -machine pc -cdrom ubsan/ocarina-ubsan.iso -m 512M \
            -netdev user,id=network0,domainname=ocarina.test,guestfwd=tcp:10.0.2.100:7-cmd:cat -device e1000,netdev=network0 \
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
    grep -a 'OCARINA-ABI-.*FAIL' "$work_directory/abi.log" | sed 's/^/    /'   # names the check that failed
    expect_no_crash "$work_directory/abi.log" "no CPU exception (Linux ABI)"
else
    report FAIL "test disk images (see tools/test/make_linux_disks.sh)"
    tail -5 "$work_directory/disks.log"
fi

echo "== 7. Linux driver compatibility"
if [ "$linux_compatibility_available" -eq 1 ]; then
    report_checks "$work_directory/linux.log" "${linux_compatibility_checks[@]}"
    expect_no_crash "$work_directory/linux.log" "no CPU exception or panic"
else
    echo "  SKIP Linux driver compatibility (run make linux-compatibility-fetch first)"
fi

echo "== 9. Memory leaks (glibc stress program, MemAvailable and heap back to baseline)"
if [ "$memory_disk_ready" -eq 1 ]; then
    report_checks "$work_directory/leak.log" "${leak_checks[@]}"
    expect_no_crash "$work_directory/leak.log" "no CPU exception (leak test)"
    grep -qF "OCARINA-LEAK-TEST-OK" "$work_directory/leak.log" || grep -E 'leak-test|LEAK' "$work_directory/leak.log" | tail -8
else
    report FAIL "leak test disk image (see tools/test/make_memory_disk.sh)"
    tail -5 "$work_directory/memory_disk.log"
fi

echo "== 10. Scheduler + SMP + timers (q35, 4 CPUs, glibc scheduler test)"
if [ "$scheduler_disk_ready" -eq 1 ]; then
    report_checks "$work_directory/scheduler.log" "${scheduler_checks[@]}"
    grep -ao 'OCARINA-SCHED-[A-Z]*-[A-Z]* .*' "$work_directory/scheduler.log" | sed 's/^/        /'
    expect_no_crash "$work_directory/scheduler.log" "no CPU exception (scheduler)"
    report_checks "$work_directory/drm_stress.log" "${drm_stress_checks[@]}"
    grep -ao 'OCARINA-DRM-STRESS-[A-Z]* .*' "$work_directory/drm_stress.log" | sed 's/^/        /'
    expect_no_crash "$work_directory/drm_stress.log" "no CPU exception (DRM stress)"
else
    report FAIL "scheduler test disk (see tools/test/make_scheduler_disk.sh)"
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
    report_checks "$work_directory/filesystem.log" "${filesystem_checks[@]}"
    grep -ao 'OCARINA-[A-Z0-9-]*-FAIL.*' "$work_directory/filesystem.log" | sed 's/^/        /'
    expect_no_crash "$work_directory/filesystem.log" "no CPU exception (filesystems)"
    check_filesystem_images "$work_directory"
else
    report FAIL "filesystem test disks (see tools/test/make_filesystem_disks.sh)"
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
elif [ "$mesa_disk_ready" -ne 1 ]; then
    report FAIL "Mesa test disk (see tools/test/make_mesa_disk.sh)"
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

echo "== 18. Kernel panic diagnostics (sysrq crash: registers, call trace, panic screen)"
if [ "$disks_ready" -eq 1 ]; then
    report_checks "$work_directory/panic.log" "${panic_checks[@]}"
    expect_panic_screen "$work_directory/panic.ppm" "panic report drawn on the framebuffer"
else
    report FAIL "panic test disk (see tools/test/make_linux_disks.sh)"
fi

echo "== 19. Safe mode boot entry (nosmp nomodeset noshim, UEFI, 2 CPUs)"
report_checks "$work_directory/safe.log" "${safe_mode_checks[@]}"
expect_no_crash "$work_directory/safe.log" "no CPU exception (safe mode)"

echo "== 20. Recovery boot entry (busybox shell on the framebuffer console, PS/2 keyboard input)"
report_checks "$work_directory/recovery.log" "${recovery_checks[@]}"
expect_no_crash "$work_directory/recovery.log" "no CPU exception (recovery)"

echo
report_stuck_processes "$work_directory"
echo "Finished in $((SECONDS - started_at)) s"
if [ "$failures" -eq 0 ]; then echo "ALL TESTS PASSED"; else echo "$failures TEST(S) FAILED"; fi
exit $((failures > 0))
