# Phase 18 — Build-time Font Atlas Baker

Converts `.ttf` font files into C header arrays that the kernel can blit
directly — no floating-point, no heap allocation, no stb_truetype at runtime.

## Why build-time baking?

The kernel is compiled with `-mno-mmx -mno-sse -mno-sse2 -mno-80387`.
stb_truetype uses heavy floating-point internally. Running it at kernel time
is not feasible. Instead we run it once on the **host** at build time and
embed the pre-rasterised glyph coverage values as static C arrays.

## What you get

| Output header | Content |
|---|---|
| `include/assets/font_ui16.h` | 16 px body text (Inter Regular or similar) |
| `include/assets/font_ui32.h` | 32 px heading text |
| `include/assets/icons20.h`   | 20 px icon glyphs from an icon font (Phosphor, Material) |

Each header contains:
- `uint8_t atlas_pixels[ATLAS_H][ATLAS_W]` — 8-bit alpha coverage per pixel
- `struct glyph_info glyphs[N_GLYPHS]`    — x/y/w/h/advance per codepoint
- `int atlas_w, atlas_h`                  — atlas dimensions

The kernel renderer (`hal/font_atlas.c`) blits from these arrays onto the
framebuffer or canvas using integer alpha blending.

## Setup

### 1. Install font files

Download two free fonts (OFL / Apache 2 licensed):

```sh
# Inter Regular — clean sans-serif for body text
wget -O tools/bakefont/inter_regular.ttf \
     "https://github.com/rsms/inter/releases/download/v4.0/Inter-4.0.zip"
# (extract Inter-Regular.ttf from the zip)

# Phosphor Icons — icon font (WiFi, BT, Volume, LAN, Close, Folder, ...)
wget -O tools/bakefont/phosphor.ttf \
     "https://github.com/phosphor-icons/web/raw/master/src/regular/Phosphor.ttf"
```

### 2. Build the baker (host machine, needs libm)

```sh
cd tools/bakefont
gcc -O2 -o bakefont bakefont.c -lm
```

### 3. Run the baker

```sh
./bakefont inter_regular.ttf  16 "!\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_\`abcdefghijklmnopqrstuvwxyz{|}~" ../../include/assets/font_ui16.h
./bakefont inter_regular.ttf  32 "ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz0123456789.,!?" ../../include/assets/font_ui32.h
./bakefont phosphor.ttf       20 "\ue000\ue001\ue002\ue003\ue004\ue005\ue006\ue007\ue008\ue009\ue00a\ue00b\ue00c\ue00d\ue00e\ue00f" ../../include/assets/icons20.h
```

### 4. Rebuild the kernel

```sh
make clean && make && make iso
```

## Icon codepoints (Phosphor Regular)

| Icon | Codepoint | Use |
|---|---|---|
| WiFi off | U+E000 | Taskbar tray |
| WiFi low | U+E001 | Taskbar tray |
| WiFi full | U+E002 | Taskbar tray |
| Bluetooth | U+E003 | Taskbar tray |
| Volume mute | U+E004 | Taskbar tray |
| Volume low | U+E005 | Taskbar tray |
| Volume high | U+E006 | Taskbar tray |
| LAN / ethernet | U+E007 | Taskbar tray |
| Close (×) | U+E008 | Window chrome |
| Minimize (−) | U+E009 | Window chrome |
| Maximize (□) | U+E00A | Window chrome |
| Folder | U+E00B | Desktop icon |
| Terminal | U+E00C | Desktop icon |
| Settings | U+E00D | Desktop icon |
| Clock | U+E00E | Taskbar clock |
| User | U+E00F | Taskbar / login |

Adjust codepoints to match the specific Phosphor font version you download.
