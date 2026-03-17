/*
 * pages/setup_wizard_keyboard.c — Keyboard layout selection page.
 *
 * Displays a 2×2 grid of cards (US/HU/DE/FR). Clicking a card selects it.
 */
#include "../setup_wizard.h"

static const char *k_layout_name[4]    = { "US English", "Hungarian", "German",   "French"  };
static const char *k_layout_variant[4] = { "QWERTY",     "QWERTZ",    "QWERTZ",   "AZERTY"  };
static const char *k_layout_sample[4]  = { "Hello World","Helló Világ","Hallo Welt","Bonjour!"};
/* Simplified flag colors as two-tone stripes */
static const uint32_t k_flag_top[4]    = { 0xFFB22234, 0xFF436F4D, 0xFF000000, 0xFF002395 };
static const uint32_t k_flag_bottom[4] = { 0xFF3C3B6E, 0xFFFFFFFF, 0xFFDD0000, 0xFFEF4135 };

void setup_wizard_page_keyboard_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;

    wizard_draw_section_header("Keyboard Layout",
                               "Choose your input language", WIZARD_ICON_KEYBOARD);

    /* 2×2 card grid */
    int margin      = 28;
    int gap         = 12;
    int card_w      = (content_w - margin*2 - gap) / 2;
    int card_h      = 108;
    int grid_origin_x = content_x + margin;
    int grid_origin_y = 82;

    for (int index = 0; index < 4; index++) {
        int col = index % 2;
        int row = index / 2;
        int card_x = grid_origin_x + col * (card_w + gap);
        int card_y = grid_origin_y + row * (card_h + gap);
        int selected = (index == g_state.keyboard_layout_index);

        /* Card surface */
        wizard_draw_card(card_x, card_y, card_w, card_h, selected);

        /* Flag strip at top of card */
        int flag_h = 26;
        wizard_gradient_vertical(card_x + 6, card_y + 6,
                                 card_w - 12, flag_h,
                                 k_flag_top[index], k_flag_bottom[index]);
        wizard_stroke_rect(card_x + 6, card_y + 6, card_w - 12, flag_h, COLOR_BORDER);

        /* Keyboard icon */
        int icon_x = card_x + 10;
        int icon_y = card_y + 38;
        uint32_t icon_color = selected ? COLOR_ACCENT : COLOR_TEXT_LIGHT;
        wizard_draw_icon(icon_x, icon_y, WIZARD_ICON_KEYBOARD, icon_color);

        /* Layout name and variant */
        uint32_t name_color = selected ? COLOR_TEXT_DARK : COLOR_TEXT_MEDIUM;
        wizard_draw_text(card_x + 36, card_y + 42, k_layout_name[index],    1, name_color);
        wizard_draw_text(card_x + 36, card_y + 56, k_layout_variant[index], 1, COLOR_TEXT_LIGHT);

        /* Sample text at bottom of card */
        uint32_t sample_color = selected ? COLOR_ACCENT : COLOR_TEXT_LIGHT;
        wizard_draw_text(card_x + 10, card_y + 80, k_layout_sample[index], 1, sample_color);

        /* Selected indicator: checkmark dot top-right */
        if (selected) {
            wizard_fill_circle(card_x + card_w - 14, card_y + 14, 7, COLOR_GREEN);
            wizard_draw_icon(card_x + card_w - 21, card_y + 7, WIZARD_ICON_CHECKMARK, COLOR_TEXT_WHITE);
        }
    }

    /* ── Selected layout summary row ── */
    int summary_y = grid_origin_y + 2*(card_h + gap) + 8;
    int summary_x = content_x + margin;
    wizard_draw_text(summary_x, summary_y, "Active layout:", 1, COLOR_TEXT_MEDIUM);
    wizard_fill_rounded_rect(summary_x + 98, summary_y - 3,
                             content_w - margin*2 - 102, 20, 4, COLOR_CARD);
    wizard_stroke_rect(summary_x + 98, summary_y - 3,
                       content_w - margin*2 - 102, 20, COLOR_BORDER);
    wizard_draw_text(summary_x + 106, summary_y + 3,
                     k_layout_name[g_state.keyboard_layout_index], 1, COLOR_ACCENT);
}

void setup_wizard_page_keyboard_click(int mx, int my)
{
    const WizardLayout *layout = &g_layout;
    int content_x  = layout->content_origin_x;
    int content_w  = layout->content_width;
    int margin     = 28;
    int gap        = 12;
    int card_w     = (content_w - margin*2 - gap) / 2;
    int card_h     = 108;
    int grid_x     = content_x + margin;
    int grid_y     = 82;

    for (int index = 0; index < 4; index++) {
        int col    = index % 2;
        int row    = index / 2;
        int card_x = grid_x + col * (card_w + gap);
        int card_y = grid_y + row * (card_h + gap);
        if (wizard_hit_test(mx, my, card_x, card_y, card_w, card_h)) {
            g_state.keyboard_layout_index = index;
            return;
        }
    }
}
