# OcarinaOs Build System

CC      := x86_64-linux-gnu-gcc

# Screen resolution — override at make time: make run SCREEN_W=1920 SCREEN_H=1080
SCREEN_W ?= 1280
SCREEN_H ?= 720

CFLAGS  := -std=c11 -O2 -Wall -Wextra \
           -DSCREEN_W=$(SCREEN_W) -DSCREEN_H=$(SCREEN_H) \
           -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
           -mno-80387 -mno-mmx -mno-sse -mno-sse2 -mno-red-zone \
           -mcmodel=kernel \
           -Ikernel -Ihal -Ihal/cpu -Ihal/display -Ihal/input -Ihal/audio -Ihal/net -Ihal/storage -Ihal/platform \
           -Iinclude -Ikernel/apps -Ikernel/gui

LD      := x86_64-linux-gnu-ld
LDFLAGS := -T kernel/linker.ld -nostdlib -static

NASM      := nasm
NASMFLAGS := -f elf64

# ── Kernel sources ────────────────────────────────────────────────────────────

C_SRCS  := kernel/core/main.c \
            hal/platform/serial.c \
            hal/display/fb.c \
            hal/display/gfx.c \
            hal/display/bga.c \
            hal/display/virtio_gpu.c \
            hal/display/psf.c \
            hal/display/font_atlas.c \
            hal/input/kbd.c \
            hal/input/kbd_layout.c \
            hal/input/mouse.c \
            hal/platform/firmware.c \
            hal/platform/limine_requests.c \
            hal/cpu/idt.c \
            hal/platform/pit.c \
            hal/cpu/gdt.c \
            hal/net/wifi.c \
            hal/net/bluetooth.c \
            hal/net/lan.c \
            hal/audio/sound.c \
            hal/storage/ata.c \
            kernel/mm/pmm.c \
            kernel/mm/vmm.c \
            kernel/sched/sched.c \
            kernel/sched/process.c \
            kernel/linux/elf_loader.c \
            kernel/linux/fd.c \
            kernel/linux/syscall.c \
            kernel/linux/syscalls.c \
            kernel/windows/pe_loader.c \
            kernel/windows/handle.c \
            kernel/windows/nt_syscall.c \
            kernel/windows/nt_syscalls.c \
            kernel/vfs/vfs.c \
            kernel/vfs/ramfs.c \
            kernel/vfs/devfs.c \
            kernel/vfs/procfs.c \
            kernel/clipboard/clipboard.c \
            kernel/ipc/ipc_bridge.c \
            kernel/security/caps.c \
            kernel/security/perm.c \
            kernel/macos/macho_loader.c \
            kernel/macos/mach_syscall.c \
            kernel/mm/heap.c \
            kernel/wm/wm.c \
            kernel/shell/kshell.c \
            kernel/boot/boot_flow.c \
            kernel/desktop/desktop.c \
            kernel/desktop/partmgr.c \
            kernel/apps/apps.c \
            kernel/apps/terminal/terminal.c \
            kernel/apps/brave/brave.c \
            kernel/apps/disk/disk.c \
            kernel/gui/event.c \
            kernel/gui/canvas.c \
            kernel/gui/surface.c \
            kernel/gui/compositor.c \
            kernel/gui/widget.c \
            kernel/gui/button.c \
            kernel/gui/label.c \
            kernel/gui/textbox.c \
            kernel/setup/setup_wizard.c \
            kernel/setup/wz_welcome.c \
            kernel/setup/wz_account.c \
            kernel/setup/wz_datetime.c \
            kernel/setup/wz_partition.c \
            kernel/setup/wz_done.c \
            kernel/gui/ui_scale.c \
            kernel/gui/taskbar.c \
            kernel/i18n/locale.c \
            kernel/net/tcpip.c

ASM_SRCS := kernel/sched/context_switch.asm \
            hal/cpu/irq.asm \
            hal/cpu/syscall.asm

C_OBJS   := $(C_SRCS:.c=.o)
ASM_OBJS := $(ASM_SRCS:.asm=.o)
OBJS     := $(C_OBJS) $(ASM_OBJS)

KERNEL     := iso/kernel/ocarina.elf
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

.PHONY: all clean iso run run-uefi userspace disk

all: $(KERNEL) userspace

userspace: $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN)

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

# ── Kernel ────────────────────────────────────────────────────────────────────

$(KERNEL): $(OBJS) kernel/linker.ld
	@mkdir -p iso/kernel
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@echo "[LD] Kernel linked: $@"

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@
	@echo "[CC] $<"

%.o: %.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

# ── ISO ───────────────────────────────────────────────────────────────────────

iso: $(KERNEL) userspace
	@mkdir -p iso/boot/limine iso/userspace
	cp boot/limine.conf iso/boot/limine/
	cp $(USER_HELLO_ELF)   iso/userspace/hello
	cp $(USER_WINTEST_PE)  iso/userspace/wintest.exe
	cp $(USER_MACTEST_BIN) iso/userspace/mactest
	cp $(LIMINE_DIR)/limine-bios.sys    iso/boot/limine/
	cp $(LIMINE_DIR)/limine-bios-cd.bin iso/boot/limine/
	cp $(LIMINE_DIR)/limine-uefi-cd.bin iso/boot/limine/
	xorriso -as mkisofs \
		-b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso -o $(ISO)
	$(LIMINE_DIR)/limine bios-install $(ISO)
	@echo "[ISO] $(ISO) ready."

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
# Limine discovers the virtio-gpu display through the UEFI GOP protocol.
# The VirtIO-GPU driver in virtio_gpu.c handles TRANSFER + FLUSH each frame.
run-uefi: iso $(DISK_IMG)
	qemu-system-x86_64 \
		-machine q35 \
		-bios /usr/share/ovmf/OVMF.fd \
		-cdrom $(ISO) \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0 \
		-m 256M \
		-vga none \
		-device virtio-gpu-pci \
		-serial stdio \
		-no-reboot \
		-no-shutdown

clean:
	rm -f $(C_OBJS) $(ASM_OBJS) $(KERNEL) $(ISO) \
	      $(USER_HELLO_OBJ) $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN)