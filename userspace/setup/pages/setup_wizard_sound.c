/*
 * pages/setup_wizard_sound.c — Audio configuration page of the setup wizard.
 *
 * Allows selecting output device, adjusting volume with a draggable slider,
 * and toggling mute.
 */
#include "../setup_wizard.h"

static const char *k_output_device_names[2] = { "Speakers", "Headphones" };

void setup_wizard_page_sound_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;

    wizard_draw_section_header("Sound", "Configure audio output", WIZARD_ICON_SOUND);

    int margin = 32;
    int left_x = content_x + margin;

    /* ── Output device selector (two cards side by side) ── */
    wizard_draw_text(left_x, 96, "Output Device", 1, COLOR_TEXT_MEDIUM);

    int device_card_w = (content_w - margin*2 - 14) / 2;
    int device_card_h = 44;
    int device_card_y = 112;

    for (int i = 0; i < 2; i++) {
        int card_x   = left_x + i * (device_card_w + 14);
        int selected = (i == g_state.output_device_index);
        wizard_draw_card(card_x, device_card_y, device_card_w, device_card_h, selected);
        uint32_t icon_color = selected ? COLOR_ACCENT : COLOR_TEXT_LIGHT;
        wizard_draw_icon(card_x + 12, device_card_y + 12, WIZARD_ICON_SOUND, icon_color);
        uint32_t text_color = selected ? COLOR_TEXT_DARK : COLOR_TEXT_MEDIUM;
        wizard_draw_text(card_x + 40, device_card_y + 16,
                         k_output_device_names[i], 1, text_color);
        if (selected) {
            wizard_fill_circle(card_x + device_card_w - 14,
                               device_card_y + device_card_h / 2, 5, COLOR_GREEN);
        }
    }

    /* ── Volume slider ── */
    int slider_label_y = 174;
    wizard_draw_text(left_x, slider_label_y, "Volume", 1, COLOR_TEXT_MEDIUM);

    int slider_x = left_x;
    int slider_y = slider_label_y + 18;
    int slider_w = content_w - margin * 2 - 50;
    int slider_h = 6;
    int thumb_r  = 10;

    /* Track background */
    wizard_fill_rounded_rect(slider_x, slider_y + thumb_r - slider_h/2,
                             slider_w, slider_h, 3, COLOR_BORDER);

    /* Filled portion */
    int filled_w = slider_w * g_state.volume_percent / 100;
    if (filled_w > 0) {
        wizard_gradient_horizontal(slider_x, slider_y + thumb_r - slider_h/2,
                                   filled_w, slider_h, COLOR_ACCENT, COLOR_ACCENT_GLOW);
    }

    /* Thumb */
    int thumb_x = slider_x + filled_w;
    wizard_fill_circle(thumb_x, slider_y + thumb_r, thumb_r, COLOR_TEXT_WHITE);
    wizard_draw_ring(thumb_x, slider_y + thumb_r, thumb_r, 2, COLOR_ACCENT);
    wizard_fill_circle(thumb_x, slider_y + thumb_r, 3, COLOR_ACCENT);

    /* Volume % label */
    char vol_buf[8];
    int v = g_state.volume_percent;
    vol_buf[0] = (char)('0' + v/100);
    vol_buf[1] = (char)('0' + (v/10)%10);
    vol_buf[2] = (char)('0' + v%10);
    vol_buf[3] = '%'; vol_buf[4] = '\0';
    /* Remove leading zeros */
    const char *vol_str = vol_buf;
    while (vol_str[0] == '0' && vol_str[1] != '%') vol_str++;
    wizard_draw_text(slider_x + slider_w + 8, slider_y + 4,
                     vol_str, 1, COLOR_TEXT_DARK);

    /* ── Mute toggle ── */
    int mute_y = slider_y + thumb_r * 2 + 16;
    wizard_draw_toggle(left_x, mute_y, !g_state.audio_muted);
    const char *mute_label = g_state.audio_muted ? "Sound is muted" : "Sound is on";
    uint32_t mute_text_color = g_state.audio_muted ? COLOR_TEXT_LIGHT : COLOR_TEXT_MEDIUM;
    wizard_draw_text(left_x + 52, mute_y + 7, mute_label, 1, mute_text_color);

    /* ── Test sound button ── */
    int test_y = mute_y + 44;
    wizard_fill_rounded_rect(left_x, test_y, 130, 32, 6, COLOR_CARD);
    wizard_stroke_rect(left_x, test_y, 130, 32, COLOR_BORDER);
    wizard_draw_icon(left_x + 12, test_y + 6, WIZARD_ICON_SOUND, COLOR_ACCENT);
    wizard_draw_text(left_x + 40, test_y + 12, "Test Audio", 1, COLOR_TEXT_MEDIUM);

    /* ── Info note ── */
    int note_y = test_y + 48;
    wizard_draw_text(left_x, note_y,
                     "Advanced equalizer and audio settings", 1, COLOR_TEXT_LIGHT);
    wizard_draw_text(left_x, note_y + 12,
                     "are available after setup in System Preferences.", 1, COLOR_TEXT_LIGHT);
}

void setup_wizard_page_sound_click(int mx, int my)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;
    int margin    = 32;
    int left_x    = content_x + margin;

    /* Output device cards */
    int device_card_w = (content_w - margin*2 - 14) / 2;
    for (int i = 0; i < 2; i++) {
        int card_x = left_x + i * (device_card_w + 14);
        if (wizard_hit_test(mx, my, card_x, 112, device_card_w, 44)) {
            g_state.output_device_index = i; return;
        }
    }

    /* Volume slider */
    int slider_x = left_x;
    int slider_w = content_w - margin * 2 - 50;
    int slider_y = 174 + 18;
    int thumb_r  = 10;
    int track_y  = slider_y + thumb_r - 3;
    if (wizard_hit_test(mx, my, slider_x - thumb_r, track_y - thumb_r,
                        slider_w + thumb_r*2, thumb_r*2)) {
        int rel = mx - slider_x;
        if (rel < 0) rel = 0;
        if (rel > slider_w) rel = slider_w;
        g_state.volume_percent = rel * 100 / slider_w;
        return;
    }

    /* Mute toggle */
    int mute_y = slider_y + thumb_r * 2 + 16;
    if (wizard_hit_test(mx, my, left_x, mute_y, 44, 22)) {
        g_state.audio_muted ^= 1; return;
    }
}
