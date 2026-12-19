# ── Kernel sources ────────────────────────────────────────────────────────────

C_SRCS  := kernel/core/main.c kernel/core/kernel_services.c kernel/core/panic/stack_protector.c kernel/power/system_power.c \
            kernel/core/boot_parameters.c kernel/core/log/log.c kernel/core/log/console.c kernel/core/panic/panic.c kernel/core/kexec/kexec.c \
            kernel/core/panic/kernel_symbols.c \
            kernel/hal/platform/serial.c \
            kernel/drivers/gpu/framebuffer/fb.c \
            kernel/drivers/gpu/bga/bga.c \
            kernel/hal/bus/pci.c \
            kernel/hal/bus/pci_bus.c \
            kernel/hal/bus/virtio.c \
            kernel/drivers/gpu/virtio/virtio_gpu.c \
            kernel/drivers/gpu/gpu_identification.c \
            kernel/drivers/gpu/self_test/gpu_self_test.c \
            kernel/drivers/gpu/self_test/gpu_synthetic_test.c \
            kernel/drm/drm.c \
            kernel/drm/gem/drm_gem.c \
            kernel/drm/mode_setting/drm_mode.c \
            kernel/drm/mode_setting/drm_firmware.c \
            kernel/drm/virtio/drm_virtgpu.c \
            kernel/drivers/input/ps2/kbd.c \
            kernel/drivers/input/ps2/kbd_layout.c \
            kernel/drivers/input/ps2/mouse.c \
            kernel/drivers/usb/host/xhci.c \
            kernel/drivers/usb/usb.c \
            kernel/drivers/usb/usb_descriptors.c \
            kernel/drivers/usb/usb_bus.c \
            kernel/drivers/usb/hid/usb_hid.c \
            kernel/drivers/usb/usb_hub.c \
            kernel/drivers/usb/storage/usb_storage.c \
            kernel/drivers/usb/stream/usb_stream.c \
            kernel/drivers/usb/stream/usb_stream_self_test.c \
            kernel/drivers/usb/hid/hid_report.c \
            kernel/drivers/input/evdev/evdev.c \
            kernel/hal/platform/firmware.c \
            kernel/hal/platform/limine/limine_requests.c \
            kernel/hal/platform/acpi/acpi.c \
            kernel/hal/platform/acpi/interpreter/acpi_interpreter.c \
            kernel/hal/platform/acpi/acpi_pci_routing.c \
            kernel/hal/platform/acpi/acpi_bus.c kernel/drivers/i2c/i2c_core.c kernel/drivers/i2c/hid/i2c_hid.c kernel/drivers/i2c/i2c_acpi.c kernel/drivers/i2c/controllers/designware.c kernel/drivers/i2c/controllers/intel_lpss.c \
            kernel/hal/platform/acpi/devices/acpi_embedded_controller.c \
            kernel/hal/platform/acpi/acpi_events.c \
            kernel/hal/platform/acpi/sleep/acpi_sleep.c \
            kernel/hal/platform/acpi/devices/acpi_power_supply.c \
            kernel/hal/platform/acpi/devices/acpi_video.c \
            kernel/hal/platform/acpi/acpi_power.c \
            kernel/hal/platform/acpi/devices/acpi_processor.c \
            kernel/hal/cpu/power/cpu_idle.c \
            kernel/hal/platform/cpu_power/cpu_frequency.c \
            kernel/hal/platform/cpu_power/cpu_frequency_drivers.c \
            kernel/hal/platform/cpu_power/thermal.c \
            kernel/hal/cpu/power/thermal_throttle.c \
            kernel/hal/platform/io_apic.c \
            kernel/hal/platform/time/system_timer.c \
            kernel/hal/platform/time/hpet.c \
            kernel/hal/platform/time/rtc.c \
            kernel/hal/platform/time/rtc_device.c \
            kernel/hal/cpu/cpu.c \
            kernel/hal/cpu/suspend/cpu_state.c \
            kernel/hal/cpu/suspend/cpu_suspend.c \
            kernel/hal/cpu/smp/real_mode_trampoline.c \
            kernel/hal/cpu/interrupts/local_apic.c \
            kernel/hal/cpu/smp/smp.c \
            kernel/hal/cpu/smp/tlb.c \
            kernel/hal/cpu/interrupts/idt.c \
            kernel/hal/cpu/interrupts/nmi.c kernel/hal/cpu/interrupts/machine_check.c \
            kernel/hal/cpu/interrupts/exception_table.c \
            kernel/hal/platform/time/pit.c \
            kernel/hal/cpu/gdt.c \
            kernel/drivers/wifi/wifi.c \
            kernel/drivers/network/network_driver.c \
            kernel/drivers/audio/alsa/sound_card.c \
            kernel/drivers/audio/alsa/sound_format.c \
            kernel/drivers/audio/alsa/sound_pcm.c \
            kernel/drivers/audio/alsa/sound_control.c \
            kernel/drivers/audio/alsa/sound_timer.c \
            kernel/drivers/audio/virtio/virtio_sound.c \
            kernel/drivers/audio/hda/hda.c kernel/drivers/audio/hda/hda_route.c \
            kernel/drivers/audio/usb/usb_audio.c kernel/drivers/audio/usb/usb_audio_descriptors.c \
            kernel/drivers/audio/usb/usb_audio_mixer.c kernel/drivers/audio/usb/usb_audio_stream.c \
            kernel/drivers/camera/uvc/uvc.c kernel/drivers/camera/uvc/uvc_descriptors.c \
            kernel/drivers/camera/uvc/uvc_format.c kernel/drivers/camera/uvc/uvc_stream.c \
            kernel/drivers/camera/video4linux/video_device.c kernel/drivers/camera/video4linux/video_queue.c \
            kernel/drivers/storage/ata/ata.c \
            kernel/drivers/storage/ahci/ahci.c kernel/drivers/storage/ahci/ahci_command.c kernel/drivers/storage/ahci/ahci_error.c \
            kernel/drivers/storage/ahci/ahci_hotplug.c kernel/drivers/storage/ahci/ahci_sysfs.c \
            kernel/drivers/storage/nvme/nvme.c \
            kernel/drivers/storage/virtio/virtio_block.c \
            kernel/block/block.c \
            kernel/block/queue/request_queue.c \
            kernel/block/partition.c \
            kernel/block/block_sysfs.c \
            kernel/lib/checksum/crc32.c \
            kernel/lib/locks/recursive_lock.c \
            kernel/lib/text/format.c \
            kernel/lib/data_structures/id_table.c \
            kernel/lib/data_structures/range_allocator.c \
            kernel/lib/crypto/primitives/chacha20.c \
            kernel/lib/crypto/primitives/blake2s.c \
            kernel/lib/crypto/random.c \
            kernel/lib/text/text.c \
            kernel/device/device.c \
            kernel/power/device_cycle.c kernel/power/sleep/sleep_sysfs.c kernel/power/sleep/system_sleep.c kernel/power/sleep/thread_freezer.c \
            kernel/device/uevent.c \
            kernel/device/cpu.c \
            kernel/lib/memory.c \
            kernel/lib/data_structures/balanced_tree.c \
            kernel/lib/data_structures/range_tree.c \
            kernel/lib/text/unicode.c \
            kernel/mm/physical/dma.c \
            kernel/mm/reclaim/reclaim.c kernel/mm/physical/page_owner.c kernel/mm/reclaim/overcommit.c kernel/mm/reclaim/pressure.c \
            kernel/mm/reclaim/swap/swap.c kernel/mm/reclaim/swap/swap_disk.c kernel/mm/reclaim/swap/zram.c kernel/lib/compression/lz4.c \
            kernel/mm/physical/pmm.c \
            kernel/mm/virtual/vmm.c \
            kernel/mm/virtual/kernel_stack.c \
            kernel/mm/virtual/user_memory.c \
            kernel/mm/physical/page_runs.c \
            kernel/sched/sched.c \
            kernel/sched/pressure_group.c \
            kernel/sched/process.c \
            kernel/sched/timer.c \
            kernel/sched/utilization.c \
            kernel/sched/kernel_lock.c \
            kernel/compatibility/linux/loader/elf_loader.c \
            kernel/compatibility/linux/file/fd.c \
            kernel/compatibility/linux/process/proc/process_files.c kernel/compatibility/linux/process/proc/process_filesystem.c kernel/compatibility/linux/process/proc/process_information.c kernel/compatibility/linux/process/accounting/accounting.c kernel/compatibility/linux/system/system_statistics.c kernel/compatibility/linux/terminal/terminal.c kernel/compatibility/linux/terminal/pseudoterminal/pseudoterminal.c \
            kernel/compatibility/linux/namespace/namespace.c kernel/compatibility/linux/namespace/uts/uts_namespace.c kernel/compatibility/linux/namespace/ipc/ipc_namespace.c kernel/compatibility/linux/process/credentials/user_counts.c \
            kernel/compatibility/linux/memory/reclaim/memory_reclaim.c kernel/compatibility/linux/memory/reclaim/out_of_memory.c \
            kernel/compatibility/linux/file/access/file_lock.c \
            kernel/compatibility/linux/file/pipe/pipe.c \
            kernel/compatibility/linux/syscall.c \
            kernel/compatibility/linux/memory/address_space.c \
            kernel/compatibility/linux/events/event_files/event_syscalls.c \
            kernel/compatibility/linux/signal/signalfd/signalfd.c \
            kernel/compatibility/linux/file/inotify/inotify.c \
            kernel/compatibility/linux/file/filesystem/filesystem_syscalls.c \
            kernel/compatibility/linux/loader/exec.c \
            kernel/compatibility/linux/file/file_syscalls.c \
            kernel/compatibility/linux/synchronization/futex/futex.c \
            kernel/compatibility/linux/synchronization/futex/futex_priority_inheritance.c \
            kernel/compatibility/linux/synchronization/ntsync/ntsync.c \
            kernel/compatibility/linux/file/filesystem/filesystem_information.c \
            kernel/compatibility/linux/cgroup/cgroup.c \
            kernel/compatibility/linux/cgroup/cgroup_filesystem.c \
            kernel/compatibility/linux/cgroup/controllers/cgroup_controllers.c \
            kernel/compatibility/linux/cgroup/controllers/cgroup_io.c \
            kernel/compatibility/linux/cgroup/controllers/cgroup_memory.c \
            kernel/compatibility/linux/cgroup/controllers/cgroup_cpuset.c \
            kernel/compatibility/linux/io_uring/io_uring.c \
            kernel/compatibility/linux/io_uring/io_uring_operations.c \
            kernel/compatibility/linux/io_uring/io_uring_resources.c \
            kernel/compatibility/linux/io_uring/io_uring_submit.c \
            kernel/compatibility/linux/memory/memory_syscalls.c \
            kernel/compatibility/linux/events/poll/poll_syscalls.c \
            kernel/compatibility/linux/process/process_syscalls.c \
            kernel/compatibility/linux/process/credentials/credentials.c \
            kernel/compatibility/linux/process/credentials/credential_syscalls.c \
            kernel/compatibility/linux/file/access/file_permissions.c \
            kernel/compatibility/linux/signal/signal.c \
            kernel/compatibility/linux/system/umip.c \
            kernel/compatibility/linux/network/socket_syscalls.c \
            kernel/compatibility/linux/network/socket_family.c \
            kernel/compatibility/linux/network/inet/inet_socket.c \
            kernel/compatibility/linux/network/netlink/netlink_socket.c kernel/compatibility/linux/network/netlink/rtnetlink_ipv6.c kernel/compatibility/linux/network/netlink/generic_netlink.c kernel/compatibility/linux/network/netlink/firewall_netlink.c kernel/compatibility/linux/network/packet/packet_socket.c \
            kernel/compatibility/linux/network/driver_socket/driver_socket.c \
            kernel/compatibility/linux/network/inet/tcp_socket.c \
            kernel/compatibility/linux/network/network_ioctl.c \
            kernel/compatibility/linux/system/system_syscalls.c \
            kernel/compatibility/linux/system/log/kmsg.c \
            kernel/compatibility/linux/system/reboot/reboot_syscalls.c \
            kernel/compatibility/linux/process/task.c \
            kernel/compatibility/linux/process/process_lock.c \
            kernel/compatibility/linux/system/time/time.c \
            kernel/compatibility/linux/vdso/vdso.c \
            kernel/compatibility/linux/process/scheduler_syscalls.c \
            kernel/compatibility/linux/process/wait.c \
            kernel/compatibility/linux/network/unix/unix_socket.c \
            kernel/compatibility/windows/loader/pe_loader.c \
            kernel/compatibility/windows/handle.c \
            kernel/compatibility/windows/nt_syscall.c \
            kernel/vfs/vfs.c \
            kernel/vfs/vfs_lock.c \
            kernel/vfs/cache/dentry.c \
            kernel/vfs/notify.c \
            kernel/vfs/pseudo_filesystems/ramfs/ramfs.c \
            kernel/vfs/pseudo_filesystems/ramfs/boot_archive.c \
            kernel/vfs/pseudo_filesystems/devfs/devfs.c \
            kernel/vfs/pseudo_filesystems/procfs/procfs.c \
            kernel/vfs/pseudo_filesystems/sysfs/sysfs.c \
            kernel/vfs/mount/disk_mount.c \
            kernel/vfs/mount/root_mount.c \
            kernel/vfs/block_device/block_device_files.c \
            kernel/vfs/block_device/block_passthrough.c \
            kernel/vfs/disk_filesystems/ext4/ext2.c \
            kernel/vfs/disk_filesystems/fat/fat.c \
            kernel/vfs/disk_filesystems/exfat/exfat.c \
            kernel/vfs/disk_filesystems/ntfs/ntfs.c \
            kernel/vfs/cache/node_hash.c \
            kernel/vfs/disk_filesystems/fat/cluster_cache.c \
            kernel/vfs/cache/page_cache.c \
            kernel/vfs/pstore/pstore.c \
            kernel/vfs/pstore/backends/pstore_efi.c kernel/vfs/pstore/backends/pstore_erst.c \
            kernel/vfs/pstore/backends/pstore_ram.c \
            kernel/clipboard/clipboard.c \
            kernel/compatibility/macos/loader/macho_loader.c \
            kernel/compatibility/macos/mach_syscall.c \
            kernel/mm/heap/heap.c \
            kernel/mm/heap/memory_report.c \
            kernel/net/core/net.c \
            kernel/net/core/network_interface.c \
            kernel/net/core/network_device.c \
            kernel/net/core/network_random.c \
            kernel/net/core/network_lock.c \
            kernel/net/core/network_timer.c \
            kernel/net/core/packet.c \
            kernel/net/core/neighbour/neighbour.c \
            kernel/net/ipv4/ipv4.c \
            kernel/net/ipv4/icmp/icmp.c \
            kernel/net/ip/raw.c \
            kernel/net/ip/route.c \
            kernel/net/ipv4/dhcp/dhcp.c \
            kernel/net/ip/reassembly.c \
            kernel/net/ip/ip.c \
            kernel/net/ipv6/ipv6.c \
            kernel/net/ipv6/icmpv6/icmpv6.c \
            kernel/net/ipv6/icmpv6/ndp.c \
            kernel/net/ipv6/addrconf/addrconf.c \
            kernel/net/ipv6/ipv6_route.c \
            kernel/net/dns/resolver.c \
            kernel/net/ipv6/dhcpv6/dhcpv6.c \
            kernel/net/core/network_procfs.c \
            kernel/net/filter/conntrack/conntrack.c \
            kernel/net/filter/firewall.c \
            kernel/net/udp/udp.c \
            kernel/net/tcp/tcp.c \
            kernel/net/tcp/congestion/tcp_cubic.c \
            kernel/net/tcp/tcp_ranges.c \
            kernel/net/tcp/recovery/tcp_rack.c \
            kernel/drivers/network/intel/e1000/e1000.c \
            kernel/drivers/network/virtio/virtio_net.c \
            kernel/drivers/network/realtek/rtl8139/rtl8139.c \
            kernel/drivers/network/intel/e1000e/e1000e.c \
            kernel/drivers/network/intel/e1000e/e1000e_phy.c \
            kernel/drivers/network/intel/e1000e/e1000e_pch.c \
            kernel/drivers/network/intel/igc/igc.c \
            kernel/drivers/network/realtek/r8169/r8169.c

# uACPI 7.0.0 (MIT, vendored unchanged): the AML interpreter behind kernel/hal/platform/acpi/interpreter/acpi_interpreter.c (docs/drivers/platform.md).
UACPI_SOURCES := $(wildcard third_party/uacpi/source/*.c)

ASM_SRCS := kernel/sched/context_switch.asm \
            kernel/core/kexec/kexec_relocate.asm \
            kernel/arch/x86_64/irq.asm \
            kernel/arch/x86_64/real_mode_trampoline.asm \
            kernel/arch/x86_64/smp_entry.asm \
            kernel/arch/x86_64/suspend_context.asm \
            kernel/arch/x86_64/syscall.asm \
            kernel/arch/x86_64/user_copy.asm \
            kernel/compatibility/linux/vdso/vdso_image.asm

# -- Linux driver compatibility layer (phase H7, see docs/drivers/linux-driver-compatibility.md) --

LINUX_COMPATIBILITY_DIRECTORY := kernel/driver_compatibility/linux
LINUX_COMPATIBILITY_LIBRARY   := $(LINUX_COMPATIBILITY_DIRECTORY)/linux_compatibility.a
# The default kernel links only the bridge's archive; nothing pulls it in until the opt-in build adds the shim.
LINUX_COMPATIBILITY_OBJECTS := $(addprefix $(LINUX_COMPATIBILITY_DIRECTORY)/, kernel_bridge.o device_bridge.o character_device_bridge.o)

# Linux code needs GNU C and Linux's own code-generation flags (the rest is in upstream/upstream.mk).
LINUX_COMPATIBILITY_BASE_CFLAGS := -std=gnu11 -O2 -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
                                   -fno-pic -fno-pie \
           -mno-80387 -mno-mmx -mno-sse -mno-sse2 -mno-red-zone -mcmodel=kernel -fno-omit-frame-pointer \
           -fno-strict-aliasing -fno-common -fno-delete-null-pointer-checks -fno-strict-overflow \
           -fno-tree-loop-distribute-patterns -D__KERNEL__ $(DEPENDENCY_FLAGS)

ifeq ($(UBSAN),1)
C_SRCS         += kernel/lib/ubsan.c
C_OBJECT_SUFFIX := .ubsan.o
KERNEL         := $(UBSAN_STAGE)/kernel/ocarina.elf
else
C_OBJECT_SUFFIX := .o
KERNEL         := iso/kernel/ocarina.elf
endif

C_OBJS   := $(C_SRCS:.c=$(C_OBJECT_SUFFIX))
UACPI_OBJECTS := $(UACPI_SOURCES:.c=$(C_OBJECT_SUFFIX))
ASM_OBJS := $(ASM_SRCS:.asm=.o)
OBJS     := $(C_OBJS) $(UACPI_OBJECTS) $(ASM_OBJS)

ISO        := ocarina.iso
LIMINE_DIR := tools/limine
