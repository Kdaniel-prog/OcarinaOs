# ── Wayland stack (docs/desktop/compositor.md) ───────────────────────────────────────
# glibc programs built with the host gcc against the host's libwayland, pixman and libxkbcommon; the ISO carries those libraries.

WAYLAND_BUILD           := build/wayland
WAYLAND_PROTOCOLS       := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XDG_SHELL_PROTOCOL      := $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
XDG_SHELL_CODE          := $(WAYLAND_BUILD)/xdg-shell-protocol.c
XDG_SHELL_SERVER_HEADER := $(WAYLAND_BUILD)/xdg-shell-server-protocol.h
XDG_SHELL_CLIENT_HEADER := $(WAYLAND_BUILD)/xdg-shell-client-protocol.h
# The wlroots protocols of the desktop shell: the taskbar and wallpaper as layers, the taskbar's window list (third_party/wlr-protocols).
WLR_PROTOCOLS           := third_party/wlr-protocols
SHELL_PROTOCOL_NAMES    := wlr-layer-shell-unstable-v1 wlr-foreign-toplevel-management-unstable-v1
SHELL_PROTOCOL_CODE     := $(patsubst %,$(WAYLAND_BUILD)/%-protocol.c,$(SHELL_PROTOCOL_NAMES))
SHELL_SERVER_HEADERS    := $(patsubst %,$(WAYLAND_BUILD)/%-server-protocol.h,$(SHELL_PROTOCOL_NAMES))
SHELL_CLIENT_HEADERS    := $(patsubst %,$(WAYLAND_BUILD)/%-client-protocol.h,$(SHELL_PROTOCOL_NAMES))
.SECONDARY: $(SHELL_PROTOCOL_CODE) $(SHELL_SERVER_HEADERS) $(SHELL_CLIENT_HEADERS)
WAYLAND_CFLAGS          := -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra $(DEPENDENCY_FLAGS) -I$(WAYLAND_BUILD) \
                           -Idistribution/desktop/toolkit -isystem third_party/nanosvg

WAYLAND_COMPOSITOR_PACKAGES := wayland-server pixman-1 xkbcommon
WAYLAND_COMPOSITOR_SOURCES  := $(shell find distribution/desktop/wayland_compositor -name '*.c')
WAYLAND_COMPOSITOR_OBJECTS  := $(patsubst distribution/desktop/wayland_compositor/%.c,$(WAYLAND_BUILD)/compositor/%.o,$(WAYLAND_COMPOSITOR_SOURCES)) \
                               $(WAYLAND_BUILD)/icon.o $(patsubst %.c,%.o,$(SHELL_PROTOCOL_CODE))
ICON_SOURCE                 := distribution/desktop/toolkit/icon.c
ICON_PACK                   := $(WAYLAND_BUILD)/icons.pack
WAYLAND_COMPOSITOR_ELF      := $(WAYLAND_BUILD)/ocarina-compositor
WAYLAND_TEST_ELF            := $(WAYLAND_BUILD)/wayland_test
KEYMAP_COMPILER             := $(WAYLAND_BUILD)/compile_keymap
KEYBOARD_LAYOUT_TABLE       := distribution/desktop/keyboard_layouts.table
KEYMAP_NAMES                := $(shell awk -F'|' 'substr($$1, 1, 1) != "\043" && NF > 1 { print $$1 }' $(KEYBOARD_LAYOUT_TABLE))
KEYMAP_TREE                 := $(WAYLAND_BUILD)/keymaps
KEYMAP_FILES                := $(patsubst %,$(KEYMAP_TREE)/usr/share/ocarina/keymaps/%.xkb.gz,$(KEYMAP_NAMES))
KEYMAP_ARCHIVE              := $(WAYLAND_BUILD)/keymaps.cpio
WAYLAND_LIBRARIES           := libwayland-server.so.0 libffi.so.8 libpixman-1.so.0 libxkbcommon.so.0 \
                               libwayland-client.so.0 libfreetype.so.6 libpng16.so.16 libbrotlidec.so.1 libbrotlicommon.so.1 libbz2.so.1.0 \
                               libjpeg.so.8 libcrypt.so.1

# The UI toolkit library; HarfBuzz and Inter are release downloads checked by sha256 (tools/fetch_release.sh).
TOOLKIT_PACKAGES        := wayland-client pixman-1 xkbcommon freetype2 libpng16 libjpeg
TOOLKIT_SOURCES         := $(filter-out $(ICON_SOURCE),$(wildcard distribution/desktop/toolkit/*.c))
TOOLKIT_OBJECTS         := $(patsubst distribution/desktop/toolkit/%.c,$(WAYLAND_BUILD)/toolkit/%.o,$(TOOLKIT_SOURCES))
TOOLKIT_LIBRARY_NAME    := libocarina-toolkit.so.0
TOOLKIT_LIBRARY         := $(WAYLAND_BUILD)/$(TOOLKIT_LIBRARY_NAME)
HARFBUZZ_VERSION        := 15.2.0
HARFBUZZ_DIRECTORY      := third_party/harfbuzz
HARFBUZZ_SOURCE         := $(HARFBUZZ_DIRECTORY)/src/harfbuzz.cc
HARFBUZZ_OBJECT         := $(WAYLAND_BUILD)/toolkit/harfbuzz.o
INTER_DIRECTORY         := third_party/inter
INTER_FONT              := $(INTER_DIRECTORY)/InterVariable.ttf
TOOLKIT_CFLAGS          := $(WAYLAND_CFLAGS) -fPIC -isystem $(HARFBUZZ_DIRECTORY)/src


SETUP_SOURCES           := $(shell find distribution/desktop/setup_wizard -name '*.c')
SETUP_OBJECTS           := $(patsubst distribution/desktop/setup_wizard/%.c,$(WAYLAND_BUILD)/setup_wizard/%.o,$(SETUP_SOURCES))
SETUP_ELF               := $(WAYLAND_BUILD)/ocarina-setup
LOGO_IMAGE              := $(WAYLAND_BUILD)/ocarina-logo.image
LOGO_IMAGE_SIZE         := 256

# The desktop shell and its programs (docs/desktop/shell.md): each links its own folder, the shared shell modules and the toolkit.
SHELL_DIRECTORY         := distribution/desktop/shell
SHELL_MODULE_SOURCES    := $(shell find $(SHELL_DIRECTORY) -name '*.c' -not -path '$(SHELL_DIRECTORY)/taskbar/*' -not -path '$(SHELL_DIRECTORY)/desktop_icons/*')
SHELL_CFLAGS            := $(WAYLAND_CFLAGS) -I$(SHELL_DIRECTORY) -Idistribution/desktop
SHELL_LIBRARIES         := -L$(WAYLAND_BUILD) -l:$(TOOLKIT_LIBRARY_NAME) $(shell pkg-config --libs wayland-client) -lm
desktop_objects          = $(patsubst distribution/desktop/%.c,$(WAYLAND_BUILD)/desktop/%.o,$(1))
SHELL_MODULE_OBJECTS    := $(call desktop_objects,$(SHELL_MODULE_SOURCES))
TASKBAR_SOURCES         := $(shell find $(SHELL_DIRECTORY)/taskbar -name '*.c')
TASKBAR_ELF             := $(WAYLAND_BUILD)/ocarina-taskbar
DESKTOP_SOURCES         := $(shell find $(SHELL_DIRECTORY)/desktop_icons -name '*.c')
DESKTOP_ELF             := $(WAYLAND_BUILD)/ocarina-desktop
FILE_EXPLORER_SOURCES   := $(shell find distribution/desktop/file_explorer -name '*.c')
FILE_EXPLORER_ELF       := $(WAYLAND_BUILD)/ocarina-files
SETTINGS_SOURCES        := $(shell find distribution/desktop/settings -name '*.c')
SETTINGS_ELF            := $(WAYLAND_BUILD)/ocarina-settings
TASK_MANAGER_SOURCES    := $(shell find distribution/desktop/task_manager -name '*.c')
TASK_MANAGER_ELF        := $(WAYLAND_BUILD)/ocarina-task-manager
SHELL_PROGRAM_OBJECTS   := $(call desktop_objects,$(TASKBAR_SOURCES) $(DESKTOP_SOURCES) $(FILE_EXPLORER_SOURCES) $(SETTINGS_SOURCES) $(TASK_MANAGER_SOURCES))
APPLICATION_ENTRIES     := $(wildcard $(SHELL_DIRECTORY)/applications/entries/*.desktop)
APPLICATIONS_TREE       := $(WAYLAND_BUILD)/applications
APPLICATIONS_ARCHIVE    := $(WAYLAND_BUILD)/applications.cpio

WAYLAND_OUTPUTS             := $(WAYLAND_COMPOSITOR_ELF) $(WAYLAND_TEST_ELF) $(KEYMAP_ARCHIVE) $(ICON_PACK) $(TOOLKIT_LIBRARY) $(INTER_FONT) \
                               $(SETUP_ELF) $(LOGO_IMAGE) $(TASKBAR_ELF) $(DESKTOP_ELF) $(FILE_EXPLORER_ELF) $(SETTINGS_ELF) $(TASK_MANAGER_ELF) $(APPLICATIONS_ARCHIVE)

-include $(WAYLAND_COMPOSITOR_OBJECTS:.o=.d) $(TOOLKIT_OBJECTS:.o=.d) $(SETUP_OBJECTS:.o=.d) $(WAYLAND_BUILD)/xdg-shell-protocol.d $(WAYLAND_BUILD)/wayland_test.d \
         $(SHELL_MODULE_OBJECTS:.o=.d) $(SHELL_PROGRAM_OBJECTS:.o=.d)

$(XDG_SHELL_CODE): $(XDG_SHELL_PROTOCOL)
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner private-code $< $@

$(XDG_SHELL_SERVER_HEADER): $(XDG_SHELL_PROTOCOL)
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner server-header $< $@

$(XDG_SHELL_CLIENT_HEADER): $(XDG_SHELL_PROTOCOL)
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner client-header $< $@

$(WAYLAND_BUILD)/xdg-shell-protocol.o: $(XDG_SHELL_CODE)
	gcc $(WAYLAND_CFLAGS) $(shell pkg-config --cflags wayland-server) -c $< -o $@

$(WAYLAND_BUILD)/%-protocol.c: $(WLR_PROTOCOLS)/%.xml
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner private-code $< $@

$(WAYLAND_BUILD)/%-server-protocol.h: $(WLR_PROTOCOLS)/%.xml
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner server-header $< $@

$(WAYLAND_BUILD)/%-client-protocol.h: $(WLR_PROTOCOLS)/%.xml
	@mkdir -p $(WAYLAND_BUILD)
	wayland-scanner client-header $< $@

# The glue is plain data tables: the compositor and the toolkit link the same objects (-fPIC for the toolkit library).
$(WAYLAND_BUILD)/wlr-%-protocol.o: $(WAYLAND_BUILD)/wlr-%-protocol.c
	gcc $(WAYLAND_CFLAGS) -fPIC $(shell pkg-config --cflags wayland-server) -c $< -o $@

$(WAYLAND_BUILD)/compositor/%.o: distribution/desktop/wayland_compositor/%.c $(XDG_SHELL_SERVER_HEADER) $(SHELL_SERVER_HEADERS)
	@mkdir -p $(dir $@)
	gcc $(WAYLAND_CFLAGS) -Idistribution/desktop/wayland_compositor $(shell pkg-config --cflags $(WAYLAND_COMPOSITOR_PACKAGES)) -c $< -o $@
	@echo "[CC] $<"

$(WAYLAND_BUILD)/icon.o: $(ICON_SOURCE)
	@mkdir -p $(WAYLAND_BUILD)
	gcc $(WAYLAND_CFLAGS) -fPIC $(shell pkg-config --cflags pixman-1) -c $< -o $@
	@echo "[CC] $<"

# Only the icons the sources name go into the pack (tools/pack_icons.py).
ICON_USERS := $(WAYLAND_COMPOSITOR_SOURCES) $(TOOLKIT_SOURCES) $(SETUP_SOURCES) $(SHELL_MODULE_SOURCES) $(TASKBAR_SOURCES) $(DESKTOP_SOURCES) $(FILE_EXPLORER_SOURCES) $(SETTINGS_SOURCES) $(TASK_MANAGER_SOURCES) $(APPLICATION_ENTRIES)
$(ICON_PACK): tools/pack_icons.py $(ICON_USERS)
	@mkdir -p $(WAYLAND_BUILD)
	python3 tools/pack_icons.py --icons docs/design/icons --output $@ $(ICON_USERS)

$(WAYLAND_COMPOSITOR_ELF): $(WAYLAND_COMPOSITOR_OBJECTS) $(WAYLAND_BUILD)/xdg-shell-protocol.o
	gcc $^ -o $@ $(shell pkg-config --libs $(WAYLAND_COMPOSITOR_PACKAGES)) -lz -lm
	@echo "[LD] $@"

$(HARFBUZZ_SOURCE):
	bash tools/fetch_release.sh https://github.com/harfbuzz/harfbuzz/releases/download/$(HARFBUZZ_VERSION)/harfbuzz-$(HARFBUZZ_VERSION).tar.xz \
	    e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb $(HARFBUZZ_DIRECTORY)
	touch $@

$(INTER_FONT):
	bash tools/fetch_release.sh https://github.com/rsms/inter/releases/download/v4.1/Inter-4.1.zip \
	    9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e $(INTER_DIRECTORY)
	touch $@

# The amalgamation needs only libc and libm: HB_NO_MT drops std::mutex (the toolkit runs on one thread); hidden symbols keep it private.
$(HARFBUZZ_OBJECT): $(HARFBUZZ_SOURCE)
	@mkdir -p $(WAYLAND_BUILD)/toolkit
	g++ -O2 -fPIC -DHB_NO_MT -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics -c $< -o $@
	@echo "[CXX] $<"

$(WAYLAND_BUILD)/toolkit/%.o: distribution/desktop/toolkit/%.c $(XDG_SHELL_CLIENT_HEADER) $(SHELL_CLIENT_HEADERS) | $(HARFBUZZ_SOURCE)
	@mkdir -p $(WAYLAND_BUILD)/toolkit
	gcc $(TOOLKIT_CFLAGS) $(shell pkg-config --cflags $(TOOLKIT_PACKAGES)) -c $< -o $@
	@echo "[CC] $<"

$(WAYLAND_BUILD)/toolkit/xdg-shell-protocol.o: $(XDG_SHELL_CODE)
	@mkdir -p $(WAYLAND_BUILD)/toolkit
	gcc $(TOOLKIT_CFLAGS) $(shell pkg-config --cflags wayland-client) -c $< -o $@

$(TOOLKIT_LIBRARY): $(TOOLKIT_OBJECTS) $(WAYLAND_BUILD)/icon.o $(WAYLAND_BUILD)/toolkit/xdg-shell-protocol.o $(WAYLAND_BUILD)/wlr-layer-shell-unstable-v1-protocol.o $(HARFBUZZ_OBJECT)
	gcc -shared -Wl,-soname,$(TOOLKIT_LIBRARY_NAME) -Wl,--no-undefined $^ -o $@ $(shell pkg-config --libs $(TOOLKIT_PACKAGES)) -lm
	@echo "[LD] $@"

$(WAYLAND_BUILD)/setup_wizard/%.o: distribution/desktop/setup_wizard/%.c
	@mkdir -p $(dir $@)
	gcc $(WAYLAND_CFLAGS) -Idistribution/desktop/setup_wizard -Idistribution/userspace/time_sync $(shell pkg-config --cflags xkbcommon) -c $< -o $@
	@echo "[CC] $<"

# The wizard sets the clock and the time zone with the time daemon's code (distribution/time.mk).
$(SETUP_ELF): $(SETUP_OBJECTS) $(SYSTEM_CLOCK_OBJECT) $(TOOLKIT_LIBRARY)
	gcc $(SETUP_OBJECTS) $(SYSTEM_CLOCK_OBJECT) -o $@ -L$(WAYLAND_BUILD) -l:$(TOOLKIT_LIBRARY_NAME) -lcrypt -lm
	@echo "[LD] $@"

$(WAYLAND_BUILD)/desktop/%.o: distribution/desktop/%.c $(SHELL_CLIENT_HEADERS)
	@mkdir -p $(dir $@)
	gcc $(SHELL_CFLAGS) $(shell pkg-config --cflags wayland-client xkbcommon) -c $< -o $@
	@echo "[CC] $<"

# The taskbar also speaks the window list protocol itself (taskbar/running).
$(TASKBAR_ELF): $(call desktop_objects,$(TASKBAR_SOURCES)) $(SHELL_MODULE_OBJECTS) $(WAYLAND_BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol.o $(TOOLKIT_LIBRARY)
	gcc $(filter %.o,$^) -o $@ $(SHELL_LIBRARIES)
	@echo "[LD] $@"

$(DESKTOP_ELF): $(call desktop_objects,$(DESKTOP_SOURCES)) $(SHELL_MODULE_OBJECTS) $(TOOLKIT_LIBRARY)
	gcc $(filter %.o,$^) -o $@ $(SHELL_LIBRARIES)
	@echo "[LD] $@"

$(FILE_EXPLORER_ELF): $(call desktop_objects,$(FILE_EXPLORER_SOURCES)) $(SHELL_MODULE_OBJECTS) $(TOOLKIT_LIBRARY)
	gcc $(filter %.o,$^) -o $@ $(SHELL_LIBRARIES)
	@echo "[LD] $@"

$(SETTINGS_ELF): $(call desktop_objects,$(SETTINGS_SOURCES)) $(SHELL_MODULE_OBJECTS) $(TOOLKIT_LIBRARY)
	gcc $(filter %.o,$^) -o $@ $(SHELL_LIBRARIES)
	@echo "[LD] $@"

$(TASK_MANAGER_ELF): $(call desktop_objects,$(TASK_MANAGER_SOURCES)) $(SHELL_MODULE_OBJECTS) $(TOOLKIT_LIBRARY)
	gcc $(filter %.o,$^) -o $@ $(SHELL_LIBRARIES)
	@echo "[LD] $@"

# The programs' freedesktop desktop entries in one boot module the kernel unpacks into /usr/share/applications (archive:applications).
$(APPLICATIONS_ARCHIVE): $(APPLICATION_ENTRIES) tools/cpio_archive.py
	@mkdir -p $(APPLICATIONS_TREE)/usr/share/applications
	cp $(APPLICATION_ENTRIES) $(APPLICATIONS_TREE)/usr/share/applications/
	python3 tools/cpio_archive.py $(APPLICATIONS_TREE) $@

$(LOGO_IMAGE): tools/make_logo_image.py docs/design/ocarina-logo-source.png
	@mkdir -p $(WAYLAND_BUILD)
	python3 tools/make_logo_image.py --size $(LOGO_IMAGE_SIZE) --output $@

$(WAYLAND_BUILD)/wayland_test.o: distribution/userspace/wayland_test/wayland_test.c $(XDG_SHELL_CLIENT_HEADER)
	gcc $(WAYLAND_CFLAGS) $(shell pkg-config --cflags wayland-client) -c $< -o $@
	@echo "[CC] $<"

$(WAYLAND_TEST_ELF): $(WAYLAND_BUILD)/wayland_test.o $(WAYLAND_BUILD)/xdg-shell-protocol.o
	gcc $^ -o $@ $(shell pkg-config --libs wayland-client)
	@echo "[LD] $@"

$(KEYMAP_COMPILER): tools/compile_keymap.c
	@mkdir -p $(WAYLAND_BUILD)
	gcc -std=c11 -O2 -Wall -Wextra $< -o $@ $(shell pkg-config --cflags --libs xkbcommon) -lz

$(KEYMAP_TREE)/usr/share/ocarina/keymaps/%.xkb.gz: $(KEYMAP_COMPILER)
	@mkdir -p $(dir $@)
	$(KEYMAP_COMPILER) $* $@

# Every shipped keymap and the layout table in one boot module the kernel unpacks (archive:keymaps).
$(KEYMAP_ARCHIVE): $(KEYMAP_FILES) $(KEYBOARD_LAYOUT_TABLE) tools/cpio_archive.py
	cp $(KEYBOARD_LAYOUT_TABLE) $(KEYMAP_TREE)/usr/share/ocarina/keyboard-layouts.table
	python3 tools/cpio_archive.py $(KEYMAP_TREE) $@

# After make iso: the release ISO plus the upstream-libwayland test client as a service (make test step 29, docs/desktop/compositor.md).
WAYLAND_TEST_ISO := ocarina-wayland-test.iso

# Without the DRM self-test: the compositor starts only after it has exited (step 3 runs it), so step 29 boots faster.
iso-wayland-test: $(WAYLAND_TEST_ELF)
	rm -rf iso-wayland-test && cp -r iso iso-wayland-test
	sed -i '\|boot():/services/drm_test|,+1d' iso-wayland-test/boot/limine/limine.conf
	cp $(WAYLAND_TEST_ELF) iso-wayland-test/usr/bin/wayland_test
	cp tools/test/services/wayland-test.service iso-wayland-test/services/wayland-test
	$(call iso_add_module,iso-wayland-test,/usr/bin/wayland_test,/usr/bin/wayland_test)
	$(call iso_add_module,iso-wayland-test,/services/wayland-test,/etc/ocarina/services/wayland-test)
	$(call iso_create,iso-wayland-test,$(WAYLAND_TEST_ISO))
	rm -rf iso-wayland-test
