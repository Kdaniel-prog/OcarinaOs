# Credits

OcarinaOs is GPL-2.0 ([LICENSE](LICENSE)). It builds on the work of the projects below. Every agent and contributor
keeps this list current: add a row when third-party code, data, fonts, icons, voices or binaries come in, and remove
the row when they leave. The *About* page in Settings will show this list (phase U1).

## Shipped in the OS image
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [Limine](https://github.com/limine-bootloader/limine) | Bootloader (BIOS + UEFI), `limine.h` boot protocol header, `BOOTX64.EFI` (also copied by the installer to the disk's ESP) | Mintsuki and contributors | BSD-2-Clause |
| [GNU C Library](https://www.gnu.org/software/libc/) | `libc.so.6`, `ld-linux-x86-64.so.2` boot modules for Linux programs (taken from the Ubuntu packages at build time) | Free Software Foundation and contributors | LGPL-2.1-or-later |
| [Wayland](https://wayland.freedesktop.org) (`libwayland-server.so.0`, `libwayland-client.so.0`, `wayland-scanner`) | Protocol, sockets and fd passing of the compositor and its clients (the UI toolkit, the test client); Ubuntu packages, taken at build time | Kristian Høgsberg and the Wayland contributors | MIT |
| [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols) (`xdg-shell.xml`) | xdg-shell glue that `wayland-scanner` generates into the compositor, the UI toolkit and the test client | the wayland-protocols contributors | MIT |
| [pixman](https://pixman.org) (`libpixman-1.so.0`) | Composition and damage regions in the compositor; all drawing in the UI toolkit | Keith Packard, Søren Sandmann Pedersen and the pixman contributors | MIT |
| [libxkbcommon](https://xkbcommon.org) (`libxkbcommon.so.0`) and [xkeyboard-config](https://gitlab.freedesktop.org/xkeyboard-config/xkeyboard-config) | Keymaps in the compositor and key translation in the UI toolkit; `tools/compile_keymap.c` compiles every layout of `distribution/desktop/keyboard_layouts.table` from xkeyboard-config at build time (the `archive:keymaps` boot module) | Ran Benita, Daniel Stone and the libxkbcommon contributors; the xkeyboard-config contributors | MIT / MIT-style (X11) |
| [libffi](https://sourceware.org/libffi/) (`libffi.so.8`) | Runtime dependency of libwayland | Anthony Green, Red Hat and the libffi contributors | MIT |
| [BusyBox](https://busybox.net) 1.36.1 (`busybox` from Ubuntu's `busybox-static` package, fetched by `tools/fetch_busybox.sh`) | Recovery shell, a module of the recovery boot entry only; source: the Ubuntu source package `busybox` | Erik Andersen, Rob Landley, Denys Vlasenko and contributors | GPL-2.0-only |
| Linux ALSA and evdev user-space ABI (`<sound/asound.h>`, `<linux/input.h>` layouts and ioctl numbers), rewritten in `kernel/drivers/audio/alsa/alsa_uapi.h` and `kernel/drivers/input/evdev/evdev.c` | Binary compatibility with alsa-lib, PipeWire, SDL and libevdev | Linus Torvalds and the Linux contributors | GPL-2.0 WITH Linux-syscall-note |
| Linux APEI ERST (`drivers/acpi/apei/erst.c`, `erst-pstore.c`, `apei-base.c`) and CPER record layout (`include/linux/cper.h`), rewritten in `kernel/vfs/pstore/backends/pstore_erst.c` | ERST instruction interpreter and pstore record format, so a Linux kernel reads our crash records | Huang Ying, Intel Corp. and the Linux contributors | GPL-2.0-only |
| [uACPI](https://github.com/uACPI/uACPI) 7.0.0 (vendored unchanged in `third_party/uacpi/`) | AML interpreter: ACPI namespace, PCI `_PRT` interrupt routing | Daniil Tatianin and the uACPI contributors | MIT |
| [Inter](https://rsms.me/inter/) 4.1 Medium, its ASCII glyphs rasterized into `distribution/desktop/splash/splash_assets.h` by `tools/make_splash_assets.py` | Boot splash text | Rasmus Andersson | SIL OFL 1.1 |
| [Inter](https://rsms.me/inter/) 4.1 variable font (`InterVariable.ttf`, unmodified, `/usr/share/fonts/inter/`; release zip checked by sha256) | All UI text of the toolkit, weights 400 to 700 and optical size through the `wght` and `opsz` axes | Rasmus Andersson | SIL OFL 1.1 (licence shipped in `/usr/share/licenses/inter/`) |
| [HarfBuzz](https://harfbuzz.github.io) 15.2.0 (`src/harfbuzz.cc` amalgamation, built into `libocarina-toolkit.so.0`; release tarball checked by sha256) | Text shaping in the UI toolkit (kerning, ligatures, variable font axes) | Behdad Esfahbod, Google, Red Hat and the HarfBuzz contributors | MIT ("Old MIT", licence shipped in `/usr/share/licenses/harfbuzz/`) |
| [FreeType](https://freetype.org) (`libfreetype.so.6`) with [libpng](http://www.libpng.org) (`libpng16.so.16`), [Brotli](https://github.com/google/brotli) (`libbrotlidec.so.1`, `libbrotlicommon.so.1`) and [bzip2](https://sourceware.org/bzip2/) (`libbz2.so.1.0`) | Glyph rasterization in the UI toolkit; the other three are FreeType's runtime dependencies (Ubuntu packages, taken at build time) | David Turner, Robert Wilhelm, Werner Lemberg; the libpng authors; Google; Julian Seward | FreeType License (FTL) / libpng-2.0 / MIT / bzip2-1.0.6 |
| [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons) (commit `e4d15ea`; the SVGs the sources name, packed into `/usr/share/ocarina/icons.pack` by `tools/pack_icons.py`) | The pointer and every icon of the toolkit, the setup wizard and the shell | Microsoft Corporation | MIT (licence text shipped in `/usr/share/licenses/fluentui-system-icons/`) |
| [NanoSVG](https://github.com/memononen/nanosvg) (commit `239e102`, vendored unchanged in `third_party/nanosvg/`) | Rasterizes the Fluent SVG icons at run time in the toolkit and the compositor (pointer) | Mikko Mononen | Zlib |
| [zlib](https://zlib.net) (`libz.so.1`) | Runtime dependency of FreeType and libpng; the compositor reads the gzip-compressed keymaps with it (Ubuntu package, taken at build time) | Jean-loup Gailly and Mark Adler | Zlib |
| [libjpeg-turbo](https://libjpeg-turbo.org) (`libjpeg.so.8`) | Decodes a JPEG account picture in the toolkit's image loader (Ubuntu package, taken at build time) | the libjpeg-turbo contributors; the Independent JPEG Group | IJG / BSD-3-Clause / Zlib; "This software is based in part on the work of the Independent JPEG Group" |
| [libxcrypt](https://github.com/besser82/libxcrypt) (`libcrypt.so.1`) | yescrypt password hashes of the setup wizard's account page (Ubuntu package, taken at build time) | Björn Esser, Zack Weinberg and the libxcrypt contributors | LGPL-2.1-or-later |
| [eSpeak NG](https://github.com/espeak-ng/espeak-ng) 1.52.0 (the unmodified `espeak-ng` program and its compiled data for the setup languages, `archive:voice`; release tarball checked by sha256; licence in `/usr/share/licenses/espeak-ng/`; corresponding source: the unmodified upstream 1.52.0 release tarball, to be offered beside every ISO release) | Read aloud: the voice service runs it as a separate program per utterance (docs/desktop/voice.md) | Reece H. Dunn, Jonathan Duddington and the eSpeak NG contributors | GPL-3.0-or-later (separate program, never linked) |
| [IANA time zone database](https://www.iana.org/time-zones) (tzdata, compiled by `zic`, `archive:zoneinfo`) | Time zones, offsets, summer time rules and the city list of the setup wizard and the clock | Paul Eggert and the tz contributors | Public domain |
| [Unicode CLDR](https://cldr.unicode.org) (cldr-json: metazones, time zone names, territories) | Time zone and country names in `/usr/share/ocarina/time-zones.table` | Unicode, Inc. and the CLDR contributors | Unicode License v3 |
| [Natural Earth](https://www.naturalearthdata.com) (`ne_50m_admin_0_countries`) | World map of the setup wizard's time zone page (`/usr/share/ocarina/world-map.svg`) | Natural Earth contributors | Public domain |

## Fetched at build time, never committed
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
| [Linux kernel](https://kernel.org) (sparse checkout in `third_party/linux/`) | Drivers, DRM allocators, scheduler, private GEM, GPUVM, drm_exec, TTM resource managers, DMA fences and reservations built against the Linux driver compatibility layer | Linus Torvalds and the Linux contributors | GPL-2.0 |

## Build tools and tests only (not shipped)
| Component | Used for | Author | License |
|-----------|----------|--------|---------|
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
| [Inter](https://rsms.me/inter/), [JetBrains Mono](https://www.jetbrains.com/lp/mono/) | UI and monospace fonts | Rasmus Andersson; JetBrains | SIL OFL 1.1 |
| [Piper](https://github.com/OHF-Voice/piper1-gpl) | Text-to-speech engine for read-aloud | Michael Hansen, Open Home Foundation | GPL-3.0-or-later (separate program, source shipped) |
| Piper voice `hu_HU-imre-medium` | Hungarian voice (male) | Piper voice trainers, [OHF voice datasets](https://github.com/OHF-Voice/voice-datasets) | CC0 |
| Piper voices `hu_HU-anna-medium`, `hu_HU-berta-medium` | Hungarian voices (female) | Piper voice trainers; base voice from **Hi-Fi TTS** reader 92 (Cori Samuel) | CC0 data; base [Hi-Fi TTS](https://www.openslr.org/109/) data **CC BY 4.0: credit "Hi-Fi TTS"** |
