userspace: $(USER_HELLO_ELF) $(USER_WINTEST_PE) $(USER_MACTEST_BIN) $(DRM_TEST_ELF) $(ALSA_TEST_ELF) $(INIT_ELF) $(SPLASH_ELF) $(UEVENT_TEST_ELF) $(INSTALLER_ELF) $(MOUNT_ELF) $(WAYLAND_OUTPUTS)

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

$(DRM_TEST_ELF): $(DRM_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(DRM_TEST_OBJS) -o $@
	@echo "[LD] $@"

distribution/userspace/drm_test/start.o: distribution/userspace/drm_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/userspace/drm_test/drm_test.o: distribution/userspace/drm_test/drm_test.c
	$(CC) $(UCFLAGS) -Ikernel/drm -c $< -o $@
	@echo "[CC] $<"

$(ALSA_TEST_ELF): $(ALSA_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(ALSA_TEST_OBJS) -o $@
	@echo "[LD] $@"

distribution/userspace/alsa_test/start.o: distribution/userspace/alsa_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/userspace/alsa_test/alsa_test.o: distribution/userspace/alsa_test/alsa_test.c
	$(CC) $(UCFLAGS) -Ikernel/drivers/audio/alsa -c $< -o $@
	@echo "[CC] $<"

$(INIT_ELF): $(INIT_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INIT_OBJS) -o $@
	@echo "[LD] $@"

distribution/services/init/start.o: distribution/services/init/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/services/init/init.o: distribution/services/init/init.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(SPLASH_ELF): $(SPLASH_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(SPLASH_OBJS) -o $@
	@echo "[LD] $@"

distribution/desktop/splash/start.o: distribution/desktop/splash/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/desktop/splash/splash.o: distribution/desktop/splash/splash.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(INSTALLER_ELF): $(INSTALLER_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INSTALLER_OBJS) -o $@
	@echo "[LD] $@"

$(MOUNT_ELF): $(MOUNT_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(MOUNT_OBJS) -o $@
	@echo "[LD] $@"

distribution/installer/start.o: distribution/installer/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/installer/%.o: distribution/installer/%.c
	$(CC) $(UCFLAGS) -Idistribution/installer -c $< -o $@
	@echo "[CC] $<"

$(INSTALL_TEST_ELF): $(INSTALL_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(INSTALL_TEST_OBJS) -o $@
	@echo "[LD] $@"

distribution/userspace/install_test/start.o: distribution/userspace/install_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/userspace/install_test/install_test.o: distribution/userspace/install_test/install_test.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(UEVENT_TEST_ELF): $(UEVENT_TEST_OBJS)
	x86_64-linux-gnu-ld -static -nostdlib -e _start $(UEVENT_TEST_OBJS) -o $@
	@echo "[LD] $@"

distribution/userspace/uevent_test/start.o: distribution/userspace/uevent_test/start.asm
	$(NASM) $(NASMFLAGS) $< -o $@
	@echo "[ASM] $<"

distribution/userspace/uevent_test/uevent_test.o: distribution/userspace/uevent_test/uevent_test.c
	$(CC) $(UCFLAGS) -c $< -o $@
	@echo "[CC] $<"
