# OcarinaOs Build System
# Requirements: x86_64-linux-gnu-gcc, nasm, xorriso, qemu-system-x86_64, limine

CC      := x86_64-linux-gnu-gcc
CFLAGS  := -std=c11 -O2 -Wall -Wextra \
           -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
           -mno-80387 -mno-mmx -mno-sse -mno-sse2 -mno-red-zone \
           -mcmodel=kernel \
           -Ikernel -Ihal

LD      := x86_64-linux-gnu-ld
LDFLAGS := -T kernel/linker.ld -nostdlib -static

NASM    := nasm
NASMFLAGS := -f elf64

C_SRCS  := kernel/core/main.c \
            hal/serial.c \
            hal/limine_requests.c \
            hal/idt.c \
            hal/pit.c \
            kernel/mm/pmm.c \
            kernel/mm/vmm.c \
            kernel/sched/sched.c

ASM_SRCS := hal/isr_stubs.asm \
             kernel/sched/context_switch.asm

C_OBJS   := $(C_SRCS:.c=.o)
ASM_OBJS := $(ASM_SRCS:.asm=.o)
OBJS     := $(C_OBJS) $(ASM_OBJS)

KERNEL  := iso/kernel/ocarina.elf
ISO     := ocarina.iso
LIMINE_DIR := tools/limine

.PHONY: all clean run iso

all: $(KERNEL)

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

iso: $(KERNEL)
	@mkdir -p iso/boot/limine
	cp boot/limine.conf iso/boot/limine/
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

run: iso
	qemu-system-x86_64 \
		-cdrom $(ISO) \
		-m 256M \
		-serial stdio \
		-no-reboot \
		-no-shutdown

clean:
	rm -f $(C_OBJS) $(ASM_OBJS) $(KERNEL) $(ISO)
