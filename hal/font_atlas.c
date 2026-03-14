/*
 * hal/font_atlas.c — Font atlas renderer for OcarinaOs
 *
 * Implements the font_atlas_* API declared in hal/font_atlas.h.
 *
 * ── Data source ──────────────────────────────────────────────────────────────
 * The glyph data comes from hal/font_data.h, which embeds a PSF2 bitmap font
 * (8 px wide × 16 px tall, 1 bit per pixel, MSB = leftmost pixel).
 * 256 glyphs are present; printable ASCII (0x20–0x7E) is fully drawn,
 * everything else falls back to '?'.
 *
 * ── Scaling ──────────────────────────────────────────────────────────────────
 * font_atlas_init() accepts any size_px; we scale the native 8×16 glyph by
 * the largest integer factor that keeps rendered height ≤ size_px (min 1):
 *
 *   scale    = max(1, size_px / 16)
 *   glyph_w  = 8  * scale
 *   glyph_h  = 16 * scale
 *
 * All sizes used by setup_wizard (10–22) map to scale=1 → 8×16 glyphs.
 * size_px ≥ 32 maps to scale=2 → 16×32 glyphs.
 *
 * ── UTF-8 ────────────────────────────────────────────────────────────────────
 * Multi-byte sequences are decoded on the fly.  Codepoints outside 0x20–0x7E
 * are substituted with '?'.
 *
 * ── Background / transparency ────────────────────────────────────────────────
 * bg == 0xFF000000  →  background pixels are skipped (transparent / canvas)
 * any other value   →  background pixels written as bg (0xRRGGBB)
 *
 * ── Framebuffer access ───────────────────────────────────────────────────────
 * Pixels are written directly through fb_get_base() / fb_get_width() /
 * fb_get_height().  32 bpp assumed; pitch = width × 4 bytes.
 * All pixel writes are bounds-checked; draws outside the screen are clipped.
 */

#include "font_atlas.h"
#include "font_data.h"   /* font_data[], font_data_len                      */
#include "fb.h"          /* fb_get_base(), fb_get_width(), fb_get_height()  */
#include <stdint.h>

/* ── PSF2 header ─────────────────────────────────────────────────────────── */
#define PSF2_MAGIC  0x864AB572u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t hdrsize;
    uint32_t flags;
    uint32_t numglyph;
    uint32_t bytesperglyph;
    uint32_t height;
    uint32_t width;
} psf2_hdr_t;

/* ── Parsed font state ───────────────────────────────────────────────────── */
static int             g_native_w        = 0;
static int             g_native_h        = 0;
static int             g_bytes_per_glyph = 0;
static int             g_num_glyphs      = 0;
static const uint8_t  *g_glyph_data      = (void*)0;
static int             g_ready           = 0;

/* ── UTF-8 decoder ───────────────────────────────────────────────────────── */
/* Advances *s past one UTF-8 sequence and returns the codepoint.
 * Returns -1 on NUL terminator, '?' for invalid / out-of-range bytes. */
static int utf8_next(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    if (!*p) return -1;

    uint32_t cp;
    int extra;

    if (*p < 0x80) {
        cp = *p++;  extra = 0;
    } else if ((*p & 0xE0) == 0xC0) {
        cp = *p++ & 0x1F;  extra = 1;
    } else if ((*p & 0xF0) == 0xE0) {
        cp = *p++ & 0x0F;  extra = 2;
    } else if ((*p & 0xF8) == 0xF0) {
        cp = *p++ & 0x07;  extra = 3;
    } else {
        p++;  *s = (const char *)p;  return '?';
    }

    while (extra--) {
        if ((*p & 0xC0) != 0x80) break;
        cp = (cp << 6) | (*p++ & 0x3F);
    }

    *s = (const char *)p;
    if (cp < 0x20 || cp > 0x7E) return '?';
    return (int)cp;
}

/* ── Scale factor ────────────────────────────────────────────────────────── */
static int scale_for(int size_px)
{
    int s = size_px / 16;
    return s < 1 ? 1 : s;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

int font_atlas_init(int size_px)
{
    (void)size_px;   /* dynamic — handled per draw call */

    if (g_ready) return 0;   /* idempotent */

    if (font_data_len < (int)sizeof(psf2_hdr_t)) return -1;

    const psf2_hdr_t *hdr = (const psf2_hdr_t *)font_data;
    if (hdr->magic != PSF2_MAGIC) return -1;

    g_native_w        = (int)hdr->width;
    g_native_h        = (int)hdr->height;
    g_bytes_per_glyph = (int)hdr->bytesperglyph;
    g_num_glyphs      = (int)hdr->numglyph;
    g_glyph_data      = font_data + hdr->hdrsize;
    g_ready           = 1;
    return 0;
}

int font_atlas_glyph_h(int size_px)
{
    if (!g_ready) return 16;
    return g_native_h * scale_for(size_px);
}

int font_atlas_str_w(const char *s, int size_px)
{
    if (!s || !g_ready) return 0;
    int glyph_w = g_native_w * scale_for(size_px);
    int count = 0;
    while (*s) {
        if (utf8_next(&s) < 0) break;
        count++;
    }
    return count * glyph_w;
}

int font_atlas_draw_str(int x, int y, const char *s,
                        uint32_t fg, uint32_t bg, int size_px)
{
    if (!s || !g_ready) return x;

    int scale   = scale_for(size_px);
    int glyph_w = g_native_w * scale;

    int screen_w = (int)fb_get_width();
    int screen_h = (int)fb_get_height();
    int transparent = (bg == 0xFF000000u);

    uint32_t *fb     = (uint32_t *)fb_get_base();
    int       pitch  = screen_w;   /* pixels per row (32 bpp → w*4 bytes) */

    /* Bytes per native bitmap row */
    int row_bytes = (g_native_w + 7) / 8;

    int cx = x;

    while (*s) {
        int cp = utf8_next(&s);
        if (cp < 0) break;

        /* Clamp glyph index to font range */
        int gi = (cp >= 0x20 && cp <= 0x7E) ? cp : '?';
        if (gi >= g_num_glyphs) gi = '?';

        const uint8_t *glyph = g_glyph_data + gi * g_bytes_per_glyph;

        for (int row = 0; row < g_native_h; row++) {
            const uint8_t *rowdata = glyph + row * row_bytes;

            for (int col = 0; col < g_native_w; col++) {
                /* MSB of each byte is the leftmost pixel */
                int bit = (rowdata[col >> 3] >> (7 - (col & 7))) & 1;

                if (!bit && transparent) continue;

                uint32_t colour = bit ? fg : bg;

                /* Replicate source pixel into scale×scale block */
                for (int sy = 0; sy < scale; sy++) {
                    int py = y + row * scale + sy;
                    if ((unsigned)py >= (unsigned)screen_h) continue;

                    for (int sx = 0; sx < scale; sx++) {
                        int px = cx + col * scale + sx;
                        if ((unsigned)px >= (unsigned)screen_w) continue;

                        fb[py * pitch + px] = colour;
                    }
                }
            }
        }

        cx += glyph_w;
        if (cx >= screen_w) break;   /* past right edge — stop early */
    }

    return cx;
}