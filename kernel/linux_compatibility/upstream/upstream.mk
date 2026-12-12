# Opt-in proof: unmodified Linux 6.12 drivers built against the shim (see docs/drivers/linux-driver-compatibility.md).
# The source is fetched into third_party/linux (ignored by git); the default build never needs it.

LINUX_UPSTREAM_TAG     := v6.12
LINUX_UPSTREAM_SOURCE  := third_party/linux/source
LINUX_UPSTREAM_OUTPUT  := third_party/linux/build
LINUX_UPSTREAM_ISO     := $(LINUX_UPSTREAM_OUTPUT)/ocarina-linux-compatibility.iso
LINUX_UPSTREAM_SPARSE_PATHS := /drivers/virtio/ /drivers/char/hw_random/virtio-rng.c \
                               '/include/linux/virtio*.h' '/include/uapi/linux/virtio*.h' /COPYING
LINUX_UPSTREAM_SOURCES := drivers/virtio/virtio.c drivers/virtio/virtio_anchor.c drivers/virtio/virtio_ring.c \
                          drivers/virtio/virtio_pci_common.c drivers/virtio/virtio_pci_modern.c \
                          drivers/virtio/virtio_pci_modern_dev.c drivers/char/hw_random/virtio-rng.c
LINUX_UPSTREAM_OBJECTS := $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_UPSTREAM_SOURCES))

# Upstream warnings stay visible but are not counted by the warning ratchet (smoke test step 1 never builds this).
LINUX_UPSTREAM_CFLAGS  := $(LINUX_COMPATIBILITY_BASE_CFLAGS) -Wall \
                          -I$(LINUX_UPSTREAM_SOURCE)/include -I$(LINUX_UPSTREAM_SOURCE)/include/uapi

.PHONY: linux-compatibility-fetch linux-compatibility-iso linux-compatibility-test

linux-compatibility-fetch:
	bash $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/fetch.sh $(LINUX_UPSTREAM_TAG) $(LINUX_UPSTREAM_SOURCE) \
		$(LINUX_UPSTREAM_SPARSE_PATHS)

$(LINUX_UPSTREAM_OUTPUT)/%.o: $(LINUX_UPSTREAM_SOURCE)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LINUX_UPSTREAM_CFLAGS) -DKBUILD_MODNAME='"$(subst -,_,$(basename $(notdir $<)))"' -c $< -o $@
	@echo "[CC] $< (Linux $(LINUX_UPSTREAM_TAG))"

-include $(LINUX_UPSTREAM_OBJECTS:.o=.d)

linux-compatibility-iso: iso $(LINUX_UPSTREAM_OBJECTS)
	rm -rf $(LINUX_UPSTREAM_OUTPUT)/iso
	cp -r iso $(LINUX_UPSTREAM_OUTPUT)/iso
	$(LD) $(LDFLAGS) -o $(LINUX_UPSTREAM_OUTPUT)/iso/kernel/ocarina.elf \
		$(OBJS) $(LINUX_UPSTREAM_OBJECTS) $(LINUX_COMPATIBILITY_LIBRARY)
	$(call iso_create,$(LINUX_UPSTREAM_OUTPUT)/iso,$(LINUX_UPSTREAM_ISO))
	@echo "[ISO] $(LINUX_UPSTREAM_ISO) ready."

linux-compatibility-test: linux-compatibility-fetch
	bash tools/test/linux_compatibility_test.sh
