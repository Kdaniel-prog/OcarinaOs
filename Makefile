# OcarinaOs Build System

CC      := x86_64-linux-gnu-gcc

# Screen resolution — override at make time: make run SCREEN_W=1920 SCREEN_H=1080
SCREEN_W ?= 1280
SCREEN_H ?= 720

# Heap debugging (red zones, poison on free, halt on double free): make KERNEL_DEBUG_HEAP=1, see docs/kernel/memory.md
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
           -Ikernel \
           -Ithird_party/uacpi/include -DUACPI_USE_BUILTIN_STRING

LD      := x86_64-linux-gnu-ld
LDFLAGS := -T kernel/linker.ld -nostdlib -static

NASM      := nasm
NASMFLAGS := -f elf64

include kernel/sources.mk

include distribution/sources.mk

.PHONY: all clean iso iso-test iso-tsc-test iso-wayland-test iso-crash-test iso-block-test boot-entry-iso iso-install-test iso-install-command-line run run-uefi run-uefi-3d userspace disk test analyze analyze-update ubsan-iso fuzz-smoke fuzz-partition fuzz-ext4 fuzz-fat fuzz-exfat fuzz-ntfs fuzz-usb

all: $(KERNEL) userspace

include distribution/time.mk
include distribution/wayland.mk
include distribution/voice.mk
include distribution/userspace.mk

# ── Kernel ────────────────────────────────────────────────────────────────────

$(KERNEL): $(OBJS) $(LINUX_COMPATIBILITY_LIBRARY) kernel/linker.ld tools/link_kernel.sh
	@mkdir -p $(dir $@)
	bash tools/link_kernel.sh $@ $(LDFLAGS) $(OBJS) $(LINUX_COMPATIBILITY_LIBRARY)
	@echo "[LD] Kernel linked: $@"

$(LINUX_COMPATIBILITY_LIBRARY): $(LINUX_COMPATIBILITY_OBJECTS)
	rm -f $@
	x86_64-linux-gnu-ar rcs $@ $^
	@echo "[AR] $@"

# Allocator accounting tag of each kernel object, by subsystem directory (docs/kernel/memory.md).
MEMORY_TAG := MEMORY_TAG_KERNEL
kernel/mm/%.o:                  MEMORY_TAG := MEMORY_TAG_MEMORY
kernel/sched/%.o:               MEMORY_TAG := MEMORY_TAG_SCHEDULER
kernel/compatibility/linux/%.o:               MEMORY_TAG := MEMORY_TAG_LINUX
kernel/compatibility/windows/%.o:             MEMORY_TAG := MEMORY_TAG_WINDOWS
kernel/compatibility/macos/%.o:               MEMORY_TAG := MEMORY_TAG_MACOS
kernel/vfs/%.o:                 MEMORY_TAG := MEMORY_TAG_FILESYSTEM
kernel/block/%.o:               MEMORY_TAG := MEMORY_TAG_FILESYSTEM
kernel/net/%.o:                 MEMORY_TAG := MEMORY_TAG_NETWORK
kernel/drivers/network/%.o kernel/drivers/wifi/%.o:                    MEMORY_TAG := MEMORY_TAG_NETWORK
kernel/drm/%.o:                 MEMORY_TAG := MEMORY_TAG_GRAPHICS
kernel/drivers/gpu/%.o:                MEMORY_TAG := MEMORY_TAG_GRAPHICS
kernel/power/%.o kernel/drivers/audio/%.o kernel/hal/bus/%.o kernel/hal/cpu/%.o kernel/drivers/input/%.o kernel/hal/platform/%.o kernel/drivers/storage/%.o kernel/drivers/usb/%.o kernel/drivers/camera/%.o: MEMORY_TAG := MEMORY_TAG_DRIVERS
kernel/driver_compatibility/linux/%.o: MEMORY_TAG := MEMORY_TAG_LINUX_COMPATIBILITY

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

# The vDSO is user code: its own flags, a shared object the kernel image includes (docs/kernel/linux-abi.md, "vDSO").
VDSO_DIRECTORY := kernel/compatibility/linux/vdso
VDSO_IMAGE     := $(VDSO_DIRECTORY)/vdso.so
VDSO_FLAGS     := -std=c11 -O2 -Wall -Wextra -Werror -fPIC -fno-stack-protector -fno-asynchronous-unwind-tables \
                  -fno-unwind-tables -fcf-protection=none -nostdlib -shared -Wl,-T,$(VDSO_DIRECTORY)/vdso.lds \
                  -Wl,--hash-style=both -Wl,-soname,linux-vdso.so.1 -Wl,--no-undefined -Wl,--build-id=none -Wl,-Bsymbolic

$(VDSO_IMAGE): $(VDSO_DIRECTORY)/vdso_functions.c $(VDSO_DIRECTORY)/vdso_data.h $(VDSO_DIRECTORY)/vdso.lds
	$(CC) $(VDSO_FLAGS) $< -o $@
	@echo "[VDSO] $@"

$(VDSO_DIRECTORY)/vdso_image.o: $(VDSO_IMAGE)

-include $(DEPENDENCY_FILES)

include distribution/image.mk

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
		-display gtk,grab-on-hover=on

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
    --user-flags "$(UCFLAGS) -Ikernel/drm -Ikernel/drivers/audio/alsa" \
    --wayland-flags "$(TOOLKIT_CFLAGS) $(shell pkg-config --cflags $(WAYLAND_COMPOSITOR_PACKAGES) $(TOOLKIT_PACKAGES))" \
    --wayland-sources $(WAYLAND_COMPOSITOR_SOURCES) $(ICON_SOURCE) $(TOOLKIT_SOURCES) $(SETUP_SOURCES) distribution/userspace/wayland_test/wayland_test.c

analyze: $(XDG_SHELL_SERVER_HEADER) $(XDG_SHELL_CLIENT_HEADER) $(HARFBUZZ_SOURCE)
	@$(ANALYZE_COMMAND)

analyze-update: $(XDG_SHELL_SERVER_HEADER) $(XDG_SHELL_CLIENT_HEADER) $(HARFBUZZ_SOURCE)
	@$(ANALYZE_COMMAND) --update

# Fuzzing of the partition, filesystem and USB descriptor parsers with libFuzzer + ASan + UBSan (docs/testing.md, "Fuzzing"): make fuzz-ext4 FUZZ_SECONDS=300.
FUZZ_SECONDS ?= 30

fuzz-partition fuzz-ext4 fuzz-fat fuzz-exfat fuzz-ntfs fuzz-usb:
	bash tools/fuzz/fuzz.sh $(patsubst fuzz-%,%,$@) $(FUZZ_SECONDS)

fuzz-smoke:
	bash tools/fuzz/fuzz.sh smoke $(FUZZ_SECONDS)

# Smoke tests: clean build + BIOS boot + UEFI boot (see docs/testing.md).
# The script takes one of OCARINA_TEST_SLOTS run slots (default 2) so parallel worktrees do not overload the host (docs/testing.md).
test:
	bash tools/test/smoke_test.sh

# GPU suite alone (docs/drivers/gpu-testing.md); GPU_VFIO_DEVICES="0000:0b:00.0 0000:0b:00.1" adds a passed-through card on a Linux host.
.PHONY: test-gpu
test-gpu: iso
	$(MAKE) --no-print-directory iso-gpu-self-test
	bash tools/test/graphics/gpu_test.sh $(if $(GPU_VFIO_DEVICES),--vfio "$(GPU_VFIO_DEVICES)")

.PHONY: test-ext4
test-ext4: iso
	$(MAKE) --no-print-directory iso-test
	bash tools/test/storage/ext4_stress.sh

clean:
	rm -f $(C_OBJS) $(UACPI_OBJECTS) $(ASM_OBJS) $(KERNEL) $(ISO) $(TEST_ISO) $(TSC_TEST_ISO) $(SELF_TEST_ISOS) $(CRASH_TEST_ISO) $(BLOCK_TEST_ISO) $(INSTALL_TEST_ISO) \
	      $(INSTALL_COMMAND_LINE_ISO) $(WAYLAND_TEST_ISO) ocarina-graphics.iso ocarina-graphics-test.iso \
	      $(INSTALL_TEST_OBJS) $(INSTALL_TEST_ELF) $(USER_HELLO_OBJ) $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN) \
	      $(DRM_TEST_OBJS) $(DRM_TEST_ELF) $(ALSA_TEST_OBJS) $(ALSA_TEST_ELF) $(INIT_OBJS) $(INIT_ELF) $(SPLASH_OBJS) $(SPLASH_ELF) $(UEVENT_TEST_OBJS) $(UEVENT_TEST_ELF) $(INSTALLER_OBJS) $(INSTALLER_ELF) distribution/installer/mount_all.o $(MOUNT_ELF) \
	      $(LINUX_COMPATIBILITY_OBJECTS) $(LINUX_COMPATIBILITY_LIBRARY) $(DEPENDENCY_FILES) $(VDSO_IMAGE)
	rm -rf $(LINUX_UPSTREAM_OUTPUT) $(UBSAN_DIRECTORY) $(WAYLAND_BUILD) $(VOICE_BUILD)
	rm -f $(C_SRCS:.c=.ubsan.o) $(C_SRCS:.c=.ubsan.d) $(UACPI_SOURCES:.c=.ubsan.o) $(UACPI_SOURCES:.c=.ubsan.d) \
	      kernel/lib/ubsan.ubsan.o kernel/lib/ubsan.ubsan.d
