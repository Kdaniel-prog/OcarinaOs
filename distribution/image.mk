# ── ISO ───────────────────────────────────────────────────────────────────────

# glibc libraries to bundle (copied from the WSL2 host at ISO build time); the Wayland ones are in distribution/wayland.mk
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

iso: $(KERNEL) userspace $(WAYLAND_OUTPUTS) $(TIME_OUTPUTS) $(VOICE_ARCHIVE)
	@mkdir -p iso/boot/limine iso/userspace iso/lib/x86_64-linux-gnu
	cp distribution/boot/limine.conf iso/boot/limine/
	cp $(USER_HELLO_ELF)   iso/userspace/hello
	cp $(USER_WINTEST_PE)  iso/userspace/wintest.exe
	cp $(USER_MACTEST_BIN) iso/userspace/mactest
	mkdir -p iso/usr/bin iso/usr/share/ocarina iso/usr/share/fonts/inter
	cp $(WAYLAND_COMPOSITOR_ELF) iso/usr/bin/ocarina-compositor
	strip -o iso/usr/bin/ocarina-setup $(SETUP_ELF)
	strip -o iso/usr/bin/ocarina-taskbar $(TASKBAR_ELF)
	strip -o iso/usr/bin/ocarina-desktop $(DESKTOP_ELF)
	strip -o iso/usr/bin/ocarina-files $(FILE_EXPLORER_ELF)
	strip -o iso/usr/bin/ocarina-settings $(SETTINGS_ELF)
	strip -o iso/usr/bin/ocarina-task-manager $(TASK_MANAGER_ELF)
	cp $(APPLICATIONS_ARCHIVE) iso/usr/share/ocarina/applications.cpio
	strip -o iso/lib/x86_64-linux-gnu/$(TOOLKIT_LIBRARY_NAME) $(TOOLKIT_LIBRARY)
	cp $(KEYMAP_ARCHIVE)   iso/usr/share/ocarina/keymaps.cpio
	cp $(ICON_PACK)        iso/usr/share/ocarina/icons.pack
	cp $(LOGO_IMAGE)       iso/usr/share/ocarina/ocarina-logo.image
	cp $(INTER_FONT)       iso/usr/share/fonts/inter/InterVariable.ttf
	mkdir -p iso/usr/share/licenses/fluentui-system-icons iso/usr/share/licenses/inter iso/usr/share/licenses/harfbuzz
	cp docs/design/icons/LICENSE-fluentui-system-icons.txt iso/usr/share/licenses/fluentui-system-icons/LICENSE.txt
	cp $(INTER_DIRECTORY)/LICENSE.txt iso/usr/share/licenses/inter/LICENSE.txt
	cp $(HARFBUZZ_DIRECTORY)/COPYING iso/usr/share/licenses/harfbuzz/COPYING
	$(call time_files_install,iso)
	cp $(VOICE_ARCHIVE)    iso/usr/share/ocarina/voice.cpio
	cp $(DRM_TEST_ELF)     iso/userspace/drm_test
	cp $(ALSA_TEST_ELF)    iso/userspace/alsa_test
	bash tools/fetch_busybox.sh iso/userspace/busybox
	cp $(INIT_ELF)         iso/userspace/init
	cp $(SPLASH_ELF)       iso/userspace/splash
	rm -rf iso/services && cp -r distribution/boot/services iso/services
	cp $(UEVENT_TEST_ELF)  iso/userspace/uevent_test
	cp $(INSTALLER_ELF)    iso/userspace/installer
	cp $(MOUNT_ELF)        iso/userspace/mount
	cp $(LIMINE_DIR)/BOOTX64.EFI iso/boot/limine/
	@echo "[LIBS] Copying glibc and Wayland libraries..."
	@for lib in $(GLIBC_LIBS) $(WAYLAND_LIBRARIES); do \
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
	cp tools/test/services/autostart.service $(1)/services/autostart
	$(call iso_add_module,$(1),/services/autostart,/etc/ocarina/services/autostart)
endef

# After make iso: the same tree with the autostart service, booted by the make test steps that bring a test disk.
TEST_ISO := ocarina-test.iso

iso-test:
	rm -rf iso-test && cp -r iso iso-test
	$(call iso_add_test_service,iso-test)
	$(call iso_create,iso-test,$(TEST_ISO))
	rm -rf iso-test

# The test ISO booting with tsc=reliable: the TSC is the clock even without the invariant bit QEMU's TCG never sets, so
# smoke step 10 measures the vDSO clock path real hardware takes (docs/testing.md).
TSC_TEST_ISO := ocarina-tsc-test.iso

iso-tsc-test:
	rm -rf iso-tsc-test && cp -r iso iso-tsc-test
	$(call iso_add_test_service,iso-tsc-test)
	$(call iso_set_command_line,iso-tsc-test,tsc=reliable)
	$(call iso_create,iso-tsc-test,$(TSC_TEST_ISO))
	rm -rf iso-tsc-test

# ISO with the UBSAN kernel: the staged files of `make iso` plus the sanitized kernel and the autostart service (run make iso first).
ubsan-iso:
	$(MAKE) UBSAN=1 $(UBSAN_ISO)

$(UBSAN_ISO): $(KERNEL)
	find iso -mindepth 1 -maxdepth 1 ! -name kernel -exec cp -r {} $(UBSAN_STAGE)/ \;   # everything but the kernel, which the sanitized build provides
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
SELF_TEST_ISOS := ocarina-stack-self-test.iso ocarina-faults-self-test.iso ocarina-gpu-self-test.iso

iso-%-self-test:
	$(call iso_with_command_line,$@,ocarina-$*-self-test.iso,ocarina.self_test=$*)

# The recovery entry runs the GPU test too: on a PC without a serial port its lines show on the screen (docs/drivers/gpu-testing.md).
iso-gpu-self-test:
	rm -rf $@ && cp -r iso $@
	$(call iso_set_command_line,$@,ocarina.self_test=gpu)
	sed -i 's|^ *cmdline: recovery nomodeset$$|& ocarina.self_test=gpu|' $@/boot/limine/limine.conf
	$(call iso_create,$@,ocarina-gpu-self-test.iso)
	rm -rf $@

# After make iso: the test ISO with libata.force=4:noncq, so SATA port 3 (ide.3, after the CD on ide.2) runs without NCQ (make test steps 30-33).
BLOCK_TEST_ISO := ocarina-block-test.iso

iso-block-test:
	rm -rf iso-block-test && cp -r iso iso-block-test
	$(call iso_add_test_service,iso-block-test)
	$(call iso_set_command_line,iso-block-test,libata.force=4:noncq)
	$(call iso_create,iso-block-test,$(BLOCK_TEST_ISO))
	rm -rf iso-block-test

# After make iso: panic=-1 reboots right after a panic (smoke step 18, docs/kernel/crash-capture.md).
CRASH_TEST_ISO := ocarina-crash-test.iso

iso-crash-test:
	rm -rf iso-crash-test && cp -r iso iso-crash-test
	$(call iso_add_test_service,iso-crash-test)
	$(call iso_set_command_line,iso-crash-test,panic=-1)
	$(call iso_create,iso-crash-test,$(CRASH_TEST_ISO))
	rm -rf iso-crash-test

# After make iso: the live session installs onto an empty disk, the installed system boots alone (smoke step 26, docs/desktop/installer.md).
INSTALL_TEST_ISO := ocarina-install-test.iso

iso-install-test: $(INSTALL_TEST_ELF)
	rm -rf iso-install-test && cp -r iso iso-install-test
	cp $(INSTALL_TEST_ELF) iso-install-test/userspace/install_test
	cp tools/test/services/install-test.service iso-install-test/services/install-test
	$(call iso_add_module,iso-install-test,/userspace/install_test,/boot/install_test)
	$(call iso_add_module,iso-install-test,/services/install-test,/etc/ocarina/services/install-test)
	$(call iso_create,iso-install-test,$(INSTALL_TEST_ISO))
	rm -rf iso-install-test

# After make iso: the release ISO whose boot entry asks for the install (ocarina.install=), the unattended path of docs/desktop/installer.md.
INSTALL_COMMAND_LINE_ISO := ocarina-install-command-line.iso

iso-install-command-line:
	$(call iso_with_command_line,$@,$(INSTALL_COMMAND_LINE_ISO),ocarina.install=/dev/vda ocarina.install.erase=yes)

.PHONY: graphics-iso test-graphics graphics-test-iso
graphics-iso: GRAPHICS_IMAGE := ocarina-graphics.iso
graphics-test-iso: GRAPHICS_IMAGE := ocarina-graphics-test.iso
graphics-test-iso: GRAPHICS_OPTIONS := --test
graphics-iso graphics-test-iso: iso
	@set -e; stage=$$(mktemp -d); trap 'rm -rf "$$stage"' EXIT; \
	cp -r iso/. "$$stage/"; \
	bash distribution/graphics/stage.sh "$$stage" $(GRAPHICS_OPTIONS); \
	$(MAKE) --no-print-directory graphics-image GRAPHICS_STAGE="$$stage" GRAPHICS_IMAGE="$(GRAPHICS_IMAGE)"

test-graphics: graphics-test-iso
	bash tools/test/graphics/graphics_test.sh ocarina-graphics-test.iso

.PHONY: graphics-image
graphics-image:
	@test -n "$(GRAPHICS_STAGE)" && test -n "$(GRAPHICS_IMAGE)"
	$(call iso_create,$(GRAPHICS_STAGE),$(GRAPHICS_IMAGE))
