# OcarinaOs Build System

CC      := x86_64-linux-gnu-gcc

# Screen resolution — override at make time: make run SCREEN_W=1920 SCREEN_H=1080
SCREEN_W ?= 1280
SCREEN_H ?= 720

# Heap debugging (red zones, poison on free, halt on double free): make KERNEL_DEBUG_HEAP=1, see docs/memory.md
KERNEL_DEBUG_HEAP ?= 0

# Undefined-behaviour sanitizer (kernel/lib/ubsan.c, docs/testing.md "UBSAN"): make ubsan-iso builds ubsan/ocarina-ubsan.iso.
UBSAN           ?= 0
UBSAN_DIRECTORY := ubsan
UBSAN_STAGE     := $(UBSAN_DIRECTORY)/stage
UBSAN_ISO       := $(UBSAN_DIRECTORY)/ocarina-ubsan.iso
UBSAN_FLAGS     := -fsanitize=undefined -fno-sanitize=vptr

# Each object also writes a .d file listing the headers it includes, so editing a header rebuilds its users.
DEPENDENCY_FLAGS := -MMD -MP

CFLAGS  := -std=c11 -O2 -Wall -Wextra $(DEPENDENCY_FLAGS) \
           -DSCREEN_W=$(SCREEN_W) -DSCREEN_H=$(SCREEN_H) -DHEAP_DEBUG=$(KERNEL_DEBUG_HEAP) \
           -ffreestanding -fstack-protector-strong -mstack-protector-guard=global -ftrivial-auto-var-init=zero \
           -fno-pic -fno-pie \
           -mno-80387 -mno-mmx -mno-sse -mno-sse2 -mno-red-zone \
           -mcmodel=kernel -fno-omit-frame-pointer \
           -Ikernel -Ihal -Ihal/bus -Ihal/cpu -Ihal/display -Ihal/input -Ihal/audio -Ihal/net -Ihal/storage -Ihal/platform \
           -Iinclude -Ikernel/net -Ikernel/net/core -Ikernel/wayland \
           -Ithird_party/uacpi/include -DUACPI_USE_BUILTIN_STRING

LD      := x86_64-linux-gnu-ld
LDFLAGS := -T kernel/linker.ld -nostdlib -static

NASM      := nasm
NASMFLAGS := -f elf64

# ── Kernel sources ────────────────────────────────────────────────────────────

C_SRCS  := kernel/core/main.c kernel/core/kernel_services.c kernel/core/stack_protector.c kernel/core/system_power.c \
            kernel/core/boot_parameters.c kernel/core/log.c kernel/core/console.c kernel/core/panic.c kernel/core/kexec.c \
            kernel/core/kernel_symbols.c \
            hal/platform/serial.c \
            hal/display/fb.c \
            hal/display/gfx.c \
            hal/display/bga.c \
            hal/bus/pci.c \
            hal/bus/pci_bus.c \
            hal/bus/virtio.c \
            hal/display/virtio_gpu.c \
            kernel/drm/drm.c \
            kernel/drm/drm_gem.c \
            kernel/drm/drm_mode.c \
            kernel/drm/drm_virtgpu.c \
            hal/display/font_atlas.c \
            hal/input/kbd.c \
            hal/input/kbd_layout.c \
            hal/input/mouse.c \
            hal/usb/xhci.c \
            hal/usb/usb.c \
            hal/usb/usb_bus.c \
            hal/usb/usb_hid.c \
            hal/usb/usb_hub.c \
            hal/usb/usb_storage.c \
            hal/usb/hid_report.c \
            hal/input/evdev.c \
            hal/platform/firmware.c \
            hal/platform/limine_requests.c \
            hal/platform/acpi.c \
            hal/platform/acpi_interpreter.c \
            hal/platform/acpi_pci_routing.c \
            hal/platform/acpi_bus.c \
            hal/platform/acpi_embedded_controller.c \
            hal/platform/acpi_events.c \
            hal/platform/acpi_power_supply.c \
            hal/platform/acpi_video.c \
            hal/platform/acpi_power.c \
            hal/platform/acpi_processor.c \
            hal/cpu/cpu_idle.c \
            hal/platform/cpu_frequency.c \
            hal/platform/cpu_frequency_drivers.c \
            hal/platform/thermal.c \
            hal/cpu/thermal_throttle.c \
            hal/platform/io_apic.c \
            hal/platform/system_timer.c \
            hal/platform/hpet.c \
            hal/platform/rtc.c \
            hal/cpu/cpu.c \
            hal/cpu/local_apic.c \
            hal/cpu/smp.c \
            hal/cpu/tlb.c \
            hal/cpu/idt.c \
            hal/cpu/nmi.c hal/cpu/machine_check.c \
            hal/cpu/exception_table.c \
            hal/platform/pit.c \
            hal/cpu/gdt.c \
            hal/net/wifi.c \
            hal/net/bluetooth.c \
            hal/net/network_driver.c \
            hal/audio/sound_card.c \
            hal/audio/sound_pcm.c \
            hal/audio/sound_control.c \
            hal/audio/sound_timer.c \
            hal/audio/virtio_sound.c \
            hal/audio/hda.c \
            hal/storage/ata.c \
            hal/storage/ahci.c \
            hal/storage/nvme.c \
            hal/storage/virtio_block.c \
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
            kernel/device/power.c \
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
            kernel/linux/elf_loader.c \
            kernel/linux/fd.c \
            kernel/linux/process_files.c kernel/linux/process_filesystem.c kernel/linux/process_information.c kernel/linux/accounting.c kernel/linux/system_statistics.c kernel/linux/terminal.c kernel/linux/pseudoterminal.c \
            kernel/linux/namespace.c kernel/linux/uts_namespace.c kernel/linux/ipc_namespace.c kernel/linux/user_counts.c \
            kernel/linux/memory_reclaim.c kernel/linux/out_of_memory.c \
            kernel/linux/file_lock.c \
            kernel/linux/pipe.c \
            kernel/linux/syscall.c \
            kernel/linux/address_space.c \
            kernel/linux/event_syscalls.c \
            kernel/linux/inotify.c \
            kernel/linux/filesystem_syscalls.c \
            kernel/linux/exec.c \
            kernel/linux/file_syscalls.c \
            kernel/linux/futex.c \
            kernel/linux/futex_priority_inheritance.c \
            kernel/linux/ntsync.c \
            kernel/linux/filesystem_information.c \
            kernel/linux/cgroup.c \
            kernel/linux/cgroup_filesystem.c \
            kernel/linux/cgroup_controllers.c \
            kernel/linux/cgroup_io.c \
            kernel/linux/cgroup_memory.c \
            kernel/linux/cgroup_cpuset.c \
            kernel/linux/io_uring.c \
            kernel/linux/io_uring_operations.c \
            kernel/linux/io_uring_resources.c \
            kernel/linux/io_uring_submit.c \
            kernel/linux/memory_syscalls.c \
            kernel/linux/poll_syscalls.c \
            kernel/linux/process_syscalls.c \
            kernel/linux/credentials.c \
            kernel/linux/credential_syscalls.c \
            kernel/linux/file_permissions.c \
            kernel/linux/signal.c \
            kernel/linux/umip.c \
            kernel/linux/socket_syscalls.c \
            kernel/linux/inet_socket.c \
            kernel/linux/netlink_socket.c kernel/linux/rtnetlink_ipv6.c kernel/linux/generic_netlink.c kernel/linux/firewall_netlink.c kernel/linux/packet_socket.c \
            kernel/linux/tcp_socket.c \
            kernel/linux/network_ioctl.c \
            kernel/linux/system_syscalls.c \
            kernel/linux/kmsg.c \
            kernel/linux/reboot_syscalls.c \
            kernel/linux/task.c \
            kernel/linux/time.c \
            kernel/linux/scheduler_syscalls.c \
            kernel/linux/wait.c \
            kernel/linux/unix_socket.c \
            kernel/windows/pe_loader.c \
            kernel/windows/handle.c \
            kernel/windows/nt_syscall.c \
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
            kernel/macos/macho_loader.c \
            kernel/macos/mach_syscall.c \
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
            hal/net/e1000.c \
            hal/net/virtio_net.c \
            hal/net/rtl8139.c \
            hal/net/e1000e.c \
            hal/net/igc.c \
            hal/net/r8169.c \
            kernel/wayland/wayland.c

# uACPI 7.0.0 (MIT, vendored unchanged): the AML interpreter behind hal/platform/acpi_interpreter.c (docs/drivers/platform.md).
UACPI_SOURCES := $(wildcard third_party/uacpi/source/*.c)

ASM_SRCS := kernel/sched/context_switch.asm \
            kernel/core/kexec_relocate.asm \
            hal/cpu/irq.asm \
            hal/cpu/smp_entry.asm \
            hal/cpu/syscall.asm \
            hal/cpu/user_copy.asm

# -- Linux driver compatibility layer (phase H7, see docs/drivers/linux-driver-compatibility.md) --

LINUX_COMPATIBILITY_DIRECTORY := kernel/linux_compatibility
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

# ── Userspace ─────────────────────────────────────────────────────────────────

USER_HELLO_ASM  := userspace/hello.asm
USER_HELLO_OBJ  := userspace/hello.o
USER_HELLO_ELF  := userspace/hello

USER_WINTEST_ASM := userspace/wintest.asm
USER_WINTEST_PE  := userspace/wintest.exe

USER_MACTEST_ASM := userspace/mactest.asm
USER_MACTEST_BIN := userspace/mactest

# ── Compositor (Phase M3) ───────────────────────────────────────────────────
# Separate CFLAGS: no kernel-mode restrictions, standard x86-64 user-space model.
UCFLAGS := -std=c11 -O2 -Wall -Wextra $(DEPENDENCY_FLAGS) \
           -ffreestanding -nostdlib -fno-stack-protector \
           -fno-pic -fno-pie \
           -Iuserspace/libc -Iuserspace/compositor

COMP_ASM  := userspace/compositor/start.asm
COMP_C    := userspace/compositor/compositor.c
COMP_OBJS := userspace/compositor/start.o \
             userspace/compositor/compositor.o
COMP_ELF  := userspace/compositor/compositor

SETUP_ASM  := userspace/setup/start.asm
SETUP_ELF  := userspace/setup/setup
SETUP_OBJS := userspace/setup/start.o \
              userspace/setup/setup_wizard_main.o \
              userspace/setup/setup_wizard_draw.o \
              userspace/setup/setup_wizard_icons.o \
              userspace/setup/pages/setup_wizard_welcome.o \
              userspace/setup/pages/setup_wizard_account.o \
              userspace/setup/pages/setup_wizard_keyboard.o \
              userspace/setup/pages/setup_wizard_datetime.o \
              userspace/setup/pages/setup_wizard_sound.o \
              userspace/setup/pages/setup_wizard_done.o

TERM_ASM  := userspace/terminal/start.asm
TERM_C    := userspace/terminal/terminal.c
TERM_OBJS := userspace/terminal/start.o \
             userspace/terminal/terminal.o
TERM_ELF  := userspace/terminal/terminal

DRM_TEST_OBJS := userspace/drm_test/start.o \
                 userspace/drm_test/drm_test.o
DRM_TEST_ELF  := userspace/drm_test/drm_test
ALSA_TEST_OBJS := userspace/alsa_test/start.o \
                  userspace/alsa_test/alsa_test.o
ALSA_TEST_ELF  := userspace/alsa_test/alsa_test
INIT_OBJS := userspace/init/start.o \
             userspace/init/init.o
INIT_ELF  := userspace/init/init

UEVENT_TEST_OBJS := userspace/uevent_test/start.o \
                    userspace/uevent_test/uevent_test.o
UEVENT_TEST_ELF  := userspace/uevent_test/uevent_test

INSTALLER_SOURCES := installer block_file checksum ext4 ext4_files ext4_metadata fat32 gpt runtime tree
INSTALLER_OBJS := userspace/installer/start.o $(addprefix userspace/installer/,$(addsuffix .o,$(INSTALLER_SOURCES)))
INSTALLER_ELF  := userspace/installer/installer

INSTALL_TEST_OBJS := userspace/install_test/start.o userspace/install_test/install_test.o
INSTALL_TEST_ELF  := userspace/install_test/install_test

USERSPACE_C_OBJECTS := $(filter-out %/start.o,$(INSTALL_TEST_OBJS) $(COMP_OBJS) $(SETUP_OBJS) $(TERM_OBJS) $(DRM_TEST_OBJS) $(ALSA_TEST_OBJS) $(INIT_OBJS) $(UEVENT_TEST_OBJS) $(INSTALLER_OBJS))
DEPENDENCY_FILES := $(C_OBJS:.o=.d) $(UACPI_OBJECTS:.o=.d) $(LINUX_COMPATIBILITY_OBJECTS:.o=.d) $(USERSPACE_C_OBJECTS:.o=.d)

.PHONY: all clean iso iso-test iso-crash-test boot-entry-iso iso-install-test iso-install-command-line run run-uefi run-uefi-3d userspace disk test analyze analyze-update ubsan-iso fuzz-smoke fuzz-partition fuzz-ext4 fuzz-fat fuzz-exfat fuzz-ntfs

all: $(KERNEL) userspace

userspace: $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN) $(COMP_ELF) $(SETUP_ELF) $(TERM_ELF) $(DRM_TEST_ELF) $(ALSA_TEST_ELF) $(INIT_ELF) $(UEVENT_TEST_ELF) $(INSTALLER_ELF)

$(USER_HELLO_ELF): $(USER_HELLO_OBJ)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $< -o $@
	@echo "[LD] $@"

$(USER_HELLO_OBJ): $(USER_HELLO_ASM)
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

$(USER_WINTEST_PE): $(USER_WINTEST_ASM)
	$(NASM) -f bin $< -o $@
	@echo "[BIN] $@"

$(USER_MACTEST_BIN): $(USER_MACTEST_ASM)
	$(NASM) -f bin $< -o $@
	@echo "[BIN] $@"

$(COMP_ELF): $(COMP_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(COMP_OBJS) -o $@
	@echo "[LD] $@"

userspace/compositor/start.o: $(COMP_ASM)
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/compositor/compositor.o: $(COMP_C)
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(SETUP_ELF): $(SETUP_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(SETUP_OBJS) -o $@
	@echo "[LD] $@"

userspace/setup/start.o: $(SETUP_ASM)
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

# All setup wizard C files share the same UCFLAGS + include paths
SETUP_UCFLAGS := $(UCFLAGS) -Iuserspace/setup

userspace/setup/%.o: userspace/setup/%.c
	$(CC) $(SETUP_UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

userspace/setup/pages/%.o: userspace/setup/pages/%.c
	@mkdir -p userspace/setup/pages
	$(CC) $(SETUP_UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(TERM_ELF): $(TERM_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(TERM_OBJS) -o $@
	@echo "[LD] $@"

userspace/terminal/start.o: $(TERM_ASM)
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/terminal/terminal.o: $(TERM_C)
	$(CC) $(UCFLAGS) -Iuserspace/terminal -c $< -o $@
	@echo "[CC] $<"

$(DRM_TEST_ELF): $(DRM_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(DRM_TEST_OBJS) -o $@
	@echo "[LD] $@"

userspace/drm_test/start.o: userspace/drm_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/drm_test/drm_test.o: userspace/drm_test/drm_test.c
	$(CC) $(UCFLAGS) -Ikernel/drm -c $< -o $@
	@echo "[CC] $<"

$(ALSA_TEST_ELF): $(ALSA_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(ALSA_TEST_OBJS) -o $@
	@echo "[LD] $@"

userspace/alsa_test/start.o: userspace/alsa_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/alsa_test/alsa_test.o: userspace/alsa_test/alsa_test.c
	$(CC) $(UCFLAGS) -Ihal/audio -c $< -o $@
	@echo "[CC] $<"

$(INIT_ELF): $(INIT_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INIT_OBJS) -o $@
	@echo "[LD] $@"

userspace/init/start.o: userspace/init/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/init/init.o: userspace/init/init.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(INSTALLER_ELF): $(INSTALLER_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INSTALLER_OBJS) -o $@
	@echo "[LD] $@"

userspace/installer/start.o: userspace/installer/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/installer/%.o: userspace/installer/%.c
	$(CC) $(UCFLAGS) -Iuserspace/installer -c $< -o $@
	@echo "[CC] $<"

$(INSTALL_TEST_ELF): $(INSTALL_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INSTALL_TEST_OBJS) -o $@
	@echo "[LD] $@"

userspace/install_test/start.o: userspace/install_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/install_test/install_test.o: userspace/install_test/install_test.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(UEVENT_TEST_ELF): $(UEVENT_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(UEVENT_TEST_OBJS) -o $@
	@echo "[LD] $@"

userspace/uevent_test/start.o: userspace/uevent_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

userspace/uevent_test/uevent_test.o: userspace/uevent_test/uevent_test.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

# ── Kernel ────────────────────────────────────────────────────────────────────

$(KERNEL): $(OBJS) $(LINUX_COMPATIBILITY_LIBRARY) kernel/linker.ld tools/link_kernel.sh
	@mkdir -p $(dir $@)
	bash tools/link_kernel.sh $@ $(LDFLAGS) $(OBJS) $(LINUX_COMPATIBILITY_LIBRARY)
	@echo "[LD] Kernel linked: $@"

$(LINUX_COMPATIBILITY_LIBRARY): $(LINUX_COMPATIBILITY_OBJECTS)
	rm -f $@
	x86_64-linux-gnu-ar rcs $@ $^
	@echo "[AR] $@"

# Allocator accounting tag of each kernel object, by subsystem directory (docs/memory.md).
MEMORY_TAG := MEMORY_TAG_KERNEL
kernel/mm/%.o:                  MEMORY_TAG := MEMORY_TAG_MEMORY
kernel/sched/%.o:               MEMORY_TAG := MEMORY_TAG_SCHEDULER
kernel/linux/%.o:               MEMORY_TAG := MEMORY_TAG_LINUX
kernel/windows/%.o:             MEMORY_TAG := MEMORY_TAG_WINDOWS
kernel/macos/%.o:               MEMORY_TAG := MEMORY_TAG_MACOS
kernel/vfs/%.o:                 MEMORY_TAG := MEMORY_TAG_FILESYSTEM
kernel/block/%.o:               MEMORY_TAG := MEMORY_TAG_FILESYSTEM
kernel/net/%.o:                 MEMORY_TAG := MEMORY_TAG_NETWORK
hal/net/%.o:                    MEMORY_TAG := MEMORY_TAG_NETWORK
kernel/drm/%.o:                 MEMORY_TAG := MEMORY_TAG_GRAPHICS
kernel/wayland/%.o:             MEMORY_TAG := MEMORY_TAG_GRAPHICS
hal/display/%.o:                MEMORY_TAG := MEMORY_TAG_GRAPHICS
hal/audio/%.o hal/bus/%.o hal/cpu/%.o hal/input/%.o hal/platform/%.o hal/storage/%.o hal/usb/%.o: MEMORY_TAG := MEMORY_TAG_DRIVERS
kernel/linux_compatibility/%.o: MEMORY_TAG := MEMORY_TAG_LINUX_COMPATIBILITY

%.o: %.c
	$(CC) $(CFLAGS) -DMEMORY_TAG=$(MEMORY_TAG) -c $< -o $@
	@echo "[CC] $<"

# UBSAN objects get their own suffix, so the sanitized and the normal build never mix; the runtime itself is not instrumented.
%.ubsan.o: %.c
	$(CC) $(CFLAGS) $(UBSAN_FLAGS) -DMEMORY_TAG=$(MEMORY_TAG) -c $< -o $@
	@echo "[CC] $< (UBSAN)"

kernel/lib/ubsan.ubsan.o: UBSAN_FLAGS :=

%.o: %.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

-include $(DEPENDENCY_FILES)

# ── ISO ───────────────────────────────────────────────────────────────────────

# glibc libraries to bundle (copied from WSL2 host at ISO build time)
GLIBC_SRC := /lib/x86_64-linux-gnu
GLIBC_LIBS := ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 libz.so.1

# iso_create <directory>,<image>: bootable BIOS + UEFI ISO from a staged directory tree.
define iso_create
	xorriso -as mkisofs \
		-b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(1) -o $(2)
	$(LIMINE_DIR)/limine bios-install $(2)
endef

iso: $(KERNEL) userspace
	@mkdir -p iso/boot/limine iso/userspace iso/lib/x86_64-linux-gnu
	cp boot/limine.conf iso/boot/limine/
	cp $(USER_HELLO_ELF)   iso/userspace/hello
	cp $(USER_WINTEST_PE)  iso/userspace/wintest.exe
	cp $(USER_MACTEST_BIN) iso/userspace/mactest
	cp $(COMP_ELF)         iso/userspace/compositor
	cp $(SETUP_ELF)        iso/userspace/setup
	cp $(TERM_ELF)         iso/userspace/terminal
	cp $(DRM_TEST_ELF)     iso/userspace/drm_test
	cp $(ALSA_TEST_ELF)    iso/userspace/alsa_test
	bash tools/fetch_busybox.sh iso/userspace/busybox
	cp $(INIT_ELF)         iso/userspace/init
	rm -rf iso/services && cp -r boot/services iso/services
	cp $(UEVENT_TEST_ELF)  iso/userspace/uevent_test
	cp $(INSTALLER_ELF)    iso/userspace/installer
	cp $(LIMINE_DIR)/BOOTX64.EFI iso/boot/limine/
	@echo "[LIBS] Copying glibc libraries..."
	@for lib in $(GLIBC_LIBS); do \
		if [ -f "$(GLIBC_SRC)/$$lib" ]; then \
			cp -L "$(GLIBC_SRC)/$$lib" "iso/lib/x86_64-linux-gnu/$$lib"; \
			echo "  [LIBS] $$lib"; \
		else \
			echo "  [WARN] missing: $(GLIBC_SRC)/$$lib (skip)"; \
		fi; \
	done
	cp $(LIMINE_DIR)/limine-bios.sys    iso/boot/limine/
	cp $(LIMINE_DIR)/limine-bios-cd.bin iso/boot/limine/
	cp $(LIMINE_DIR)/limine-uefi-cd.bin iso/boot/limine/
	$(call iso_create,iso,$(ISO))
	@echo "[ISO] $(ISO) ready."

# boot-entry-iso ENTRY=<n> OUTPUT=<image>: the staged iso/ tree booting Limine entry n without a menu (run make iso first).
boot-entry-iso:
	rm -rf $(OUTPUT).tree
	cp -r iso $(OUTPUT).tree
	sed -i -e 's/^timeout:.*/timeout: 0/' -e 's/^default_entry:.*/default_entry: $(ENTRY)/' $(OUTPUT).tree/boot/limine/limine.conf
	$(call iso_create,$(OUTPUT).tree,$(OUTPUT))
	rm -rf $(OUTPUT).tree

# $(call iso_add_module,<staging tree>,<path in the tree>,<module command line>): one more module of the first (normal) boot entry.
define iso_add_module
	sed -i '0,\|module_cmdline: /etc/ocarina/services/uevent_test|s||&\n    module_path: boot():$(2)\n    module_cmdline: $(3)|' $(1)/boot/limine/limine.conf
endef

# iso_add_test_service <directory>: the test-only boot entry also runs the disk's ocarina-autostart (docs/testing.md).
define iso_add_test_service
	cp tools/test/autostart.service $(1)/services/autostart
	$(call iso_add_module,$(1),/services/autostart,/etc/ocarina/services/autostart)
endef

# After make iso: the same tree with the autostart service, booted by the make test steps that bring a test disk.
TEST_ISO := ocarina-test.iso

iso-test:
	rm -rf iso-test && cp -r iso iso-test
	$(call iso_add_test_service,iso-test)
	$(call iso_create,iso-test,$(TEST_ISO))
	rm -rf iso-test

# ISO with the UBSAN kernel: the staged files of `make iso` plus the sanitized kernel and the autostart service (run make iso first).
ubsan-iso:
	$(MAKE) UBSAN=1 $(UBSAN_ISO)

$(UBSAN_ISO): $(KERNEL)
	cp -r iso/boot iso/lib iso/userspace iso/services $(UBSAN_STAGE)/
	$(call iso_add_test_service,$(UBSAN_STAGE))
	$(call iso_create,$(UBSAN_STAGE),$@)
	@echo "[ISO] $@ ready."

# $(call iso_set_command_line,<staging tree>,<kernel command line>): the first (normal) boot entry boots with that command line.
define iso_set_command_line
	sed -i '0,\|^ *path: boot():/kernel/ocarina.elf|s||&\n    cmdline: $(2)|' $(1)/boot/limine/limine.conf
endef

# $(call iso_with_command_line,<staging tree>,<iso>,<kernel command line>): the make iso tree booting with that command line.
define iso_with_command_line
	rm -rf $(1) && cp -r iso $(1)
	$(call iso_set_command_line,$(1),$(3))
	$(call iso_create,$(1),$(2))
	rm -rf $(1)
endef

# After make iso: the same tree with the kernel command line ocarina.self_test=<name> (docs/testing.md steps 15 and 17).
SELF_TEST_ISOS := ocarina-stack-self-test.iso ocarina-faults-self-test.iso

iso-%-self-test:
	$(call iso_with_command_line,$@,ocarina-$*-self-test.iso,ocarina.self_test=$*)

# After make iso: panic=-1 reboots right after a panic (smoke step 18, docs/crash-capture.md).
CRASH_TEST_ISO := ocarina-crash-test.iso

iso-crash-test:
	rm -rf iso-crash-test && cp -r iso iso-crash-test
	$(call iso_add_test_service,iso-crash-test)
	$(call iso_set_command_line,iso-crash-test,panic=-1)
	$(call iso_create,iso-crash-test,$(CRASH_TEST_ISO))
	rm -rf iso-crash-test

# After make iso: the live session installs onto an empty disk, the installed system boots alone (smoke step 26, docs/installer.md).
INSTALL_TEST_ISO := ocarina-install-test.iso

iso-install-test: $(INSTALL_TEST_ELF)
	rm -rf iso-install-test && cp -r iso iso-install-test
	cp $(INSTALL_TEST_ELF) iso-install-test/userspace/install_test
	cp tools/test/install-test.service iso-install-test/services/install-test
	$(call iso_add_module,iso-install-test,/userspace/install_test,/boot/install_test)
	$(call iso_add_module,iso-install-test,/services/install-test,/etc/ocarina/services/install-test)
	$(call iso_create,iso-install-test,$(INSTALL_TEST_ISO))
	rm -rf iso-install-test

# After make iso: the release ISO whose boot entry asks for the install (ocarina.install=), the unattended path of docs/installer.md.
INSTALL_COMMAND_LINE_ISO := ocarina-install-command-line.iso

iso-install-command-line:
	$(call iso_with_command_line,$@,$(INSTALL_COMMAND_LINE_ISO),ocarina.install=/dev/vda ocarina.install.erase=yes)

# ── Disk image ────────────────────────────────────────────────────────────────

DISK_IMG := disk.img

# Create a 4 GB sparse disk image for install-target testing.
# truncate is instant (sparse file, no actual data written).
$(DISK_IMG):
	truncate -s 4G $@
	@echo "[IMG] $@ created (4 GB sparse)."

disk: $(DISK_IMG)

# ── Run targets ───────────────────────────────────────────────────────────────

# Standard BIOS boot — BGA driver sets 1280×720, no VirtIO-GPU.
run: iso $(DISK_IMG)
	qemu-system-x86_64 \
		-machine pc \
		-cdrom $(ISO) \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0 \
		-m 256M \
		-vga std \
		-serial stdio \
		-no-reboot \
		-no-shutdown \
		-net nic,model=e1000 -net user \
		-display sdl,grab-on-hover=on

# UEFI boot with VirtIO-GPU — GPU-backed compositing.
# Requires: OVMF firmware installed (apt install ovmf / brew install qemu).
# virtio-vga gives OVMF a GOP framebuffer (bare virtio-gpu-pci does not); see docs/hardware.md.
# DRM clients on /dev/dri/card0 push frames with DIRTYFB / PAGE_FLIP (see docs/drivers/graphics.md).
run-uefi: iso $(DISK_IMG)
	qemu-system-x86_64 \
		-machine q35 \
		-bios /usr/share/ovmf/OVMF.fd \
		-cdrom $(ISO) \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0 \
		-m 256M \
		-vga virtio \
		-serial stdio \
		-no-reboot \
		-no-shutdown

# UEFI boot with VirtIO-GPU 3D (virgl): needs host OpenGL, e.g. WSLg or a desktop Linux session.
run-uefi-3d: iso $(DISK_IMG)
	qemu-system-x86_64 \
		-machine q35 \
		-bios /usr/share/ovmf/OVMF.fd \
		-cdrom $(ISO) \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0 \
		-m 256M \
		-vga none -device virtio-vga-gl \
		-display sdl,gl=on \
		-serial stdio \
		-no-reboot \
		-no-shutdown

include $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/upstream.mk

# Static analysis with a 0-new-warnings ratchet (docs/testing.md, "Static analysis"): make analyze, make analyze-update rewrites the baselines.
ANALYZE_COMMAND = python3 tools/analyze/analyze.py --kernel-sources $(C_SRCS) kernel/lib/ubsan.c \
    --kernel-flags "$(CFLAGS) -DMEMORY_TAG=MEMORY_TAG_KERNEL" \
    --user-flags "$(UCFLAGS) -Iuserspace/setup -Iuserspace/terminal -Ikernel/drm -Ihal/audio"

analyze:
	@$(ANALYZE_COMMAND)

analyze-update:
	@$(ANALYZE_COMMAND) --update

# Fuzzing of the partition and filesystem parsers with libFuzzer + ASan + UBSan (docs/testing.md, "Fuzzing"): make fuzz-ext4 FUZZ_SECONDS=300.
FUZZ_SECONDS ?= 30

fuzz-partition fuzz-ext4 fuzz-fat fuzz-exfat fuzz-ntfs:
	bash tools/fuzz/fuzz.sh $(patsubst fuzz-%,%,$@) $(FUZZ_SECONDS)

fuzz-smoke:
	bash tools/fuzz/fuzz.sh smoke $(FUZZ_SECONDS)

# Smoke tests: clean build + BIOS boot + UEFI boot (see docs/testing.md).
# The script takes one of OCARINA_TEST_SLOTS run slots (default 2) so parallel worktrees do not overload the host (docs/testing.md).
test:
	bash tools/test/smoke_test.sh

clean:
	rm -f $(C_OBJS) $(UACPI_OBJECTS) $(ASM_OBJS) $(KERNEL) $(ISO) $(TEST_ISO) $(SELF_TEST_ISOS) $(CRASH_TEST_ISO) $(INSTALL_TEST_ISO) \
	      $(INSTALL_TEST_OBJS) $(INSTALL_TEST_ELF) $(USER_HELLO_OBJ) $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN) \
	      $(COMP_OBJS) $(COMP_ELF) \
	      $(SETUP_OBJS) $(SETUP_ELF) userspace/setup/setup.o \
	      $(TERM_OBJS) $(TERM_ELF) \
	      $(DRM_TEST_OBJS) $(DRM_TEST_ELF) $(ALSA_TEST_OBJS) $(ALSA_TEST_ELF) $(INIT_OBJS) $(INIT_ELF) $(UEVENT_TEST_OBJS) $(UEVENT_TEST_ELF) $(INSTALLER_OBJS) $(INSTALLER_ELF) \
	      $(LINUX_COMPATIBILITY_OBJECTS) $(LINUX_COMPATIBILITY_LIBRARY) $(DEPENDENCY_FILES)
	rm -rf $(LINUX_UPSTREAM_OUTPUT) $(UBSAN_DIRECTORY)
	rm -f $(C_SRCS:.c=.ubsan.o) $(C_SRCS:.c=.ubsan.d) $(UACPI_SOURCES:.c=.ubsan.o) $(UACPI_SOURCES:.c=.ubsan.d) \
	      kernel/lib/ubsan.ubsan.o kernel/lib/ubsan.ubsan.d
