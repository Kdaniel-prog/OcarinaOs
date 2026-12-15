/*
 * pages/setup_wizard_done.c — Completion page of the setup wizard.
 *
 * Summarises chosen settings and presents the Finish button.
 */
#include "../setup_wizard.h"

static const char *k_keyboard_names[4] = { "US English","Hungarian","German","French" };
static const char *k_timezone_names[4] = { "UTC-5 (EST)","UTC+0 (GMT)","UTC+1 (CET)","UTC+8 (CST)" };

void setup_wizard_page_done_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;
    int content_h = layout->content_height;
    int cx        = content_x + content_w / 2;

    /* ── Large success circle ── */
    int circle_cy = content_h * 24 / 100;
    int circle_r  = content_h * 11 / 100;
    if (circle_r < 42) circle_r = 42;

    /* Glow rings */
    wizard_draw_ring(cx, circle_cy, circle_r + 5, 1, 0x2222C55E);
    wizard_draw_ring(cx, circle_cy, circle_r + 3, 2, 0x4422C55E);
    wizard_fill_circle(cx, circle_cy, circle_r, COLOR_GREEN);

    /* Gradient highlight */
    for (int dy = -circle_r; dy <= circle_r; dy++)
        for (int dx = -circle_r; dx <= circle_r; dx++)
            if (dx*dx + dy*dy <= circle_r*circle_r && dy < 0)
                wizard_fill_rect_blended(cx+dx, circle_cy+dy, 1, 1, 0x1AFFFFFF);

    /* Checkmark icon on circle */
    wizard_draw_icon(cx - 10, circle_cy - 10, WIZARD_ICON_CHECKMARK, COLOR_TEXT_WHITE);

    /* ── Heading ── */
    int heading_y = circle_cy + circle_r + 20;
    const char *heading = "Setup Complete!";
    wizard_draw_text_centered(cx, heading_y, heading, 2, COLOR_TEXT_DARK);

    const char *sub = "OcarinaOs is ready. Click Finish to launch your desktop.";
    wizard_draw_text_centered(cx, heading_y + 22, sub, 1, COLOR_TEXT_MEDIUM);

    /* ── Summary card ── */
    int card_margin = 36;
    int card_x = content_x + card_margin;
    int card_w = content_w - card_margin * 2;
    int card_y = heading_y + 44;
    int card_h = 100;
    int row_h  = 30;

    wizard_draw_shadow_rect(card_x, card_y, card_w, card_h, 8);
    wizard_fill_rounded_rect(card_x, card_y, card_w, card_h, 8, COLOR_CARD);
    wizard_stroke_rounded_rect(card_x, card_y, card_w, card_h, 8, 1, COLOR_BORDER);

    /* Left accent bar */
    wizard_fill_rounded_rect(card_x, card_y, 4, card_h, 2, COLOR_ACCENT);

    /* Row 1: Username */
    int row_y = card_y + 14;
    wizard_draw_icon(card_x + 14, row_y, WIZARD_ICON_USER, COLOR_ACCENT);
    wizard_draw_text(card_x + 42, row_y + 2, "User:", 1, COLOR_TEXT_LIGHT);
    const char *username_display = g_state.username[0] ? g_state.username : "user";
    wizard_draw_text(card_x + 80, row_y + 2, username_display, 1, COLOR_TEXT_DARK);

    /* Row 2: Keyboard */
    row_y += row_h;
    wizard_draw_icon(card_x + 14, row_y, WIZARD_ICON_KEYBOARD, COLOR_ACCENT);
    wizard_draw_text(card_x + 42, row_y + 2, "Keyboard:", 1, COLOR_TEXT_LIGHT);
    wizard_draw_text(card_x + 100, row_y + 2,
                     k_keyboard_names[g_state.keyboard_layout_index], 1, COLOR_TEXT_DARK);

    /* Row 3: Timezone */
    row_y += row_h;
    wizard_draw_icon(card_x + 14, row_y, WIZARD_ICON_GLOBE, COLOR_ACCENT);
    wizard_draw_text(card_x + 42, row_y + 2, "Timezone:", 1, COLOR_TEXT_LIGHT);
    wizard_draw_text(card_x + 100, row_y + 2,
                     k_timezone_names[g_state.timezone_index], 1, COLOR_TEXT_DARK);

    /* ── Bottom note ── */
    wizard_draw_text_centered(cx, content_h - 28,
                              "Settings can be changed later in System Preferences.",
                              1, COLOR_TEXT_LIGHT);
}

void setup_wizard_page_done_click(int mx, int my)
{
    /* Nothing interactive on this page beyond the footer Finish button */
    (void)mx; (void)my;
}
