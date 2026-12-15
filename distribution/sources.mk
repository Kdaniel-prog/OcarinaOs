# ── Userspace ─────────────────────────────────────────────────────────────────

USER_HELLO_ASM  := distribution/userspace/hello.asm
USER_HELLO_OBJ  := distribution/userspace/hello.o
USER_HELLO_ELF  := distribution/userspace/hello

USER_WINTEST_ASM := distribution/userspace/wintest.asm
USER_WINTEST_PE  := distribution/userspace/wintest.exe

USER_MACTEST_ASM := distribution/userspace/mactest.asm
USER_MACTEST_BIN := distribution/userspace/mactest

# ── Compositor (Phase M3) ───────────────────────────────────────────────────
# Separate CFLAGS: no kernel-mode restrictions, standard x86-64 user-space model.
UCFLAGS := -std=c11 -O2 -Wall -Wextra $(DEPENDENCY_FLAGS) \
           -ffreestanding -nostdlib -fno-stack-protector \
           -fno-pic -fno-pie \
           -Idistribution/userspace/libc -Idistribution/userspace/compositor

COMP_ASM  := distribution/userspace/compositor/start.asm
COMP_C    := distribution/userspace/compositor/compositor.c
COMP_OBJS := distribution/userspace/compositor/start.o \
             distribution/userspace/compositor/compositor.o
COMP_ELF  := distribution/userspace/compositor/compositor

SETUP_ASM  := distribution/userspace/setup/start.asm
SETUP_ELF  := distribution/userspace/setup/setup
SETUP_OBJS := distribution/userspace/setup/start.o \
              distribution/userspace/setup/setup_wizard_main.o \
              distribution/userspace/setup/setup_wizard_draw.o \
              distribution/userspace/setup/setup_wizard_icons.o \
              distribution/userspace/setup/pages/setup_wizard_welcome.o \
              distribution/userspace/setup/pages/setup_wizard_account.o \
              distribution/userspace/setup/pages/setup_wizard_keyboard.o \
              distribution/userspace/setup/pages/setup_wizard_datetime.o \
              distribution/userspace/setup/pages/setup_wizard_sound.o \
              distribution/userspace/setup/pages/setup_wizard_done.o

TERM_ASM  := distribution/userspace/terminal/start.asm
TERM_C    := distribution/userspace/terminal/terminal.c
TERM_OBJS := distribution/userspace/terminal/start.o \
             distribution/userspace/terminal/terminal.o
TERM_ELF  := distribution/userspace/terminal/terminal

DRM_TEST_OBJS := distribution/userspace/drm_test/start.o \
                 distribution/userspace/drm_test/drm_test.o
DRM_TEST_ELF  := distribution/userspace/drm_test/drm_test
ALSA_TEST_OBJS := distribution/userspace/alsa_test/start.o \
                  distribution/userspace/alsa_test/alsa_test.o
ALSA_TEST_ELF  := distribution/userspace/alsa_test/alsa_test
INIT_OBJS := distribution/userspace/init/start.o \
             distribution/userspace/init/init.o
INIT_ELF  := distribution/userspace/init/init

UEVENT_TEST_OBJS := distribution/userspace/uevent_test/start.o \
                    distribution/userspace/uevent_test/uevent_test.o
UEVENT_TEST_ELF  := distribution/userspace/uevent_test/uevent_test

INSTALLER_SOURCES := installer block_file checksum ext4 ext4_files ext4_metadata fat32 gpt runtime tree
INSTALLER_OBJS := distribution/userspace/installer/start.o $(addprefix distribution/userspace/installer/,$(addsuffix .o,$(INSTALLER_SOURCES)))
INSTALLER_ELF  := distribution/userspace/installer/installer

INSTALL_TEST_OBJS := distribution/userspace/install_test/start.o distribution/userspace/install_test/install_test.o
INSTALL_TEST_ELF  := distribution/userspace/install_test/install_test

USERSPACE_C_OBJECTS := $(filter-out %/start.o,$(INSTALL_TEST_OBJS) $(COMP_OBJS) $(SETUP_OBJS) $(TERM_OBJS) $(DRM_TEST_OBJS) $(ALSA_TEST_OBJS) $(INIT_OBJS) $(UEVENT_TEST_OBJS) $(INSTALLER_OBJS))
DEPENDENCY_FILES := $(C_OBJS:.o=.d) $(UACPI_OBJECTS:.o=.d) $(LINUX_COMPATIBILITY_OBJECTS:.o=.d) $(USERSPACE_C_OBJECTS:.o=.d)
