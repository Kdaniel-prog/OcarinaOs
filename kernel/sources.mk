# ── Kernel sources ────────────────────────────────────────────────────────────

C_SRCS  := kernel/core/main.c kernel/core/kernel_services.c kernel/core/stack_protector.c kernel/power/system_power.c \
            kernel/core/boot_parameters.c kernel/core/log.c kernel/core/console.c kernel/core/panic.c kernel/core/kexec.c \
            kernel/core/kernel_symbols.c \
            kernel/hal/platform/serial.c \
            kernel/drivers/gpu/fb.c \
            kernel/drivers/gpu/gfx.c \
            kernel/drivers/gpu/bga.c \
            kernel/hal/bus/pci.c \
            kernel/hal/bus/pci_bus.c \
            kernel/hal/bus/virtio.c \
            kernel/drivers/gpu/virtio/virtio_gpu.c \
            kernel/drivers/gpu/gpu_identification.c \
            kernel/drivers/gpu/gpu_self_test.c \
            kernel/drivers/gpu/gpu_synthetic_test.c \
            kernel/drm/drm.c \
            kernel/drm/drm_gem.c \
            kernel/drm/drm_mode.c \
            kernel/drm/drm_firmware.c \
            kernel/drm/drm_virtgpu.c \
            kernel/drivers/gpu/font_atlas.c \
            kernel/drivers/input/kbd.c \
            kernel/drivers/input/kbd_layout.c \
            kernel/drivers/input/mouse.c \
            kernel/drivers/usb/xhci.c \
            kernel/drivers/usb/usb.c \
            kernel/drivers/usb/usb_bus.c \
            kernel/drivers/usb/usb_hid.c \
            kernel/drivers/usb/usb_hub.c \
            kernel/drivers/usb/usb_storage.c \
            kernel/drivers/usb/usb_stream.c \
            kernel/drivers/usb/usb_stream_self_test.c \
            kernel/drivers/usb/hid_report.c \
            kernel/drivers/input/evdev.c \
            kernel/hal/platform/firmware.c \
            kernel/hal/platform/limine_requests.c \
            kernel/hal/platform/acpi.c \
            kernel/hal/platform/acpi_interpreter.c \
            kernel/hal/platform/acpi_pci_routing.c \
            kernel/hal/platform/acpi_bus.c kernel/drivers/i2c/i2c_core.c kernel/drivers/i2c/i2c_hid.c kernel/drivers/i2c/i2c_acpi.c kernel/drivers/i2c/designware.c kernel/drivers/i2c/intel_lpss.c \
            kernel/hal/platform/acpi_embedded_controller.c \
            kernel/hal/platform/acpi_events.c \
            kernel/hal/platform/acpi_power_supply.c \
            kernel/hal/platform/acpi_video.c \
            kernel/hal/platform/acpi_power.c \
            kernel/hal/platform/acpi_processor.c \
            kernel/hal/cpu/cpu_idle.c \
            kernel/hal/platform/cpu_frequency.c \
            kernel/hal/platform/cpu_frequency_drivers.c \
            kernel/hal/platform/thermal.c \
            kernel/hal/cpu/thermal_throttle.c \
            kernel/hal/platform/io_apic.c \
            kernel/hal/platform/system_timer.c \
            kernel/hal/platform/hpet.c \
            kernel/hal/platform/rtc.c \
            kernel/hal/cpu/cpu.c \
            kernel/hal/cpu/local_apic.c \
            kernel/hal/cpu/smp.c \
            kernel/hal/cpu/tlb.c \
            kernel/hal/cpu/idt.c \
            kernel/hal/cpu/nmi.c kernel/hal/cpu/machine_check.c \
            kernel/hal/cpu/exception_table.c \
            kernel/hal/platform/pit.c \
            kernel/hal/cpu/gdt.c \
            kernel/drivers/wifi/wifi.c \
            kernel/drivers/bluetooth/bluetooth.c \
            kernel/drivers/network/network_driver.c \
            kernel/drivers/audio/sound_card.c \
            kernel/drivers/audio/sound_pcm.c \
            kernel/drivers/audio/sound_control.c \
            kernel/drivers/audio/sound_timer.c \
            kernel/drivers/audio/virtio_sound.c \
            kernel/drivers/audio/hda.c kernel/drivers/audio/hda_route.c \
            kernel/drivers/storage/ata.c \
            kernel/drivers/storage/ahci.c \
            kernel/drivers/storage/nvme.c \
            kernel/drivers/storage/virtio_block.c \
            kernel/block/block.c \
            kernel/block/partition.c \
            kernel/block/block_sysfs.c \
            kernel/lib/crc32.c \
            kernel/lib/format.c \
            kernel/lib/id_table.c \
            kernel/lib/range_allocator.c \
            kernel/lib/chacha20.c \
            kernel/lib/blake2s.c \
            kernel/lib/random.c \
            kernel/lib/text.c \
            kernel/device/device.c \
            kernel/power/device_cycle.c kernel/power/device_power.c \
            kernel/device/uevent.c \
            kernel/device/cpu.c \
            kernel/lib/memory.c \
            kernel/lib/balanced_tree.c \
            kernel/lib/range_tree.c \
            kernel/lib/unicode.c \
            kernel/mm/dma.c \
            kernel/mm/reclaim.c kernel/mm/page_owner.c kernel/mm/overcommit.c kernel/mm/pressure.c \
            kernel/mm/swap.c kernel/mm/swap_disk.c kernel/mm/zram.c kernel/lib/lz4.c \
            kernel/mm/pmm.c \
            kernel/mm/vmm.c \
            kernel/mm/kernel_stack.c \
            kernel/mm/user_memory.c \
            kernel/mm/page_runs.c \
            kernel/sched/sched.c \
            kernel/sched/pressure_group.c \
            kernel/sched/process.c \
            kernel/sched/timer.c \
            kernel/sched/utilization.c \
            kernel/sched/kernel_lock.c \
            kernel/compatibility/linux/elf_loader.c \
            kernel/compatibility/linux/fd.c \
            kernel/compatibility/linux/process_files.c kernel/compatibility/linux/process_filesystem.c kernel/compatibility/linux/process_information.c kernel/compatibility/linux/accounting.c kernel/compatibility/linux/system_statistics.c kernel/compatibility/linux/terminal.c kernel/compatibility/linux/pseudoterminal.c \
            kernel/compatibility/linux/namespace.c kernel/compatibility/linux/uts_namespace.c kernel/compatibility/linux/ipc_namespace.c kernel/compatibility/linux/user_counts.c \
            kernel/compatibility/linux/memory_reclaim.c kernel/compatibility/linux/out_of_memory.c \
            kernel/compatibility/linux/file_lock.c \
            kernel/compatibility/linux/pipe.c \
            kernel/compatibility/linux/syscall.c \
            kernel/compatibility/linux/address_space.c \
            kernel/compatibility/linux/event_syscalls.c \
            kernel/compatibility/linux/inotify.c \
            kernel/compatibility/linux/filesystem_syscalls.c \
            kernel/compatibility/linux/exec.c \
            kernel/compatibility/linux/file_syscalls.c \
            kernel/compatibility/linux/futex.c \
            kernel/compatibility/linux/futex_priority_inheritance.c \
            kernel/compatibility/linux/ntsync.c \
            kernel/compatibility/linux/filesystem_information.c \
            kernel/compatibility/linux/cgroup.c \
            kernel/compatibility/linux/cgroup_filesystem.c \
            kernel/compatibility/linux/cgroup_controllers.c \
            kernel/compatibility/linux/cgroup_io.c \
            kernel/compatibility/linux/cgroup_memory.c \
            kernel/compatibility/linux/cgroup_cpuset.c \
            kernel/compatibility/linux/io_uring.c \
            kernel/compatibility/linux/io_uring_operations.c \
            kernel/compatibility/linux/io_uring_resources.c \
            kernel/compatibility/linux/io_uring_submit.c \
            kernel/compatibility/linux/memory_syscalls.c \
            kernel/compatibility/linux/poll_syscalls.c \
            kernel/compatibility/linux/process_syscalls.c \
            kernel/compatibility/linux/credentials.c \
            kernel/compatibility/linux/credential_syscalls.c \
            kernel/compatibility/linux/file_permissions.c \
            kernel/compatibility/linux/signal.c \
            kernel/compatibility/linux/umip.c \
            kernel/compatibility/linux/socket_syscalls.c \
            kernel/compatibility/linux/inet_socket.c \
            kernel/compatibility/linux/netlink_socket.c kernel/compatibility/linux/rtnetlink_ipv6.c kernel/compatibility/linux/generic_netlink.c kernel/compatibility/linux/firewall_netlink.c kernel/compatibility/linux/packet_socket.c \
            kernel/compatibility/linux/tcp_socket.c \
            kernel/compatibility/linux/network_ioctl.c \
            kernel/compatibility/linux/system_syscalls.c \
            kernel/compatibility/linux/kmsg.c \
            kernel/compatibility/linux/reboot_syscalls.c \
            kernel/compatibility/linux/task.c \
            kernel/compatibility/linux/time.c \
            kernel/compatibility/linux/scheduler_syscalls.c \
            kernel/compatibility/linux/wait.c \
            kernel/compatibility/linux/unix_socket.c \
            kernel/compatibility/windows/pe_loader.c \
            kernel/compatibility/windows/handle.c \
            kernel/compatibility/windows/nt_syscall.c \
            kernel/vfs/vfs.c \
            kernel/vfs/dentry.c \
            kernel/vfs/notify.c \
            kernel/vfs/ramfs.c \
            kernel/vfs/devfs.c \
            kernel/vfs/procfs.c \
            kernel/vfs/sysfs.c \
            kernel/vfs/disk_mount.c \
            kernel/vfs/root_mount.c \
            kernel/vfs/block_device_files.c \
            kernel/vfs/ext2.c \
            kernel/vfs/fat.c \
            kernel/vfs/exfat.c \
            kernel/vfs/ntfs.c \
            kernel/vfs/node_hash.c \
            kernel/vfs/cluster_cache.c \
            kernel/vfs/page_cache.c \
            kernel/vfs/pstore.c \
            kernel/vfs/pstore_efi.c kernel/vfs/pstore_erst.c \
            kernel/vfs/pstore_ram.c \
            kernel/clipboard/clipboard.c \
            kernel/compatibility/macos/macho_loader.c \
            kernel/compatibility/macos/mach_syscall.c \
            kernel/mm/heap.c \
            kernel/mm/memory_report.c \
            kernel/boot/boot_flow.c \
            kernel/net/core/net.c \
            kernel/net/core/network_interface.c \
            kernel/net/core/network_device.c \
            kernel/net/core/network_random.c \
            kernel/net/core/network_timer.c \
            kernel/net/core/packet.c \
            kernel/net/core/neighbour.c \
            kernel/net/core/ipv4.c \
            kernel/net/core/icmp.c \
            kernel/net/core/raw.c \
            kernel/net/core/route.c \
            kernel/net/core/dhcp.c \
            kernel/net/core/reassembly.c \
            kernel/net/core/ip.c \
            kernel/net/core/ipv6.c \
            kernel/net/core/icmpv6.c \
            kernel/net/core/ndp.c \
            kernel/net/core/addrconf.c \
            kernel/net/core/ipv6_route.c \
            kernel/net/core/resolver.c \
            kernel/net/core/dhcpv6.c \
            kernel/net/core/network_procfs.c \
            kernel/net/core/conntrack.c \
            kernel/net/core/firewall.c \
            kernel/net/udp/udp.c \
            kernel/net/tcp/tcp.c \
            kernel/net/tcp/tcp_cubic.c \
            kernel/net/tcp/tcp_ranges.c \
            kernel/drivers/network/e1000.c \
            kernel/drivers/network/virtio_net.c \
            kernel/drivers/network/rtl8139.c \
            kernel/drivers/network/e1000e.c \
            kernel/drivers/network/e1000e_phy.c \
            kernel/drivers/network/e1000e_pch.c \
            kernel/drivers/network/igc.c \
            kernel/drivers/network/r8169.c \
            kernel/wayland/wayland.c

# uACPI 7.0.0 (MIT, vendored unchanged): the AML interpreter behind kernel/hal/platform/acpi_interpreter.c (docs/drivers/platform.md).
UACPI_SOURCES := $(wildcard third_party/uacpi/source/*.c)

ASM_SRCS := kernel/sched/context_switch.asm \
            kernel/core/kexec_relocate.asm \
            kernel/arch/x86_64/irq.asm \
            kernel/arch/x86_64/smp_entry.asm \
            kernel/arch/x86_64/syscall.asm \
            kernel/arch/x86_64/user_copy.asm

# -- Linux driver compatibility layer (phase H7, see docs/drivers/linux-driver-compatibility.md) --

LINUX_COMPATIBILITY_DIRECTORY := kernel/driver_compatibility/linux
LINUX_COMPATIBILITY_LIBRARY   := $(LINUX_COMPATIBILITY_DIRECTORY)/linux_compatibility.a
# The default kernel links only the bridge's archive; nothing pulls it in until the opt-in build adds the shim.
LINUX_COMPATIBILITY_OBJECTS := $(LINUX_COMPATIBILITY_DIRECTORY)/kernel_bridge.o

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
