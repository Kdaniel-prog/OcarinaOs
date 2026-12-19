# Opt-in: the shim and unmodified Linux 6.18 code, built against Linux's own headers (see docs/drivers/linux-driver-compatibility.md).
# The source is fetched into third_party/linux (ignored by git); the default build never needs it.

LINUX_UPSTREAM_TAG     := v6.18
LINUX_UPSTREAM_SOURCE  := third_party/linux/source
LINUX_UPSTREAM_OUTPUT  := third_party/linux/build
LINUX_UPSTREAM_ISO     := $(LINUX_UPSTREAM_OUTPUT)/ocarina-linux-compatibility.iso
# The same ISO booting with ocarina.drm=linux: Linux's DRM and virtio-gpu driver own the GPU (docs/drivers/graphics.md).
LINUX_GRAPHICS_ISO     := $(LINUX_UPSTREAM_OUTPUT)/ocarina-linux-graphics.iso
LINUX_UPSTREAM_CONFIG  := $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/linux.config
LINUX_UPSTREAM_PREPARED := $(LINUX_UPSTREAM_OUTPUT)/include/generated/autoconf.h

LINUX_SCHEDULER_PATH := drivers/gpu/drm/scheduler
LINUX_TTM_PATH := drivers/gpu/drm/ttm
LINUX_TTM_BUFFER_SOURCES := $(addprefix $(LINUX_TTM_PATH)/,ttm_tt.c ttm_bo_util.c)
LINUX_TTM_BUFFER_OBJECTS := $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_TTM_BUFFER_SOURCES))
# The DRM core (drm.o), the KMS helpers (drm_kms_helper.o) and the virtio-gpu driver, as drivers/gpu/drm/Makefile lists them (GPU-1).
LINUX_DRM_PATH := drivers/gpu/drm
LINUX_DRM_CORE_SOURCES := $(addprefix $(LINUX_DRM_PATH)/, drm_atomic.c drm_atomic_uapi.c drm_auth.c drm_blend.c \
                          drm_bridge.c drm_cache.c drm_color_mgmt.c drm_connector.c drm_crtc.c drm_displayid.c drm_drv.c \
                          drm_dumb_buffers.c drm_edid.c drm_eld.c drm_encoder.c drm_file.c drm_fourcc.c drm_framebuffer.c \
                          drm_gem.c drm_ioctl.c drm_lease.c drm_managed.c drm_mm.c drm_mode_config.c drm_mode_object.c \
                          drm_modes.c drm_modeset_lock.c drm_plane.c drm_prime.c drm_print.c drm_property.c drm_rect.c \
                          drm_syncobj.c drm_sysfs.c drm_trace_points.c drm_vblank.c drm_vblank_work.c drm_vma_manager.c \
                          drm_writeback.c drm_pci.c)
LINUX_DRM_KMS_HELPER_SOURCES := $(addprefix $(LINUX_DRM_PATH)/, drm_atomic_helper.c drm_atomic_state_helper.c \
                          drm_bridge_helper.c drm_crtc_helper.c drm_damage_helper.c drm_flip_work.c drm_format_helper.c \
                          drm_gem_atomic_helper.c drm_gem_framebuffer_helper.c drm_kms_helper_common.c drm_modeset_helper.c \
                          drm_plane_helper.c drm_probe_helper.c drm_self_refresh_helper.c drm_simple_kms_helper.c)
LINUX_VIRTIO_GPU_SOURCES := $(addprefix $(LINUX_DRM_PATH)/virtio/, virtgpu_drv.c virtgpu_kms.c virtgpu_gem.c virtgpu_vram.c \
                          virtgpu_display.c virtgpu_vq.c virtgpu_fence.c virtgpu_object.c virtgpu_debugfs.c virtgpu_plane.c \
                          virtgpu_ioctl.c virtgpu_prime.c virtgpu_trace_points.c virtgpu_submit.c)
LINUX_DRM_SOURCES := $(LINUX_DRM_CORE_SOURCES) $(LINUX_DRM_KMS_HELPER_SOURCES) $(LINUX_VIRTIO_GPU_SOURCES) \
                     $(LINUX_DRM_PATH)/drm_gem_shmem_helper.c $(LINUX_DRM_PATH)/drm_panel_orientation_quirks.c \
                     $(LINUX_DRM_PATH)/drm_exec.c $(LINUX_DRM_PATH)/drm_gpuvm.c $(LINUX_DRM_PATH)/drm_buddy.c \
                     drivers/dma-buf/dma-buf.c drivers/dma-buf/sync_file.c drivers/virtio/virtio_dma_buf.c drivers/video/hdmi.c \
                     drivers/i2c/algos/i2c-algo-bit.c
LINUX_GRAPHICS_SOURCES := $(LINUX_DRM_SOURCES) \
                          $(addprefix $(LINUX_TTM_PATH)/,ttm_resource.c ttm_range_manager.c ttm_sys_manager.c) \
                          $(addprefix $(LINUX_SCHEDULER_PATH)/,sched_main.c sched_entity.c sched_fence.c) \
                          drivers/dma-buf/dma-resv.c drivers/dma-buf/dma-fence-unwrap.c \
                          drivers/dma-buf/dma-fence.c drivers/dma-buf/dma-fence-array.c drivers/dma-buf/dma-fence-chain.c
LINUX_UPSTREAM_SPARSE_PATHS := $(addprefix /,$(LINUX_GRAPHICS_SOURCES)) '/$(LINUX_DRM_PATH)/*.h' /$(LINUX_DRM_PATH)/virtio/ \
                               $(addprefix /,$(LINUX_TTM_BUFFER_SOURCES)) /$(LINUX_TTM_PATH)/ttm_bo_internal.h /$(LINUX_TTM_PATH)/ttm_module.h \
                               /$(LINUX_SCHEDULER_PATH)/sched_internal.h /$(LINUX_SCHEDULER_PATH)/gpu_scheduler_trace.h \
                               /drivers/dma-buf/dma-buf-sysfs-stats.h /drivers/dma-buf/sync_debug.h \
                               /COPYING /Makefile /include/ /arch/x86/include/ \
                               /arch/x86/entry/syscalls/syscall_[36][24].tbl /arch/x86/tools/cpufeaturemasks.awk \
                               /scripts/syscallhdr.sh /kernel/bounds.c /kernel/time/timeconst.bc \
                               /lib/iomap.c /drivers/pci/iomap.c /drivers/pci/pci.h /lib/idr.c /lib/xarray.c /lib/radix-tree.[ch] \
                               /lib/scatterlist.c /lib/refcount.c /lib/find_bit.c /lib/bitmap.c /lib/hweight.c \
                               /lib/nlattr.c /lib/rhashtable.c /lib/rbtree.c /lib/timerqueue.c /lib/ctype.c /lib/ratelimit.c /lib/math/gcd.c \
                               /lib/sort.c /lib/list_sort.c /lib/bsearch.c /lib/hexdump.c /lib/iomap_copy.c /lib/bcd.c /lib/crypto/aes.c /lib/crypto/aesgcm.c /lib/crypto/gf128mul.c /lib/crypto/arc4.c /lib/crypto/utils.c /lib/crypto/memneq.c \
                               /lib/crc/crc32-main.c /lib/crc/gen_crc32table.c \
                               /drivers/virtio/ /drivers/char/hw_random/virtio-rng.c \
                               /net/wireless/ /net/mac80211/ /drivers/net/wireless/virtual/mac80211_hwsim.[ch] \
                               /drivers/net/wireless/intel/iwlwifi/ /drivers/net/wireless/realtek/rtw88/ \
                               /drivers/net/wireless/realtek/rtw89/ /drivers/net/wireless/mediatek/mt76/
LINUX_UPSTREAM_SOURCES := $(LINUX_GRAPHICS_SOURCES) lib/iomap.c drivers/pci/iomap.c lib/idr.c lib/xarray.c lib/radix-tree.c \
                          lib/scatterlist.c lib/refcount.c lib/find_bit.c lib/bitmap.c lib/hweight.c \
                          lib/nlattr.c lib/rhashtable.c lib/rbtree.c lib/timerqueue.c lib/ctype.c lib/ratelimit.c lib/math/gcd.c \
                          lib/sort.c lib/list_sort.c lib/bsearch.c lib/hexdump.c lib/iomap_copy.c lib/bcd.c lib/crypto/aes.c lib/crypto/aesgcm.c lib/crypto/gf128mul.c lib/crypto/arc4.c lib/crypto/utils.c lib/crypto/memneq.c lib/crc/crc32-main.c \
                          drivers/virtio/virtio.c drivers/virtio/virtio_anchor.c drivers/virtio/virtio_ring.c \
                          drivers/virtio/virtio_pci_common.c drivers/virtio/virtio_pci_modern.c \
                          drivers/virtio/virtio_pci_modern_dev.c drivers/char/hw_random/virtio-rng.c
# cfg80211 + mac80211 + mac80211_hwsim (stage 3, see docs/drivers/linux-driver-compatibility.md "Wi-Fi").
LINUX_CFG80211_SOURCES := $(addprefix net/wireless/, core.c sysfs.c radiotap.c util.c reg.c scan.c nl80211.c mlme.c \
                          ibss.c sme.c chan.c ethtool.c mesh.c ap.c ocb.c pmsr.c)
LINUX_MAC80211_SOURCES := $(addprefix net/mac80211/, main.c status.c driver-ops.c sta_info.c wep.c aead_api.c wpa.c \
                          scan.c offchannel.c ht.c agg-tx.c agg-rx.c vht.c he.c s1g.c ibss.c iface.c link.c rate.c \
                          michael.c tkip.c aes_cmac.c aes_gmac.c fils_aead.c cfg.c ethtool.c rx.c spectmgmt.c tx.c \
                          key.c util.c parse.c wme.c chan.c mlme.c tdls.c ocb.c airtime.c eht.c wbrf.c \
                          rc80211_minstrel_ht.c)
LINUX_WIRELESS_SOURCES := $(LINUX_CFG80211_SOURCES) $(LINUX_MAC80211_SOURCES) drivers/net/wireless/virtual/mac80211_hwsim.c
LINUX_WIRELESS_OBJECTS := $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_WIRELESS_SOURCES))
LINUX_UPSTREAM_OBJECTS := $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_UPSTREAM_SOURCES))
LINUX_UPSTREAM_OBJECTS += $(LINUX_UPSTREAM_OUTPUT)/ttm_buffers.o
LINUX_UPSTREAM_COMBINED := $(LINUX_UPSTREAM_OUTPUT)/linux.o
LINUX_SHIM_OBJECTS     := $(addprefix $(LINUX_UPSTREAM_OUTPUT)/driver_compatibility/, \
            $(addprefix runtime/, string.o format.o printk.o random.o scheduling.o rcu.o timer.o workqueue.o time.o firmware.o \
                hw_random.o notifier.o crypto.o module.o kthread.o seq_file.o processor.o) \
            $(addprefix memory/, memory.o io.o dma.o page.o page_pool.o mapping.o user_memory.o) \
            $(addprefix device/, device.o pci.o pci_vectors.o interrupt.o i2c.o i2c_bit_self_test.o) \
            $(addprefix filesystem/, file.o shmem.o) \
            $(addprefix network/, skbuff.o netdevice.o napi.o netlink.o) \
            $(addprefix graphics/, graphics.o graphics_address.o graphics_memory.o graphics_backing.o))

# Search order of Kbuild's LINUXINCLUDE; the shim's include/ comes first so it can replace single arch headers.
LINUX_UPSTREAM_INCLUDE_DIRECTORIES := $(LINUX_UPSTREAM_SOURCE)/arch/x86/include \
            $(LINUX_UPSTREAM_OUTPUT)/arch/x86/include/generated $(LINUX_UPSTREAM_SOURCE)/include $(LINUX_UPSTREAM_OUTPUT)/include \
            $(LINUX_UPSTREAM_SOURCE)/arch/x86/include/uapi $(LINUX_UPSTREAM_OUTPUT)/arch/x86/include/generated/uapi \
            $(LINUX_UPSTREAM_SOURCE)/include/uapi $(LINUX_UPSTREAM_OUTPUT)/include/generated/uapi
LINUX_UPSTREAM_FORCED_INCLUDES := -include $(LINUX_UPSTREAM_SOURCE)/include/linux/kconfig.h \
                                  -include $(LINUX_UPSTREAM_SOURCE)/include/linux/compiler_types.h
# Kbuild's code-generation flags for x86-64; they must match because the headers' inline assembly assumes them.
LINUX_UPSTREAM_BASE_CFLAGS := $(LINUX_COMPATIBILITY_BASE_CFLAGS) -fshort-wchar -funsigned-char -fno-asynchronous-unwind-tables \
            -mno-3dnow -mno-avx -fno-jump-tables -fno-stack-check -I$(LINUX_COMPATIBILITY_DIRECTORY)/include
# The shim is our code: every warning stops the build. Linux headers are system headers for it.
LINUX_SHIM_CFLAGS      := $(LINUX_UPSTREAM_BASE_CFLAGS) -Wall -Wextra -Werror \
            -iquote kernel $(addprefix -isystem ,$(LINUX_UPSTREAM_INCLUDE_DIRECTORIES)) $(LINUX_UPSTREAM_FORCED_INCLUDES)
# Upstream warnings stay visible but are not counted by the warning ratchet; the -Wno set is Kbuild's.
LINUX_UPSTREAM_CFLAGS  := $(LINUX_UPSTREAM_BASE_CFLAGS) -Wall -Wno-pointer-sign -Wno-format-security -Wno-trigraphs \
            -Wno-frame-address -Wno-address-of-packed-member -Wno-unused-but-set-variable -Wno-unused-const-variable \
            -Wno-dangling-pointer -Wno-stringop-truncation -Wno-array-bounds -Wno-alloc-size-larger-than \
            $(addprefix -I,$(LINUX_UPSTREAM_INCLUDE_DIRECTORIES)) $(LINUX_UPSTREAM_FORCED_INCLUDES)

.PHONY: linux-compatibility-fetch linux-compatibility-iso

# Use upstream translation-table allocation and CPU buffer mappings without Linux swap or shmem.
LINUX_TTM_BUFFER_API := ttm_tt_create ttm_tt_destroy ttm_tt_init ttm_sg_tt_init ttm_mem_io_reserve ttm_mem_io_free \
    ttm_bo_vmap ttm_bo_vunmap ttm_bo_kmap ttm_bo_kunmap ttm_io_prot
$(LINUX_TTM_BUFFER_OBJECTS): LINUX_EXTRA_CFLAGS = -ffunction-sections -fdata-sections
$(LINUX_UPSTREAM_OUTPUT)/ttm_buffers.o: $(LINUX_TTM_BUFFER_OBJECTS) $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/upstream.mk
	$(LD) -r --gc-sections $(addprefix --undefined=,$(LINUX_TTM_BUFFER_API)) -o $@.whole $(LINUX_TTM_BUFFER_OBJECTS)
	x86_64-linux-gnu-objcopy --strip-unneeded $@.whole $@
	rm $@.whole

# Real Wi-Fi drivers, all linked into the ISO; kbuild_objects.sh reads their Kbuild Makefiles.
LINUX_LINKED_WIFI_DRIVER_DIRECTORIES := drivers/net/wireless/realtek/rtw88 drivers/net/wireless/realtek/rtw89 \
                                        drivers/net/wireless/intel/iwlwifi drivers/net/wireless/mediatek/mt76
LINUX_WIFI_DRIVER_LIST := $(LINUX_UPSTREAM_OUTPUT)/wifi_drivers.mk
ifneq ($(filter linux-compatibility-iso,$(MAKECMDGOALS)),)
-include $(LINUX_WIFI_DRIVER_LIST)
endif
LINUX_LINKED_WIFI_DRIVER_OBJECTS   = $(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_LINKED_WIFI_DRIVER_SOURCES))
$(LINUX_UPSTREAM_OUTPUT)/drivers/net/wireless/intel/%.o: \
    LINUX_EXTRA_CFLAGS = -I$(LINUX_UPSTREAM_SOURCE)/drivers/net/wireless/intel/iwlwifi
$(LINUX_UPSTREAM_OUTPUT)/drivers/net/wireless/mediatek/%.o: \
    LINUX_EXTRA_CFLAGS = -I$(LINUX_UPSTREAM_SOURCE)/drivers/net/wireless/mediatek/mt76

$(LINUX_WIFI_DRIVER_LIST): $(addprefix $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/, kbuild_objects.sh linux.config) \
                           $(LINUX_UPSTREAM_SOURCE)/.fetched
	@mkdir -p $(dir $@)
	bash $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/kbuild_objects.sh $(LINUX_UPSTREAM_SOURCE) $(LINUX_UPSTREAM_CONFIG) \
		LINUX_LINKED_WIFI_DRIVER_SOURCES $(LINUX_LINKED_WIFI_DRIVER_DIRECTORIES) >$@

linux-compatibility-fetch:
	bash $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/fetch.sh $(LINUX_UPSTREAM_TAG) $(LINUX_UPSTREAM_SOURCE) \
		$(LINUX_UPSTREAM_SPARSE_PATHS)

$(LINUX_UPSTREAM_PREPARED): $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/prepare.sh $(LINUX_UPSTREAM_CONFIG) \
                            $(LINUX_UPSTREAM_SOURCE)/.fetched
	bash $< $(LINUX_UPSTREAM_SOURCE) $(LINUX_UPSTREAM_OUTPUT) $(LINUX_UPSTREAM_CONFIG) \
		$(LINUX_COMPATIBILITY_DIRECTORY)/include $(CC)
	@echo "[GEN] Linux $(LINUX_UPSTREAM_TAG) generated headers"

$(LINUX_SHIM_OBJECTS): $(LINUX_UPSTREAM_OUTPUT)/driver_compatibility/%.o: $(LINUX_COMPATIBILITY_DIRECTORY)/%.c $(LINUX_UPSTREAM_PREPARED)
	@mkdir -p $(dir $@)
	$(CC) $(LINUX_SHIM_CFLAGS) -DKBUILD_MODNAME='"linux_compatibility"' -D__KBUILD_MODNAME=kmod_linux_compatibility \
		-DKBUILD_MODFILE='"linux_compatibility"' \
		-c $< -o $@
	@echo "[CC] $< (shim, Linux $(LINUX_UPSTREAM_TAG) headers)"

# Kbuild names a built-in object after its module; files of a multi-file module set LINUX_MODULE_NAME.
$(LINUX_UPSTREAM_OUTPUT)/%.o: LINUX_MODULE_NAME = $(subst -,_,$(basename $(notdir $<)))
$(addprefix $(LINUX_UPSTREAM_OUTPUT)/drivers/virtio/, virtio_pci_common.o virtio_pci_modern.o): LINUX_MODULE_NAME = virtio_pci
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_DRM_CORE_SOURCES)): LINUX_MODULE_NAME = drm
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_DRM_KMS_HELPER_SOURCES)): LINUX_MODULE_NAME = drm_kms_helper
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_VIRTIO_GPU_SOURCES)): LINUX_MODULE_NAME = virtio_gpu
$(LINUX_UPSTREAM_OUTPUT)/$(LINUX_DRM_PATH)/drm_gem_shmem_helper.o: LINUX_MODULE_NAME = drm_shmem_helper
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_CFG80211_SOURCES)): LINUX_MODULE_NAME = cfg80211
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_MAC80211_SOURCES)): LINUX_MODULE_NAME = mac80211
$(patsubst %.c,$(LINUX_UPSTREAM_OUTPUT)/%.o,$(LINUX_MAC80211_SOURCES)): LINUX_EXTRA_CFLAGS = -DDEBUG
$(LINUX_UPSTREAM_OUTPUT)/lib/crc/crc32-main.o: LINUX_MODULE_NAME = crc32
$(LINUX_UPSTREAM_OUTPUT)/lib/crc/crc32-main.o: LINUX_EXTRA_CFLAGS = -I$(LINUX_UPSTREAM_OUTPUT)/lib/crc
$(LINUX_UPSTREAM_OUTPUT)/%.o: $(LINUX_UPSTREAM_SOURCE)/%.c $(LINUX_UPSTREAM_PREPARED)
	@mkdir -p $(dir $@)
	$(CC) $(LINUX_UPSTREAM_CFLAGS) $(LINUX_EXTRA_CFLAGS) -DKBUILD_MODNAME='"$(LINUX_MODULE_NAME)"' -D__KBUILD_MODNAME=kmod_$(LINUX_MODULE_NAME) \
		-DKBUILD_BASENAME='"$(subst -,_,$(basename $(notdir $<)))"' -DKBUILD_MODFILE='"$(LINUX_MODULE_NAME)"' -c $< -o $@
	@echo "[CC] $< (Linux $(LINUX_UPSTREAM_TAG))"

-include $(LINUX_TTM_BUFFER_OBJECTS:.o=.d) $(LINUX_SHIM_OBJECTS:.o=.d) $(LINUX_UPSTREAM_OBJECTS:.o=.d) $(LINUX_WIRELESS_OBJECTS:.o=.d) \
         $(LINUX_LINKED_WIFI_DRIVER_OBJECTS:.o=.d)

# Shim and upstream objects become one relocatable object whose symbols cannot collide with the kernel's.
$(LINUX_UPSTREAM_COMBINED): $(LINUX_SHIM_OBJECTS) $(LINUX_UPSTREAM_OBJECTS) $(LINUX_WIRELESS_OBJECTS) $(LINUX_LINKED_WIFI_DRIVER_OBJECTS) $(OBJS) \
                            $(addprefix $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/, isolate.sh linux.ld)
	$(LD) -r -T $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/linux.ld -o $@.whole $(LINUX_SHIM_OBJECTS) $(LINUX_UPSTREAM_OBJECTS) \
		$(LINUX_WIRELESS_OBJECTS) $(LINUX_LINKED_WIFI_DRIVER_OBJECTS)
	bash $(LINUX_COMPATIBILITY_DIRECTORY)/upstream/isolate.sh $@.whole $@ $(OBJS)
	rm $@.whole

# cfg80211's regulatory database from the Ubuntu wireless-regdb package (ISC), fetched like the test packages, never committed.
LINUX_REGULATORY_DATABASE := $(LINUX_UPSTREAM_OUTPUT)/regulatory.db
$(LINUX_REGULATORY_DATABASE):
	@mkdir -p $(LINUX_UPSTREAM_OUTPUT)/wireless-regdb
	cd $(LINUX_UPSTREAM_OUTPUT)/wireless-regdb && apt-get download wireless-regdb >/dev/null
	dpkg-deb --fsys-tarfile $(LINUX_UPSTREAM_OUTPUT)/wireless-regdb/wireless-regdb_*.deb | tar -xO ./lib/firmware/regulatory.db >$@
	rm -rf $(LINUX_UPSTREAM_OUTPUT)/wireless-regdb

linux-compatibility-iso: iso $(LINUX_UPSTREAM_COMBINED) $(LINUX_REGULATORY_DATABASE)
	rm -rf $(LINUX_UPSTREAM_OUTPUT)/iso
	cp -r iso $(LINUX_UPSTREAM_OUTPUT)/iso
	$(call iso_add_test_service,$(LINUX_UPSTREAM_OUTPUT)/iso)
	mkdir -p $(LINUX_UPSTREAM_OUTPUT)/iso/lib/firmware
	cp $(LINUX_REGULATORY_DATABASE) $(LINUX_UPSTREAM_OUTPUT)/iso/lib/firmware/
	$(call iso_add_module,$(LINUX_UPSTREAM_OUTPUT)/iso,/lib/firmware/regulatory.db,firmware:regulatory.db)
	bash tools/link_kernel.sh $(LINUX_UPSTREAM_OUTPUT)/iso/kernel/ocarina.elf $(LDFLAGS) \
		--defsym=jiffies=tick_count --defsym=jiffies_64=tick_count $(OBJS) $(LINUX_UPSTREAM_COMBINED) $(LINUX_COMPATIBILITY_LIBRARY)
	$(call iso_create,$(LINUX_UPSTREAM_OUTPUT)/iso,$(LINUX_UPSTREAM_ISO))
	$(call iso_set_command_line,$(LINUX_UPSTREAM_OUTPUT)/iso,ocarina.drm=linux)
	$(call iso_create,$(LINUX_UPSTREAM_OUTPUT)/iso,$(LINUX_GRAPHICS_ISO))
	@echo "[ISO] $(LINUX_UPSTREAM_ISO) and $(LINUX_GRAPHICS_ISO) ready."
