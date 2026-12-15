/*
 * pages/setup_wizard_welcome.c — Welcome page of the OcarinaOs setup wizard.
 *
 * Modern design: gradient logo circle, title + accent bar, bullet feature
 * list with gradient dots, and a network info card at the bottom.
 */
#include "../setup_wizard.h"

void setup_wizard_page_welcome_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int cx  = layout->content_origin_x;
    int cw  = layout->content_width;
    int ch  = layout->content_height;
    int ccx = cx + cw / 2;

    /* ── Gradient logo circle ── */
    int logo_cy = ch * 22 / 100;
    if (logo_cy < 55) logo_cy = 55;
    int logo_r = ch * 10 / 100;
    if (logo_r < 38) logo_r = 38;
    if (logo_r > 52) logo_r = 52;

    /* Glow rings */
    wizard_fill_rect_blended(ccx - logo_r - 8, logo_cy - logo_r - 8,
                             (logo_r + 8) * 2, (logo_r + 8) * 2, 0x0C0EA5E9);
    wizard_draw_ring(ccx, logo_cy, logo_r + 5, 2, 0x220EA5E9);
    wizard_draw_ring(ccx, logo_cy, logo_r + 2, 1, 0x440EA5E9);

    /* Gradient fill sky → indigo, clipped to circle */
    wizard_gradient_vertical(ccx - logo_r, logo_cy - logo_r,
                             logo_r * 2, logo_r * 2,
                             0xFF0EA5E9, 0xFF6366F1);
    for (int dy = -logo_r; dy <= logo_r; dy++)
        for (int dx = -logo_r; dx <= logo_r; dx++)
            if (dx*dx + dy*dy > logo_r*logo_r)
                wizard_draw_pixel(ccx + dx, logo_cy + dy, COLOR_CONTENT_BG);

    /* Shine: top quarter-circle lighter */
    wizard_fill_rect_blended(ccx - logo_r + 2, logo_cy - logo_r + 2,
                             logo_r * 2 - 4, logo_r / 2, 0x22FFFFFF);

    /* Icon (star) centered in circle */
    wizard_draw_icon(ccx - 10, logo_cy - 10, WIZARD_ICON_WELCOME, COLOR_TEXT_WHITE);

    /* ── Title ── */
    int title_y = logo_cy + logo_r + 16;
    wizard_draw_text_centered(ccx, title_y,
                              "Welcome to OcarinaOs", 2, COLOR_TEXT_DARK);

    /* Gradient accent bar */
    int bar_w = 32, bar_h = 3;
    int bar_x = ccx - bar_w / 2;
    int bar_y = title_y + 20;
    wizard_gradient_horizontal(bar_x, bar_y, bar_w, bar_h,
                               0xFF0EA5E9, 0xFF6366F1);

    /* Subtitle */
    wizard_draw_text_centered(ccx, bar_y + 8,
        "A hybrid OS running Linux, Windows and macOS natively.",
        1, COLOR_TEXT_MEDIUM);

    /* ── Feature bullet list ── */
    static const char *k_bullets[4] = {
        "Create your user account",
        "Choose keyboard layout",
        "Set date, time & timezone",
        "Configure audio output",
    };
    int list_x = ccx - 140;
    int list_y = bar_y + 26;
    int item_h = 22;

    for (int i = 0; i < 4; i++) {
        int bx = list_x;
        int by = list_y + i * item_h;
        /* Alternating gradient dot colors */
        uint32_t dot_col = (i & 1) ? 0xFF6366F1 : 0xFF0EA5E9;
        wizard_fill_circle(bx + 5, by + 5, 4, dot_col);
        /* Subtle glow */
        wizard_draw_ring(bx + 5, by + 5, 5, 1,
                         (i & 1) ? 0x336366F1 : 0x330EA5E9);
        wizard_draw_text(bx + 16, by, k_bullets[i], 1, COLOR_TEXT_MEDIUM);
    }

    /* ── Network info card ── */
    int card_x = cx + 28;
    int card_y = list_y + 4 * item_h + 14;
    int card_w = cw - 56;
    int card_h = 54;

    if (card_y + card_h < ch - 8) {
        /* Card face with sky tint */
        wizard_fill_rounded_rect(card_x, card_y, card_w, card_h, 9, 0xFFF0F9FF);
        wizard_stroke_rounded_rect(card_x, card_y, card_w, card_h, 9, 1, 0xFF7DD3FC);

        /* Icon badge (gradient square) */
        wizard_gradient_vertical(card_x + 12, card_y + 13,
                                 28, 28, 0xFF0EA5E9, 0xFF6366F1);
        wizard_stroke_rounded_rect(card_x + 12, card_y + 13, 28, 28, 7, 2,
                                   0xFFF0F9FF);
        wizard_draw_icon(card_x + 12 + 4, card_y + 13 + 4,
                         WIZARD_ICON_GLOBE, COLOR_TEXT_WHITE);

        /* Text */
        wizard_draw_text(card_x + 48, card_y + 12,
            "Wi-Fi, Bluetooth & LAN accessible from taskbar",
            1, COLOR_ACCENT);
        wizard_draw_text(card_x + 48, card_y + 28,
            "Click tray icons at the bottom to configure network.",
            1, COLOR_TEXT_MEDIUM);
    }
}

void setup_wizard_page_welcome_click(int mx, int my)
{
    (void)mx; (void)my;
}
