/*
 * hal/sound.c — OcarinaOs Audio HAL
 *
 * Probes PCI for audio controllers:
 *   1. PCI class 0x04 / subclass 0x03  (Intel HDA — most common)
 *   2. PCI class 0x04 / subclass 0x01  (AC97 — older QEMU default)
 *   3. Known Intel vendor/device pairs  (HDA ICH6–Alder Lake)
 *
 * No HDA codec stack is implemented yet:
 *   sound_enum_outputs() → 1 generic device if adapter found, 0 otherwise
 *   sound_enum_inputs()  → 1 generic mic   if adapter found, 0 otherwise
 *   sound_set_volume()   → stores in g_vol (no CORB/RIRB write)
 *   sound_test_tone()    → no-op (no DMA BDL yet)
 *
 * Call sound_has_adapter() to distinguish "no hardware" from "no devices".
 */

#include "sound.h"
#include "platform/serial.h"
#include <stdint.h>

/* ── I/O port helpers ────────────────────────────────────────────────── */
#define PCI_CFG_ADDR 0xCF8u
#define PCI_CFG_DATA 0xCFCu

static inline void
snd_outl(uint16_t p, uint32_t v){ __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t
snd_inl(uint16_t p){ uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }

static uint32_t pci_rd(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    snd_outl((uint16_t)PCI_CFG_ADDR,
             0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11)
             | ((uint32_t)fn<<8) | (off & 0xFCu));
    return snd_inl((uint16_t)PCI_CFG_DATA);
}

/* ── Internal state ──────────────────────────────────────────────────── */
#define SND_TYPE_NONE  0
#define SND_TYPE_AC97  1
#define SND_TYPE_HDA   2
static int  g_present  = 0;
static int  g_type     = SND_TYPE_NONE;  /* AC97 or HDA */
static int  g_vol      = 75;
static int  g_muted    = 0;
static int  g_mic_vol  = 50;
static char g_out_id[16] = "analog0";
static char g_in_id[16]  = "mic0";

/* ── Known Intel HDA PCI device IDs ─────────────────────────────────── */
static const struct { uint16_t vid, did; } known_hda[] = {
    /* Intel ICH6–ICH10 */
    {0x8086,0x2668},{0x8086,0x27D8},{0x8086,0x269A},
    {0x8086,0x284B},{0x8086,0x293E},{0x8086,0x293F},
    {0x8086,0x3A3E},{0x8086,0x3A6E},
    /* Intel 6-series / 7-series / 8-series / 9-series */
    {0x8086,0x1C20},{0x8086,0x1D20},{0x8086,0x1E20},
    {0x8086,0x8C20},{0x8086,0x8CA0},{0x8086,0x8D20},
    /* Intel Lynx Point / Wildcat Point */
    {0x8086,0x9C20},{0x8086,0x9CA0},
    /* Intel Skylake / Kaby Lake */
    {0x8086,0xA170},{0x8086,0x9D70},{0x8086,0xA171},
    /* Intel 200-series / 300-series */
    {0x8086,0xA2F0},{0x8086,0xA348},
    /* Intel Comet Lake / Ice Lake / Tiger Lake */
    {0x8086,0x02C8},{0x8086,0x06C8},{0x8086,0x43C8},
    {0x8086,0x4DC8},{0x8086,0xA0C8},{0x8086,0x51C8},
    /* Intel Alder Lake / Raptor Lake */
    {0x8086,0x7AD0},{0x8086,0x51CA},{0x8086,0x7A50},
    /* AMD/ATI HDMI audio (embedded in GPU) */
    {0x1002,0xAA38},{0x1002,0xAAB0},{0x1002,0xAAC0},
    /* Nvidia HDA */
    {0x10DE,0x0BE3},{0x10DE,0x0E0F},{0x10DE,0x0FB0},
    /* Sentinel */
    {0,0}
};

/* ── Helper ──────────────────────────────────────────────────────────── */
static void snd_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}
static int snd_clamp(int v, int lo, int hi){
    return v<lo?lo:v>hi?hi:v;
}

/* ── PCI probe — returns SND_TYPE_* ──────────────────────────────────── */
static int probe(void)
{
    int found_ac97 = 0;
    for(uint32_t b = 0; b < 8; b++){
        for(uint32_t d = 0; d < 32; d++){
            uint32_t id = pci_rd((uint8_t)b,(uint8_t)d,0,0);
            if((id & 0xFFFFu) == 0xFFFFu) continue;

            uint32_t cr  = pci_rd((uint8_t)b,(uint8_t)d,0,8);
            uint8_t  cls = (uint8_t)(cr >> 24);
            uint8_t  sub = (uint8_t)(cr >> 16);

            /* PCI class 04h / subclass 03h = Intel HDA (preferred) */
            if(cls == 0x04u && sub == 0x03u) return SND_TYPE_HDA;
            /* PCI class 04h / subclass 01h = AC97 (older) */
            if(cls == 0x04u && sub == 0x01u){ found_ac97=1; continue; }

            /* Vendor/device table fallback — all known HDA devices */
            uint16_t vid = (uint16_t)(id & 0xFFFFu);
            uint16_t did = (uint16_t)(id >> 16);
            for(int k = 0; known_hda[k].vid; k++)
                if(known_hda[k].vid == vid && known_hda[k].did == did)
                    return SND_TYPE_HDA;
        }
    }
    return found_ac97 ? SND_TYPE_AC97 : SND_TYPE_NONE;
}

/* ════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════ */

int sound_has_adapter(void){ return g_present; }

int sound_init(void)
{
    g_type    = probe();
    g_present = (g_type != SND_TYPE_NONE) ? 1 : 0;
    g_vol     = 75;
    g_muted   = 0;
    g_mic_vol = 50;
    if(g_type == SND_TYPE_HDA)
        serial_puts("[SND] Intel HDA adapter detected\n");
    else if(g_type == SND_TYPE_AC97)
        serial_puts("[SND] AC97 adapter detected\n");
    else
        serial_puts("[SND] no audio adapter found\n");
    return g_present ? 0 : -1;
}

int sound_enum_outputs(sound_dev_t *out, int max)
{
    if(!out || max <= 0) return 0;
    if(!g_present)       return 0;
    /* Single generic HDA output — real codec traversal not yet implemented */
    static const sound_dev_t hda_out = {
        "Built-in Audio (HDA)", "analog0", 1, 0, 1
    };
    out[0] = hda_out;
    return 1;
}

int sound_enum_inputs(sound_dev_t *out, int max)
{
    if(!out || max <= 0) return 0;
    if(!g_present)       return 0;

    if(g_type == SND_TYPE_HDA){
        /* HDA codecs typically expose: built-in mic + line-in jack */
        static const sound_dev_t hda_ins[2] = {
            { "Built-in Microphone", "mic0",    0, 1, 1 },
            { "Line In",             "linein0", 0, 1, 0 },
        };
        int n = 2; if(n > max) n = max;
        for(int i = 0; i < n; i++) out[i] = hda_ins[i];
        return n;
    }
    /* AC97: single built-in mic */
    static const sound_dev_t ac97_in = {
        "Built-in Microphone", "mic0", 0, 1, 1
    };
    out[0] = ac97_in;
    return 1;
}

int sound_set_output(const char *id)
{
    serial_puts("[SND] output -> "); serial_puts(id); serial_puts("\n");
    snd_scopy(g_out_id, id, 16);
    return 0;
}

int sound_set_input(const char *id)
{
    serial_puts("[SND] input -> "); serial_puts(id); serial_puts("\n");
    snd_scopy(g_in_id, id, 16);
    return 0;
}

void sound_set_volume(int vol)
{
    g_vol = snd_clamp(vol, SOUND_VOL_MIN, SOUND_VOL_MAX);
}

int  sound_get_volume(void){ return g_vol; }

void sound_set_mute(int muted){ g_muted = muted ? 1 : 0; }

int  sound_get_mute(void){ return g_muted; }

void sound_set_mic_volume(int vol)
{
    g_mic_vol = snd_clamp(vol, SOUND_VOL_MIN, SOUND_VOL_MAX);
}

int  sound_get_mic_volume(void){ return g_mic_vol; }

void sound_test_tone(void)
{
    serial_puts("[SND] test tone (HDA DMA not yet implemented)\n");
}
