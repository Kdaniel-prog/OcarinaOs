# Credits

OcarinaOs is GPL-2.0 ([LICENSE](LICENSE)). It builds on the work of the projects below. Every agent and contributor
keeps this list current: add a row when third-party code, data, fonts, icons, voices or binaries come in, and remove
the row when they leave. The *About* page in Settings will show this list (phase U1).

## Shipped in the OS image
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [Limine](https://github.com/limine-bootloader/limine) | Bootloader (BIOS + UEFI), `limine.h` boot protocol header, `BOOTX64.EFI` (also copied by the installer to the disk's ESP) | Mintsuki and contributors | BSD-2-Clause |
| [GNU C Library](https://www.gnu.org/software/libc/) | `libc.so.6`, `ld-linux-x86-64.so.2` boot modules for Linux programs (taken from the Ubuntu packages at build time) | Free Software Foundation and contributors | LGPL-2.1-or-later |
| [BusyBox](https://busybox.net) 1.36.1 (`busybox` from Ubuntu's `busybox-static` package, fetched by `tools/fetch_busybox.sh`) | Recovery shell, a module of the recovery boot entry only; source: the Ubuntu source package `busybox` | Erik Andersen, Rob Landley, Denys Vlasenko and contributors | GPL-2.0-only |
| Linux ALSA and evdev user-space ABI (`<sound/asound.h>`, `<linux/input.h>` layouts and ioctl numbers), rewritten in `kernel/drivers/audio/alsa_uapi.h` and `kernel/drivers/input/evdev.c` | Binary compatibility with alsa-lib, PipeWire, SDL and libevdev | Linus Torvalds and the Linux contributors | GPL-2.0 WITH Linux-syscall-note |
| Linux APEI ERST (`drivers/acpi/apei/erst.c`, `erst-pstore.c`, `apei-base.c`) and CPER record layout (`include/linux/cper.h`), rewritten in `kernel/vfs/pstore_erst.c` | ERST instruction interpreter and pstore record format, so a Linux kernel reads our crash records | Huang Ying, Intel Corp. and the Linux contributors | GPL-2.0-only |
| [uACPI](https://github.com/uACPI/uACPI) 7.0.0 (vendored unchanged in `third_party/uacpi/`) | AML interpreter: ACPI namespace, PCI `_PRT` interrupt routing | Daniil Tatianin and the uACPI contributors | MIT |
| UI font atlases `kernel/include/assets/fonts/font14.h`, `font22.h` | Kernel and early UI text | **Unknown source font; verify or re-bake from Inter before release** | to be checked |

## Fetched at build time, never committed
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [Linux kernel](https://kernel.org) (sparse checkout in `third_party/linux/`) | Drivers, DRM allocators, scheduler, private GEM, GPUVM, drm_exec, TTM resource managers, DMA fences and reservations built against the Linux driver compatibility layer | Linus Torvalds and the Linux contributors | GPL-2.0 |

## Build tools and tests only (not shipped)
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [stb_truetype](https://github.com/nothings/stb) | `tools/bakefont` glyph rasterizer | Sean Barrett | Public domain / MIT |
| [BusyBox](https://busybox.net), [dosfstools](https://github.com/dosfstools/dosfstools), [mtools](https://www.gnu.org/software/mtools/) | Test disks in `make test` (Ubuntu packages) | their authors | GPL-2.0 / GPL-3.0 / GPL-3.0 |
| [iw](https://wireless.docs.kernel.org/en/latest/en/users/documentation/iw.html), [libnl](https://github.com/thom311/libnl) | Step-14 Wi-Fi test disk in `make test` (Ubuntu packages) | Johannes Berg and contributors; Thomas Graf and contributors | ISC / LGPL-2.1 |
| [hostapd and wpa_supplicant](https://w1.fi), [OpenSSL](https://www.openssl.org), with their Ubuntu runtime dependencies (D-Bus, systemd, pcsc-lite, libcap, libgcrypt, lz4, xz, zstd) | Step-14 Wi-Fi association test disk in `make test` (Ubuntu packages) | Jouni Malinen and contributors; the OpenSSL Project; their authors | BSD-3-Clause / Apache-2.0 / various free licenses |
| [wireless-regdb](https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git) | `regulatory.db` packed into the Linux-compat ISO as `/lib/firmware/regulatory.db` (Ubuntu package, fetched at build time) | Seth Forshee, Chen-Yu Tsai and contributors | ISC |
| [ACPICA iasl](https://github.com/acpica/acpica) | Compiles the step-18 test SSDT in `make test` (Ubuntu `acpica-tools`, not shipped) | Intel Corporation and contributors | BSD-3-Clause / GPL-2.0 dual |
| [Mesa](https://mesa3d.org), [libglvnd](https://gitlab.freedesktop.org/glvnd/libglvnd), [Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader), [LLVM](https://llvm.org), [glslang](https://github.com/KhronosGroup/glslang), [dash](http://gondor.apana.org.au/~herbert/dash/), with their Ubuntu runtime dependencies | Step-13 Mesa test disk and optional live graphics ISOs (Ubuntu packages) | their authors | MIT / MIT-style / Apache-2.0 / Apache-2.0 with LLVM exception / BSD-3-Clause and others / BSD-3-Clause |
| [Wine](https://www.winehq.org), [libunwind](https://github.com/libunwind/libunwind), [XZ Utils](https://tukaani.org/xz/) (liblzma), [mingw-w64](https://www.mingw-w64.org) and [GCC](https://gcc.gnu.org) cross compiler | Step-18 Wine test disk in `make test` (Ubuntu packages, downloaded at test time, never committed) | their authors | LGPL-2.1-or-later / MIT / 0BSD and public domain / ZPL-2.1 and public domain / GPL-3.0 with GCC runtime exception |
| [cppcheck](https://cppcheck.sourceforge.io), [Sparse](https://sparse.docs.kernel.org), [Clang and libFuzzer](https://llvm.org) | `make analyze` and `make fuzz-*` (Ubuntu packages) | Daniel Marjamaki and contributors; Linus Torvalds, Josh Triplett and contributors; LLVM contributors | GPL-3.0-or-later / MIT / Apache-2.0 with LLVM exception |
| [ACPICA](https://www.acpica.org) `iasl` (Ubuntu `acpica-tools`) | Compiling the `make test` ACPI test tables | Intel Corporation and ACPICA contributors | BSD-3-Clause / GPL-2.0 (dual) |
| [QEMU](https://www.qemu.org), [OVMF](https://github.com/tianocore/edk2) | Running the smoke tests | QEMU and TianoCore contributors | GPL-2.0 / BSD-2-Clause-Patent |

## Design documents (`docs/design/`, not shipped)
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons) (commit `e4d15ea`), [cc0-fluent-icons](https://github.com/luisrguerra/cc0-fluent-icons) | Icons in the UI mockups (`docs/design/icons/`, one source line per file in its `SOURCES.md`, MIT text in `LICENSE-fluentui-system-icons.txt`); cc0-fluent-icons only for the plain colour folder | Microsoft Corporation; Luis Guerra | MIT (keep the licence text) / CC0-1.0 |
| [Natural Earth](https://www.naturalearthdata.com) (`ne_50m_admin_0_countries`, `ne_10m_time_zones`, `ne_110m_populated_places_simple`) | World map and time-zone bands in the setup mockup (`docs/design/world-timezones.svg`) | Natural Earth contributors | Public domain |

## Chosen for the UI phase (credit when they land)
| Component | Used for | Author | License and obligation |
|-----------|----------|--------|------------------------|
| [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons) | Icon set of the shell and apps (colour icons and glyphs) | Microsoft Corporation | MIT: ship the licence text with the icons |
| [IANA time zone database](https://www.iana.org/time-zones) (tzdata) | Time zones, offsets, summer time rules and city list of the setup wizard and the clock | Paul Eggert and the tz contributors | Public domain |
| [Natural Earth](https://www.naturalearthdata.com) | World map and time-zone bands of the setup wizard's time zone page | Natural Earth contributors | Public domain |
| [Inter](https://rsms.me/inter/), [JetBrains Mono](https://www.jetbrains.com/lp/mono/) | UI and monospace fonts | Rasmus Andersson; JetBrains | SIL OFL 1.1 |
| [Piper](https://github.com/OHF-Voice/piper1-gpl) | Text-to-speech engine for read-aloud | Michael Hansen, Open Home Foundation | GPL-3.0-or-later (separate program, source shipped) |
| Piper voice `hu_HU-imre-medium` | Hungarian voice (male) | Piper voice trainers, [OHF voice datasets](https://github.com/OHF-Voice/voice-datasets) | CC0 |
| Piper voices `hu_HU-anna-medium`, `hu_HU-berta-medium` | Hungarian voices (female) | Piper voice trainers; base voice from **Hi-Fi TTS** reader 92 (Cori Samuel) | CC0 data; base [Hi-Fi TTS](https://www.openslr.org/109/) data **CC BY 4.0: credit "Hi-Fi TTS"** |
