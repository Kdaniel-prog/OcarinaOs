# Bluetooth on the Linux-compat ISO: Linux 6.18 net/bluetooth, btusb with its vendor helpers, hci_vhci, the HID and input
# cores for HIDP and uhid, and the ECDH code SMP needs (see docs/drivers/bluetooth.md). Included by upstream.mk.

LINUX_BLUETOOTH_DIRECTORIES := net/bluetooth drivers/bluetooth drivers/hid drivers/input
LINUX_BLUETOOTH_LIBRARY_SOURCES := crypto/ecc.c crypto/ecdh.c crypto/ecdh_helper.c lib/crc/crc16.c lib/kstrtox.c
LINUX_UPSTREAM_SPARSE_PATHS += /net/bluetooth/ /drivers/bluetooth/ \
                               $(addprefix /drivers/hid/,Makefile hid-core.c hid-input.c hid-quirks.c hid-generic.c uhid.c hid-ids.h) \
                               $(addprefix /drivers/input/,Makefile input.c input-compat.[ch] input-mt.c input-poller.[ch] \
                                   input-core-private.h ff-core.c) \
                               $(addprefix /,$(LINUX_BLUETOOTH_LIBRARY_SOURCES)) /crypto/ecc_curve_defs.h /lib/kstrtox.h
LINUX_SHIM_OBJECTS += $(addprefix $(LINUX_UPSTREAM_OUTPUT)/driver_compatibility/, \
            $(addprefix network/socket/, socket.o socket_generic.o) network/algorithm/algorithm_socket.o $(addprefix device/, character_device.o input.o property.o) \
            $(addprefix system_call/, poll_forward.o user_access.o) $(addprefix runtime/, crypto_kpp.o synchronization.o))

LINUX_BLUETOOTH_DRIVER_LIST := $(LINUX_UPSTREAM_OUTPUT)/bluetooth_drivers.mk
ifneq ($(filter linux-compatibility-iso,$(MAKECMDGOALS)),)
-include $(LINUX_BLUETOOTH_DRIVER_LIST)
endif
# Touchscreen property parsing has no user on this image.
LINUX_BLUETOOTH_UNUSED := drivers/input/touchscreen.c drivers/input/touch-overlay.c \
                          $(addprefix drivers/bluetooth/,btusb.c btintel.c btbcm.c btrtl.c btmtk.c)
LINUX_BLUETOOTH_OBJECTS = $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(filter-out $(LINUX_BLUETOOTH_UNUSED), \
                              $(LINUX_BLUETOOTH_SOURCES)) $(LINUX_BLUETOOTH_LIBRARY_SOURCES))
$(LINUX_UPSTREAM_OUTPUT)/crypto/ecc.o: LINUX_MODULE_NAME = ecc
$(addprefix $(LINUX_UPSTREAM_OUTPUT)/crypto/,ecdh.o ecdh_helper.o): LINUX_MODULE_NAME = ecdh_generic
$(LINUX_UPSTREAM_OUTPUT)/lib/crc/crc16.o: LINUX_MODULE_NAME = crc16
$(LINUX_UPSTREAM_OUTPUT)/lib/kstrtox.o: LINUX_MODULE_NAME = kstrtox

$(LINUX_BLUETOOTH_DRIVER_LIST): $(addprefix $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/, kbuild_objects.sh linux.config) \
                                $(LINUX_UPSTREAM_SOURCE)/.fetched
	@mkdir -p $(dir $@)
	bash $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/kbuild_objects.sh $(LINUX_UPSTREAM_SOURCE) $(LINUX_UPSTREAM_CONFIG) \
		LINUX_BLUETOOTH_SOURCES $(LINUX_BLUETOOTH_DIRECTORIES) >$@
