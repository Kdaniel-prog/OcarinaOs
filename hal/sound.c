/*
 * hal/sound.c — OcarinaOs Audio HAL implementation (stub)
 *
 * Stub behaviour:
 *   sound_enum_outputs() → 2 fake output devices (speakers + HDMI)
 *   sound_enum_inputs()  → 1 fake mic
 *   sound_set_volume()   → stores in g_vol, no hardware write
 *   sound_test_tone()    → no-op (no audio DMA yet)
 *
 * To port to real hardware (Intel HDA is the most common):
 *   1. sound_init()        — PCI scan for class 0x0403 (HD Audio).
 *                            Map CORB/RIRB, issue codec reset pulse,
 *                            enumerate codecs via AFG (Audio Function Group) nodes.
 *   2. sound_enum_outputs()— walk pin widgets for output capability (jack detect).
 *   3. sound_enum_inputs() — walk pin widgets for input capability.
 *   4. sound_set_volume()  — send HDA verb Set_Amplifier_Gain_Mute to master DAC.
 *   5. sound_test_tone()   — set up a BDL (Buffer Descriptor List) DMA ring with
 *                            a pre-computed 1 kHz sine PCM buffer, start SD (Stream
 *                            Descriptor), wait ~500 ms, stop SD.
 *   6. Keep function signatures identical — setup_wizard.c won't change.
 */

#include "sound.h"
#include "serial.h"

/* ── Internal state ─────────────────────────────────────────────────────── */
static int  g_vol      = 75;   /* master output volume 0-100  */
static int  g_muted    = 0;
static int  g_mic_vol  = 50;
static char g_out_id[16] = "analog0";
static char g_in_id[16]  = "mic0";

/* ── Helper ─────────────────────────────────────────────────────────────── */
static void snd_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}
static int snd_clamp(int v, int lo, int hi){
    return v<lo?lo:v>hi?hi:v;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════════ */

int sound_init(void){
    serial_puts("[SND] init\n");
    /*
     * TODO: PCI scan for vendor 0x8086 device 0x2668 (ICH6 HDA) or any
     *       class 0x0403.  Map BAR0, write CRST bit, wait for codec ready,
     *       start CORB/RIRB DMA engines.
     */
    g_vol     = 75;
    g_muted   = 0;
    g_mic_vol = 50;
    return 0;
}

int sound_enum_outputs(sound_dev_t *out, int max){
    if(!out||max<=0) return 0;
    /*
     * TODO: walk HDA codec pin widgets with output capability,
     *       resolve jack presence, populate `out`.
     */
    static const sound_dev_t stub_outputs[] = {
        { "Built-in Speakers",   "analog0", 1, 0, 1 },
        { "HDMI / DisplayPort",  "hdmi0",   1, 0, 0 },
        { "USB Headset",         "usb0",    1, 0, 0 },
    };
    int n=(int)(sizeof(stub_outputs)/sizeof(stub_outputs[0]));
    if(n>max) n=max;
    for(int i=0;i<n;i++) out[i]=stub_outputs[i];
    return n;
}

int sound_enum_inputs(sound_dev_t *out, int max){
    if(!out||max<=0) return 0;
    /*
     * TODO: walk HDA codec pin widgets with input capability (microphone).
     */
    static const sound_dev_t stub_inputs[] = {
        { "Built-in Microphone", "mic0",   0, 1, 1 },
        { "Line In",             "linein0",0, 1, 0 },
    };
    int n=(int)(sizeof(stub_inputs)/sizeof(stub_inputs[0]));
    if(n>max) n=max;
    for(int i=0;i<n;i++) out[i]=stub_inputs[i];
    return n;
}

int sound_set_output(const char *id){
    serial_puts("[SND] output -> "); serial_puts(id); serial_puts("\n");
    snd_scopy(g_out_id, id, 16);
    /*
     * TODO: reconfigure HDA stream descriptor to route PCM data to the
     *       selected pin widget's DAC path.
     */
    return 0;
}

int sound_set_input(const char *id){
    serial_puts("[SND] input -> "); serial_puts(id); serial_puts("\n");
    snd_scopy(g_in_id, id, 16);
    return 0;
}

void sound_set_volume(int vol){
    g_vol = snd_clamp(vol, SOUND_VOL_MIN, SOUND_VOL_MAX);
    /*
     * TODO: send HDA verb 0x3 (Set_Amplifier_Gain_Mute) to master DAC widget
     *       with gain = g_vol * max_steps / 100.
     */
}

int sound_get_volume(void){ return g_vol; }

void sound_set_mute(int muted){
    g_muted = muted ? 1 : 0;
    /*
     * TODO: set mute bit in HDA Amplifier_Gain_Mute verb.
     */
}

int sound_get_mute(void){ return g_muted; }

void sound_set_mic_volume(int vol){
    g_mic_vol = snd_clamp(vol, SOUND_VOL_MIN, SOUND_VOL_MAX);
    /*
     * TODO: set HDA ADC widget amplifier gain.
     */
}

int sound_get_mic_volume(void){ return g_mic_vol; }

void sound_test_tone(void){
    serial_puts("[SND] test tone\n");
    /*
     * TODO:
     *   1. Pre-compute a 1 kHz, 16-bit PCM sine table (44100 Hz, 44 samples/cycle).
     *   2. Allocate a DMA-accessible buffer (must be below 4 GB physical).
     *   3. Build a BDL (Buffer Descriptor List) pointing at the buffer.
     *   4. Program SD0 (Stream Descriptor 0): format = 0x4011 (16-bit, 44.1kHz, stereo).
     *   5. Set SDCTL RUN bit; wait ~500 ms via PIT or HPET; clear RUN bit.
     */
}
