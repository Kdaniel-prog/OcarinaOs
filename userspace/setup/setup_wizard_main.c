/*
 * userspace/setup/setup_wizard_main.c — OcarinaOs Setup Wizard entry point.
 *
 * Connects to the compositor, creates a window sized to the screen, maps the
 * shared-memory framebuffer, then drives the 6-page render loop.
 *
 * Responsive layout: all dimensions derive from the actual window size granted
 * by the compositor (reply.w × reply.h), never from compile-time constants.
 */
#include "setup_wizard.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * GLOBAL INSTANCES
 * ═══════════════════════════════════════════════════════════════════════════ */
uint32_t    *g_framebuffer = 0;
WizardLayout g_layout      = {0};
WizardState  g_state       = {0};

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE METADATA
 * ═══════════════════════════════════════════════════════════════════════════ */
static const char *k_page_names[WIZARD_PAGE_COUNT] = {
    "Welcome", "Account", "Keyboard", "Date & Time", "Sound", "Finish"
};

static const int k_page_icons[WIZARD_PAGE_COUNT] = {
    WIZARD_ICON_WELCOME, WIZARD_ICON_USER,  WIZARD_ICON_KEYBOARD,
    WIZARD_ICON_GLOBE,   WIZARD_ICON_SOUND, WIZARD_ICON_CHECKMARK
};

/* ═══════════════════════════════════════════════════════════════════════════
 * LAYOUT INIT  (called after window dimensions are known)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wizard_layout_init(int window_width, int window_height)
{
    /* Safety: if compositor gave us unusable dimensions, use a sane fallback */
    if (window_width  < 200) window_width  = 860;
    if (window_height < 100) window_height = 520;

    g_layout.window_width       = window_width;
    g_layout.window_height      = window_height;
    g_layout.sidebar_width      = window_width * 23 / 100;
    g_layout.footer_height      = 52;
    g_layout.taskbar_height     = 46;
    g_layout.content_origin_x   = g_layout.sidebar_width;
    g_layout.content_width      = window_width - g_layout.sidebar_width;
    g_layout.content_height     = window_height - g_layout.footer_height - g_layout.taskbar_height;
    g_layout.sidebar_item_start_y = 68;
    /* Distribute sidebar items evenly over remaining height */
    g_layout.sidebar_item_height =
        (window_height - g_layout.sidebar_item_start_y - 8) / WIZARD_PAGE_COUNT;
    if (g_layout.sidebar_item_height > 80) g_layout.sidebar_item_height = 80;
    if (g_layout.sidebar_item_height < 60) g_layout.sidebar_item_height = 60;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * SHARED UI COMPONENTS  (used by page modules)
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Section header: icon + large title (2×) + subtitle + horizontal divider */
void wizard_draw_section_header(const char *title, const char *subtitle, int icon_id)
{
    int hx = g_layout.content_origin_x + 30;
    int hy = 24;

    wizard_draw_icon(hx, hy + 2, icon_id, COLOR_ACCENT);
    wizard_draw_text(hx + 28, hy,      title,    2, COLOR_TEXT_DARK);
    wizard_draw_text(hx + 28, hy + 22, subtitle, 1, COLOR_TEXT_MEDIUM);

    /* Divider line */
    int div_y = hy + 44;
    wizard_horizontal_line(g_layout.content_origin_x + 20, div_y,
                           g_layout.content_width - 40, COLOR_BORDER);
    wizard_horizontal_line(g_layout.content_origin_x + 20, div_y + 1,
                           g_layout.content_width - 40, 0xFFF8FAFC);
}

/* Card: white rounded panel, optionally highlighted for selection */
void wizard_draw_card(int x, int y, int w, int h, int selected)
{
    /* Shadow */
    wizard_fill_rect_blended(x + 2, y + 3, w, h, 0x14000000);

    /* Card face */
    uint32_t bg = selected ? COLOR_CARD_SELECTED_BG : COLOR_CARD;
    wizard_fill_rounded_rect(x, y, w, h, 8, bg);

    /* Border */
    uint32_t border = selected ? COLOR_CARD_SELECTED_BORDER : COLOR_BORDER;
    wizard_stroke_rounded_rect(x, y, w, h, 8, 1, border);

    /* Selection: double border for emphasis */
    if (selected)
        wizard_stroke_rounded_rect(x + 1, y + 1, w - 2, h - 2, 7, 1, 0x440EA5E9);
}

/* Text input field; cursor_pos = -1 means cursor at end */
void wizard_draw_input_field(int x, int y, int w, int h,
                              const char *value, int cursor_pos,
                              int focused, int is_password)
{
    wizard_fill_rounded_rect(x, y, w, h, 6, COLOR_INPUT_BG);
    uint32_t border_color = focused ? COLOR_INPUT_BORDER_FOCUS : COLOR_INPUT_BORDER;
    wizard_stroke_rounded_rect(x, y, w, h, 6, 1, border_color);

    /* Focus glow */
    if (focused)
        wizard_stroke_rounded_rect(x - 1, y - 1, w + 2, h + 2, 7, 1, 0x330EA5E9);

    /* Value (masked if password) */
    int text_x = x + 10;
    int text_y = y + (h - 8) / 2;
    if (is_password) {
        int len = 0; while (value[len]) len++;
        char mask[64];
        int  dots = len < 63 ? len : 63;
        for (int i = 0; i < dots; i++) mask[i] = '*';
        mask[dots] = '\0';
        wizard_draw_text(text_x, text_y, mask, 1, COLOR_TEXT_DARK);
    } else {
        wizard_draw_text(text_x, text_y, value, 1, COLOR_TEXT_DARK);
    }

    /* Cursor for focused field */
    if (focused) {
        int len = 0; while (value[len]) len++;
        int cpos = cursor_pos;
        if (cpos < 0 || cpos > len) cpos = len;
        /* Measure partial string up to cursor position */
        int cursor_px = text_x;
        if (!is_password) {
            char tmp[64];
            int ti = 0;
            while (ti < cpos && value[ti]) { tmp[ti] = value[ti]; ti++; }
            tmp[ti] = '\0';
            cursor_px = text_x + wizard_measure_text_width(tmp, 1);
        } else {
            char mask[64];
            for (int i = 0; i < cpos && i < 63; i++) mask[i] = '*';
            mask[cpos < 63 ? cpos : 63] = '\0';
            cursor_px = text_x + wizard_measure_text_width(mask, 1);
        }
        wizard_vertical_line(cursor_px, y + 6, h - 12, COLOR_INPUT_BORDER_FOCUS);
    }
}

/* Toggle switch */
void wizard_draw_toggle(int x, int y, int on)
{
    uint32_t track_color = on ? COLOR_ACCENT : COLOR_BORDER;
    wizard_fill_rounded_rect(x, y, 44, 22, 11, track_color);
    /* Thumb */
    int thumb_cx = on ? x + 33 : x + 11;
    wizard_fill_circle(thumb_cx, y + 11, 9, COLOR_TEXT_WHITE);
    wizard_draw_ring(thumb_cx, y + 11, 9, 1, on ? COLOR_ACCENT_DARK : COLOR_INPUT_BORDER);
}

/* Horizontal progress bar */
void wizard_draw_progress_bar(int x, int y, int w, int h,
                               int value_percent, uint32_t color_fill)
{
    wizard_fill_rounded_rect(x, y, w, h, h/2, 0xFF334155);
    int filled = w * value_percent / 100;
    if (filled > 0)
        wizard_gradient_horizontal(x, y, filled, h, color_fill, COLOR_ACCENT_GLOW);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * SIDEBAR
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_sidebar(void)
{
    const WizardLayout *layout = &g_layout;
    int sb_h = layout->window_height - layout->taskbar_height;

    /* Background gradient */
    wizard_gradient_vertical(0, 0, layout->sidebar_width, sb_h,
                             COLOR_SIDEBAR_BASE, COLOR_SIDEBAR_DARK);

    /* ── Logo area: gradient icon square + brand text ── */
    int logo_sq = 28;
    int logo_x  = 16, logo_y = 16;
    wizard_gradient_vertical(logo_x, logo_y, logo_sq, logo_sq,
                             0xFF0EA5E9, 0xFF6366F1);
    /* Clip square corners with 7px radius */
    wizard_stroke_rounded_rect(logo_x, logo_y, logo_sq, logo_sq, 7, 2,
                               COLOR_SIDEBAR_BASE); /* overdraw edges */
    wizard_draw_icon(logo_x + 4, logo_y + 4, WIZARD_ICON_WELCOME, COLOR_TEXT_WHITE);

    wizard_draw_text(logo_x + logo_sq + 8, logo_y + 2,
                     "OcarinaOs", 1, 0xFFE2E8F0);
    wizard_draw_text(logo_x + logo_sq + 8, logo_y + 14,
                     "Setup Assistant", 1, COLOR_SIDEBAR_DIVIDER);

    /* Divider */
    int div_y = logo_y + logo_sq + 10;
    wizard_horizontal_line(14, div_y, layout->sidebar_width - 28,
                           0xFF1E293B);

    /* ── Step items with numbered circles ── */
    for (int page_index = 0; page_index < WIZARD_PAGE_COUNT; page_index++) {
        int item_y = layout->sidebar_item_start_y + page_index * layout->sidebar_item_height;
        int is_active = (page_index == g_state.current_page);
        int is_done   = (page_index < g_state.current_page);

        /* Active item background highlight */
        if (is_active) {
            wizard_fill_rounded_rect(6, item_y + 2,
                                     layout->sidebar_width - 12,
                                     layout->sidebar_item_height - 4,
                                     8, 0xFF172554);
            /* Left accent bar */
            wizard_gradient_vertical(2, item_y + 8, 4,
                                     layout->sidebar_item_height - 16,
                                     0xFF0EA5E9, 0xFF6366F1);
        }

        /* Numbered circle */
        int num_r  = 11;
        int num_cx = 24;
        int num_cy = item_y + layout->sidebar_item_height / 2;

        if (is_active) {
            /* Gradient circle sky→indigo */
            wizard_gradient_vertical(num_cx - num_r, num_cy - num_r,
                                     num_r * 2, num_r * 2,
                                     0xFF0EA5E9, 0xFF6366F1);
            /* Clip to circle */
            for (int dy = -num_r; dy <= num_r; dy++)
                for (int dx = -num_r; dx <= num_r; dx++)
                    if (dx*dx + dy*dy > num_r*num_r)
                        wizard_draw_pixel(num_cx + dx, num_cy + dy,
                                          is_active ? 0xFF172554 : COLOR_SIDEBAR_BASE);
        } else if (is_done) {
            wizard_fill_circle(num_cx, num_cy, num_r, 0xFF166534);
            wizard_draw_ring(num_cx, num_cy, num_r, 1, 0xFF22C55E);
        } else {
            wizard_fill_circle(num_cx, num_cy, num_r, 0xFF0F1C30);
        }

        /* Number or checkmark inside circle */
        if (is_done) {
            wizard_draw_icon(num_cx - 10, num_cy - 10,
                             WIZARD_ICON_CHECKMARK,
                             0xFF4ADE80);
        } else {
            char step_buf[4] = { (char)('1' + page_index), '\0' };
            int  sw = wizard_measure_text_width(step_buf, 1);
            wizard_draw_text(num_cx - sw/2, num_cy - 4, step_buf, 1,
                             is_active ? COLOR_TEXT_WHITE : 0xFF334155);
        }

        /* Page name */
        int text_y = item_y + layout->sidebar_item_height / 2 - 5;
        uint32_t text_color = is_active ? 0xFFE2E8F0
                            : is_done   ? 0xFF64748B
                            :             0xFF334155;
        wizard_draw_text(42, text_y, k_page_names[page_index], 1, text_color);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * FOOTER
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_footer(void)
{
    const WizardLayout *layout = &g_layout;
    int footer_y  = layout->window_height - layout->taskbar_height - layout->footer_height;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;

    wizard_fill_rect(content_x, footer_y, content_w, layout->footer_height,
                     COLOR_FOOTER_BG);
    wizard_horizontal_line(content_x, footer_y, content_w, COLOR_BORDER);
    wizard_horizontal_line(content_x, footer_y + 1, content_w, 0xFFF8FAFC);

    /* Back button */
    if (g_state.current_page > 0) {
        int btn_x = content_x + 20;
        int btn_y = footer_y + 8;
        int btn_w = 110, btn_h = 36;
        wizard_fill_rounded_rect(btn_x, btn_y, btn_w, btn_h, 8, COLOR_INPUT_BG);
        wizard_stroke_rounded_rect(btn_x, btn_y, btn_w, btn_h, 8, 1, COLOR_BORDER);
        int bw = wizard_measure_text_width("< Back", 2);
        wizard_draw_text(btn_x + (btn_w - bw)/2, btn_y + 10, "< Back", 2, COLOR_TEXT_MEDIUM);
    }

    /* Next / Finish button — sky to indigo gradient */
    const char *next_label = (g_state.current_page == WIZARD_PAGE_COUNT - 1)
                             ? "Finish" : "Continue";
    int next_btn_w = 148;
    int next_btn_h = 36;
    int next_btn_x = content_x + content_w - 20 - next_btn_w;
    int next_btn_y = footer_y + 8;

    /* Glow shadow */
    wizard_fill_rect_blended(next_btn_x + 2, next_btn_y + 4,
                             next_btn_w, next_btn_h, 0x2200A0FF);
    /* Gradient: left=sky, right=indigo */
    wizard_fill_rounded_rect(next_btn_x, next_btn_y, next_btn_w, next_btn_h, 8, 0xFF0EA5E9);
    wizard_gradient_horizontal(next_btn_x, next_btn_y,
                               next_btn_w, next_btn_h,
                               0xFF0EA5E9, 0xFF6366F1);
    wizard_stroke_rounded_rect(next_btn_x, next_btn_y,
                               next_btn_w, next_btn_h, 8, 1, 0xFF0284C7);
    /* Shine */
    wizard_fill_rect_blended(next_btn_x + 2, next_btn_y + 2,
                             next_btn_w - 4, next_btn_h / 2 - 2, 0x20FFFFFF);

    int nlabel_w = wizard_measure_text_width(next_label, 2);
    wizard_draw_text(next_btn_x + (next_btn_w - nlabel_w) / 2,
                     next_btn_y + 10, next_label, 2, COLOR_TEXT_WHITE);

    /* Progress dots */
    int dot_cx = content_x + content_w / 2;
    int dot_y  = footer_y + 26;
    for (int i = 0; i < WIZARD_PAGE_COUNT; i++) {
        int is_active = (i == g_state.current_page);
        int is_done   = (i < g_state.current_page);
        int dot_w     = is_active ? 20 : 5;
        int dot_h     = 5;
        (void)dot_w; (void)dot_h;
        /* Simplified: fixed spacing */
        int spacing   = 12;
        int first_x   = dot_cx - (WIZARD_PAGE_COUNT * spacing) / 2;
        int dx        = first_x + i * spacing;
        if (is_active) {
            wizard_gradient_horizontal(dx, dot_y - 2, 20, dot_h,
                                       0xFF0EA5E9, 0xFF6366F1);
        } else {
            uint32_t dc = is_done ? 0xFF22C55E : COLOR_BORDER;
            wizard_fill_circle(dx + 2, dot_y, 3, dc);
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * TASKBAR  —  system tray at the very bottom of the window
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Separator helper */
static void tb_sep(int rx, int tb_y, int tb_h)
{
    wizard_vertical_line(rx, tb_y + 10, tb_h - 20, 0xFF1E3A5C);
}

static void draw_taskbar(void)
{
    WizardLayout *layout = &g_layout;
    int tb_y = layout->window_height - layout->taskbar_height;
    int tb_w = layout->window_width;
    int tb_h = layout->taskbar_height;

    /* Background: dark translucent bar */
    wizard_gradient_vertical(0, tb_y, tb_w, tb_h, 0xFF111827, 0xFF0D1117);
    wizard_horizontal_line(0, tb_y, tb_w, 0xFF1E3A5C);

    /* Left: brand name */
    wizard_draw_text(16, tb_y + (tb_h - 8) / 2, "OcarinaOs", 1, 0xFF334155);

    /* Right tray icons — build from right */
    static const char *k_kbd_codes[4] = { "ENG", "HUN", "DEU", "FRA" };
    int kbd_idx = g_state.keyboard_layout_index;
    if (kbd_idx < 0 || kbd_idx > 3) kbd_idx = 0;

    int rx = tb_w - 14;
    int iy = tb_y + (tb_h - 20) / 2;   /* icon top-y for 20px tall icons */
    int cy = tb_y + tb_h / 2;           /* center y */

    /* ── Clock + Date ── */
    char time_buf[8];
    {
        char *p = time_buf;
        int hh = g_state.time_hour, mm = g_state.time_minute;
        *p++ = (char)('0' + hh / 10);
        *p++ = (char)('0' + hh % 10);
        *p++ = ':';
        *p++ = (char)('0' + mm / 10);
        *p++ = (char)('0' + mm % 10);
        *p = '\0';
    }
    int tw = wizard_measure_text_width(time_buf, 1);
    rx -= tw;
    wizard_draw_text(rx, cy - 9, time_buf, 1, 0xFFCBD5E1);

    static const char *k_months[12] = {
        "Jan","Feb","Mar","Apr","May","Jun",
        "Jul","Aug","Sep","Oct","Nov","Dec"
    };
    int mi = g_state.date_month - 1;
    if (mi < 0) mi = 0;
    if (mi > 11) mi = 11;
    char date_buf[12];
    char *dp = date_buf;
    int day = g_state.date_day;
    if (day < 10) *dp++ = '0';
    *dp++ = (char)('0' + day / 10); *dp++ = (char)('0' + day % 10);
    *dp++ = ' ';
    const char *mn = k_months[mi];
    while (*mn) *dp++ = *mn++;
    *dp = '\0';
    int dw = wizard_measure_text_width(date_buf, 1);
    if (dw > tw) { rx -= (dw - tw); }
    wizard_draw_text(rx, cy + 2, date_buf, 1, 0xFF64748B);

    /* sep */
    rx -= 12; tb_sep(rx, tb_y, tb_h); rx -= 8;

    /* ── Volume icon ── */
    uint32_t vol_color = g_state.audio_muted ? 0xFF475569 : 0xFF38BDF8;
    rx -= 22;
    layout->tray_volume_x = rx;
    wizard_draw_icon(rx, iy, WIZARD_ICON_VOLUME, vol_color);
    if (g_state.audio_muted) {
        /* Draw X over muted icon */
        wizard_draw_pixel(rx + 14, iy + 6,  0xFFEF4444);
        wizard_draw_pixel(rx + 16, iy + 6,  0xFFEF4444);
        wizard_draw_pixel(rx + 15, iy + 7,  0xFFEF4444);
        wizard_draw_pixel(rx + 14, iy + 8,  0xFFEF4444);
        wizard_draw_pixel(rx + 16, iy + 8,  0xFFEF4444);
    }

    /* sep */
    rx -= 10; tb_sep(rx, tb_y, tb_h); rx -= 8;

    /* ── Keyboard layout code ── */
    const char *kcode = k_kbd_codes[kbd_idx];
    int kw = wizard_measure_text_width(kcode, 1);
    rx -= kw + 6;
    layout->tray_keyboard_x = rx;
    /* pill background */
    wizard_fill_rounded_rect(rx - 4, cy - 8, kw + 12, 16, 4, 0xFF1E293B);
    wizard_draw_text(rx, cy - 4, kcode, 1, 0xFF94A3B8);

    /* sep */
    rx -= 10; tb_sep(rx, tb_y, tb_h); rx -= 8;

    /* ── BT icon ── */
    rx -= 22;
    layout->tray_bt_x = rx;
    uint32_t bt_color = g_state.wifi_connected ? 0xFF3B82F6 : 0xFF334155;
    wizard_draw_icon(rx, iy, WIZARD_ICON_BT, bt_color);

    /* ── WiFi icon ── */
    rx -= 26;
    layout->tray_wifi_x = rx;
    uint32_t wifi_color = g_state.wifi_connected ? 0xFF38BDF8 : 0xFF475569;
    wizard_draw_icon(rx, iy, WIZARD_ICON_WIFI, wifi_color);
    if (g_state.wifi_connected)
        wizard_fill_circle(rx + 16, iy + 17, 3, COLOR_GREEN);

    /* ── LAN icon ── */
    rx -= 26;
    layout->tray_lan_x = rx;
    uint32_t lan_color = g_state.lan_connected ? 0xFF38BDF8 : 0xFF475569;
    wizard_draw_icon(rx, iy, WIZARD_ICON_LAN, lan_color);
    if (g_state.lan_connected)
        wizard_fill_circle(rx + 17, iy + 16, 4, COLOR_GREEN);

    /* sep */
    rx -= 10; tb_sep(rx, tb_y, tb_h); rx -= 8;

    /* ── Mic icon ── */
    rx -= 22;
    layout->tray_mic_x = rx;
    uint32_t mic_color = g_state.mic_muted ? 0xFFEF4444 : 0xFF38BDF8;
    wizard_draw_icon(rx, iy, WIZARD_ICON_MIC, mic_color);
    if (g_state.mic_muted) {
        /* Draw red diagonal line (muted) */
        for (int i = 0; i < 6; i++) {
            wizard_draw_pixel(rx + 4 + i, iy + 14 - i, 0xFFEF4444);
            wizard_draw_pixel(rx + 5 + i, iy + 14 - i, 0xFFEF4444);
        }
    }

    /* ── Bell icon ── */
    rx -= 26;
    layout->tray_bell_x = rx;
    wizard_draw_icon(rx, iy, WIZARD_ICON_BELL, 0xFF64748B);
}

/* ══════════════════════════════════════════════════════════════════════════
 * TASKBAR POPUPS
 * ══════════════════════════════════════════════════════════════════════════ */
static void draw_popup_panel(int px, int py, int pw, int ph)
{
    /* Shadow */
    wizard_fill_rect_blended(px + 4, py + 4, pw, ph, 0x28000000);
    /* Panel */
    wizard_fill_rounded_rect(px, py, pw, ph, 10, 0xFF0F172A);
    wizard_stroke_rounded_rect(px, py, pw, ph, 10, 1, 0xFF1E3A5C);
}

static void draw_popup_title(int px, int py, int pw, const char *title)
{
    wizard_draw_text(px + 14, py + 14, title, 2, 0xFFE2E8F0);
    wizard_horizontal_line(px + 10, py + 36, pw - 20, 0xFF1E3A5C);
}

static void draw_popup_wifi(void)
{
    int pw = 280, ph = 200;
    int px = g_layout.tray_wifi_x + 10 - pw / 2;
    if (px < 4) px = 4;
    if (px + pw > g_layout.window_width - 4) px = g_layout.window_width - pw - 4;
    int py = g_layout.window_height - g_layout.taskbar_height - ph - 8;

    draw_popup_panel(px, py, pw, ph);
    draw_popup_title(px, py, pw, "WiFi Networks");

    static const char *k_nets[3]  = { "HomeNetwork", "PublicWifi",  "Neighbor5G" };
    static const int   k_sigs[3]  = { 4, 3, 2 };
    int ly = py + 46;
    for (int i = 0; i < 3; i++) {
        int is_active = (i == 0);
        uint32_t nc = is_active ? 0xFFE2E8F0 : 0xFF64748B;
        if (is_active) {
            wizard_fill_rounded_rect(px + 8, ly - 3, pw - 16, 22, 5, 0xFF172554);
            wizard_fill_circle(px + 16, ly + 8, 4, COLOR_GREEN);
        }
        wizard_draw_text(px + 28, ly + 2, k_nets[i], 1, nc);
        /* Signal bars */
        for (int b = 0; b < 4; b++) {
            uint32_t bc = (b < k_sigs[i]) ? 0xFF38BDF8 : 0xFF1E293B;
            wizard_fill_rect(px + pw - 30 + b * 6, ly + 14 - b * 3, 4, b * 3 + 4, bc);
        }
        ly += 26;
    }

    /* WiFi toggle */
    ly = py + ph - 34;
    wizard_horizontal_line(px + 10, ly - 8, pw - 20, 0xFF1E3A5C);
    wizard_draw_text(px + 14, ly + 4, "WiFi", 1, 0xFF94A3B8);
    wizard_draw_toggle(px + pw - 58, ly, 1);
}

static void draw_popup_lan(void)
{
    int pw = 260, ph = 160;
    int px = g_layout.tray_lan_x + 10 - pw / 2;
    if (px < 4) px = 4;
    if (px + pw > g_layout.window_width - 4) px = g_layout.window_width - pw - 4;
    int py = g_layout.window_height - g_layout.taskbar_height - ph - 8;

    draw_popup_panel(px, py, pw, ph);
    draw_popup_title(px, py, pw, "Wired");

    int ly = py + 44;
    /* Status */
    if (g_state.lan_connected) {
        wizard_fill_circle(px + 18, ly + 8, 5, COLOR_GREEN);
        wizard_draw_text(px + 30, ly + 4, "Connected", 1, COLOR_GREEN);
        ly += 22;
        wizard_draw_text(px + 14, ly, "IP:       192.168.1.100", 1, 0xFF64748B);
        ly += 14;
        wizard_draw_text(px + 14, ly, "Gateway:  192.168.1.1",  1, 0xFF64748B);
        ly += 14;
        wizard_draw_text(px + 14, ly, "DNS:      8.8.8.8",      1, 0xFF64748B);
    } else {
        wizard_fill_circle(px + 18, ly + 8, 5, 0xFF475569);
        wizard_draw_text(px + 30, ly + 4, "Not connected", 1, 0xFF64748B);
    }
}

static void draw_popup_bt(void)
{
    int pw = 240, ph = 130;
    int px = g_layout.tray_bt_x + 10 - pw / 2;
    if (px < 4) px = 4;
    if (px + pw > g_layout.window_width - 4) px = g_layout.window_width - pw - 4;
    int py = g_layout.window_height - g_layout.taskbar_height - ph - 8;

    draw_popup_panel(px, py, pw, ph);
    /* Title + toggle in header */
    wizard_draw_text(px + 14, py + 14, "Bluetooth", 2, 0xFFE2E8F0);
    wizard_draw_toggle(px + pw - 62, py + 12, 0);
    wizard_horizontal_line(px + 10, py + 36, pw - 20, 0xFF1E3A5C);

    wizard_draw_text(px + 14, py + 50, "Bluetooth is off.", 1, 0xFF475569);
    wizard_draw_text(px + 14, py + 66, "Enable to search for devices.", 1, 0xFF334155);
}

static void draw_popup_sound(void)
{
    int pw = 280, ph = 190;
    int px = g_layout.tray_volume_x + 10 - pw / 2;
    if (px < 4) px = 4;
    if (px + pw > g_layout.window_width - 4) px = g_layout.window_width - pw - 4;
    int py = g_layout.window_height - g_layout.taskbar_height - ph - 8;

    draw_popup_panel(px, py, pw, ph);
    draw_popup_title(px, py, pw, "Sound");

    int ly = py + 44;
    int sx = px + 14;
    int sw = pw - 56;

    /* Output volume */
    wizard_draw_text(sx, ly, "Output", 1, 0xFF94A3B8);
    ly += 14;
    /* Track */
    wizard_fill_rounded_rect(sx, ly + 4, sw, 6, 3, 0xFF1E293B);
    int fv = sw * g_state.volume_percent / 100;
    if (fv > 0) wizard_gradient_horizontal(sx, ly + 4, fv, 6, 0xFF0EA5E9, 0xFF6366F1);
    /* Thumb */
    wizard_fill_circle(sx + fv, ly + 7, 8, 0xFFFFFFFF);
    wizard_draw_ring(sx + fv, ly + 7, 8, 2, 0xFF0EA5E9);
    /* Mute button */
    uint32_t mb_col = g_state.audio_muted ? 0xFFEF4444 : 0xFF334155;
    wizard_fill_rounded_rect(sx + sw + 8, ly, 24, 22, 5, mb_col);
    wizard_draw_icon(sx + sw + 12, ly + 1, WIZARD_ICON_VOLUME, 0xFFFFFFFF);

    ly += 30;

    /* Mic volume */
    wizard_draw_text(sx, ly, "Microphone", 1, 0xFF94A3B8);
    ly += 14;
    wizard_fill_rounded_rect(sx, ly + 4, sw, 6, 3, 0xFF1E293B);
    int mv = sw * g_state.mic_volume / 100;
    if (mv > 0) wizard_gradient_horizontal(sx, ly + 4, mv, 6, 0xFF8B5CF6, 0xFFA78BFA);
    wizard_fill_circle(sx + mv, ly + 7, 8, 0xFFFFFFFF);
    wizard_draw_ring(sx + mv, ly + 7, 8, 2, 0xFF8B5CF6);
    /* Mic mute button */
    uint32_t mm_col = g_state.mic_muted ? 0xFFEF4444 : 0xFF334155;
    wizard_fill_rounded_rect(sx + sw + 8, ly, 24, 22, 5, mm_col);
    wizard_draw_icon(sx + sw + 12, ly + 1, WIZARD_ICON_MIC, 0xFFFFFFFF);

    ly += 34;

    /* Separator + output device */
    wizard_horizontal_line(px + 10, ly, pw - 20, 0xFF1E3A5C);
    ly += 8;
    wizard_draw_text(sx, ly, "Output:  Speakers", 1, 0xFF64748B);
}

static void draw_popup_keyboard(void)
{
    int pw = 260, ph = 100;
    int px = g_layout.tray_keyboard_x + 20 - pw / 2;
    if (px < 4) px = 4;
    if (px + pw > g_layout.window_width - 4) px = g_layout.window_width - pw - 4;
    int py = g_layout.window_height - g_layout.taskbar_height - ph - 8;

    draw_popup_panel(px, py, pw, ph);
    draw_popup_title(px, py, pw, "Input");

    static const char *k_codes[4] = { "ENG", "HUN", "DEU", "FRA" };
    int bx = px + 14;
    int by = py + 46;
    int bw = (pw - 28 - 9) / 4;
    for (int i = 0; i < 4; i++) {
        int is_sel = (i == g_state.keyboard_layout_index);
        uint32_t bg = is_sel ? 0xFF0EA5E9 : 0xFF1E293B;
        wizard_fill_rounded_rect(bx + i * (bw + 3), by, bw, 30, 6, bg);
        if (is_sel)
            wizard_gradient_horizontal(bx + i*(bw+3), by, bw, 30, 0xFF0EA5E9, 0xFF6366F1);
        wizard_stroke_rounded_rect(bx + i*(bw+3), by, bw, 30, 6, 1,
                                   is_sel ? 0xFF0284C7 : 0xFF334155);
        int tw2 = wizard_measure_text_width(k_codes[i], 1);
        wizard_draw_text(bx + i*(bw+3) + (bw-tw2)/2, by + 11, k_codes[i], 1,
                         is_sel ? 0xFFFFFFFF : 0xFF64748B);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * CURSOR
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_cursor(void)
{
    int mx = g_state.mouse_x;
    int my = g_state.mouse_y;
    /* Arrow cursor: filled white triangle with dark outline */
    for (int i = 0; i < 11; i++) {
        wizard_vertical_line(mx,   my+i, 11-i, COLOR_TEXT_WHITE);
        wizard_vertical_line(mx+1, my+i, 11-i, COLOR_TEXT_WHITE);
        if (i < 6) {
            wizard_draw_pixel(mx+i+1, my+i, COLOR_TEXT_DARK);
            wizard_draw_pixel(mx+i+2, my+i, COLOR_TEXT_DARK);
        }
    }
    for (int i = 0; i < 6; i++) {
        wizard_draw_pixel(mx+i,   my+i, COLOR_TEXT_DARK);
        wizard_draw_pixel(mx+i+1, my+i, COLOR_TEXT_DARK);
    }
    for (int i = 1; i < 7; i++) {
        wizard_draw_pixel(mx + 11 - i, my + 10 + i, COLOR_TEXT_DARK);
        wizard_draw_pixel(mx + 12 - i, my + 10 + i, COLOR_TEXT_DARK);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * FULL FRAME RENDER
 * ═══════════════════════════════════════════════════════════════════════════ */
static void render_frame(void)
{
    /* Content background */
    wizard_fill_rect(g_layout.content_origin_x, 0,
                     g_layout.content_width, g_layout.window_height,
                     COLOR_CONTENT_BG);

    /* Dispatch to current page renderer */
    switch (g_state.current_page) {
    case 0: setup_wizard_page_welcome_draw();  break;
    case 1: setup_wizard_page_account_draw();  break;
    case 2: setup_wizard_page_keyboard_draw(); break;
    case 3: setup_wizard_page_datetime_draw(); break;
    case 4: setup_wizard_page_sound_draw();    break;
    case 5: setup_wizard_page_done_draw();     break;
    }

    draw_sidebar();
    draw_footer();
    draw_taskbar();

    /* Taskbar popups — drawn above taskbar */
    switch (g_state.taskbar_popup) {
    case 1: draw_popup_wifi();     break;
    case 2: draw_popup_lan();      break;
    case 3: draw_popup_bt();       break;
    case 4: draw_popup_sound();    break;
    case 5: draw_popup_keyboard(); break;
    }

    draw_cursor();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * INPUT HANDLING
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Handle clicks within an open popup; returns 1 if click was inside popup */
static int handle_popup_click(int mx, int my)
{
    const WizardLayout *layout = &g_layout;
    int tb_y = layout->window_height - layout->taskbar_height;

    if (g_state.taskbar_popup == 4) {
        /* Sound popup — volume/mic sliders, mute buttons */
        int pw = 280, ph = 190;
        int px = layout->tray_volume_x + 10 - pw / 2;
        if (px < 4) px = 4;
        int py = tb_y - ph - 8;
        if (!wizard_hit_test(mx, my, px, py, pw, ph)) return 0;

        int sx = px + 14;
        int sw = pw - 56;

        /* Output volume slider (ly = py + 44 + 14 = py + 58) */
        int vol_ly = py + 58;
        if (wizard_hit_test(mx, my, sx - 8, vol_ly - 4, sw + 16, 22)) {
            int rel = mx - sx;
            if (rel < 0) rel = 0;
            if (rel > sw) rel = sw;
            g_state.volume_percent = rel * 100 / sw;
            return 1;
        }
        /* Output mute button */
        if (wizard_hit_test(mx, my, sx + sw + 8, vol_ly, 24, 22)) {
            g_state.audio_muted ^= 1; return 1;
        }
        /* Mic volume slider (ly = vol_ly + 30 + 14) */
        int mic_ly = vol_ly + 44;
        if (wizard_hit_test(mx, my, sx - 8, mic_ly - 4, sw + 16, 22)) {
            int rel = mx - sx;
            if (rel < 0) rel = 0;
            if (rel > sw) rel = sw;
            g_state.mic_volume = rel * 100 / sw;
            return 1;
        }
        /* Mic mute button */
        if (wizard_hit_test(mx, my, sx + sw + 8, mic_ly, 24, 22)) {
            g_state.mic_muted ^= 1; return 1;
        }
        return 1;  /* ate click */
    }

    if (g_state.taskbar_popup == 5) {
        /* Keyboard popup — layout buttons */
        int pw = 260, ph = 100;
        int px = layout->tray_keyboard_x + 20 - pw / 2;
        if (px < 4) px = 4;
        int py = tb_y - ph - 8;
        if (!wizard_hit_test(mx, my, px, py, pw, ph)) return 0;

        int bx = px + 14, by = py + 46;
        int bw = (pw - 28 - 9) / 4;
        for (int i = 0; i < 4; i++) {
            if (wizard_hit_test(mx, my, bx + i*(bw+3), by, bw, 30)) {
                g_state.keyboard_layout_index = i;
                return 1;
            }
        }
        return 1;
    }

    if (g_state.taskbar_popup == 1) {
        /* WiFi popup bounds check */
        int pw = 280, ph = 200;
        int px = layout->tray_wifi_x + 10 - pw / 2;
        if (px < 4) px = 4;
        int py = tb_y - ph - 8;
        if (!wizard_hit_test(mx, my, px, py, pw, ph)) return 0;
        /* Toggle wifi connected on network click */
        int ly = py + 46;
        for (int i = 0; i < 3; i++) {
            if (wizard_hit_test(mx, my, px + 8, ly - 3, pw - 16, 22)) {
                g_state.wifi_connected = (i == 0) ? 1 : 0;
                return 1;
            }
            ly += 26;
        }
        return 1;
    }

    /* For other popups just eat click if inside bounds */
    if (g_state.taskbar_popup == 2) {
        int pw = 260, ph = 160;
        int px = layout->tray_lan_x + 10 - pw / 2;
        if (px < 4) px = 4;
        int py = tb_y - ph - 8;
        return wizard_hit_test(mx, my, px, py, pw, ph);
    }
    if (g_state.taskbar_popup == 3) {
        int pw = 240, ph = 130;
        int px = layout->tray_bt_x + 10 - pw / 2;
        if (px < 4) px = 4;
        int py = tb_y - ph - 8;
        return wizard_hit_test(mx, my, px, py, pw, ph);
    }
    return 0;
}

static void handle_mouse_click(int mx, int my)
{
    const WizardLayout *layout = &g_layout;
    int tb_y = layout->window_height - layout->taskbar_height;

    /* ── If a popup is open, handle popup clicks first ── */
    if (g_state.taskbar_popup != 0) {
        if (handle_popup_click(mx, my)) return;
        /* Click outside popup → close it */
        g_state.taskbar_popup = 0;
        return;
    }

    /* ── Taskbar tray icon clicks (open popup) ── */
    if (my >= tb_y) {
        int iy = tb_y;  /* icon zone height = full taskbar */
        if (wizard_hit_test(mx, my, layout->tray_wifi_x - 4, iy,     28, layout->taskbar_height)) { g_state.taskbar_popup = 1; return; }
        if (wizard_hit_test(mx, my, layout->tray_lan_x - 4,  iy,     28, layout->taskbar_height)) { g_state.taskbar_popup = 2; return; }
        if (wizard_hit_test(mx, my, layout->tray_bt_x - 4,   iy,     28, layout->taskbar_height)) { g_state.taskbar_popup = 3; return; }
        if (wizard_hit_test(mx, my, layout->tray_volume_x-4, iy,     28, layout->taskbar_height)) { g_state.taskbar_popup = 4; return; }
        if (wizard_hit_test(mx, my, layout->tray_keyboard_x-4,iy,    32, layout->taskbar_height)) { g_state.taskbar_popup = 5; return; }
        return;
    }

    /* ── Sidebar: click on a page item to jump to it ── */
    for (int page_index = 0; page_index < WIZARD_PAGE_COUNT; page_index++) {
        int item_y = layout->sidebar_item_start_y + page_index * layout->sidebar_item_height;
        if (wizard_hit_test(mx, my, 4, item_y, layout->sidebar_width - 8,
                            layout->sidebar_item_height)) {
            g_state.current_page = page_index;
            return;
        }
    }

    /* ── Footer: Back button ── */
    int footer_y = layout->window_height - layout->taskbar_height - layout->footer_height;
    if (g_state.current_page > 0 &&
        wizard_hit_test(mx, my, layout->content_origin_x + 20, footer_y + 8, 110, 36)) {
        g_state.current_page--;
        return;
    }

    /* ── Footer: Next / Finish button ── */
    int next_btn_w = 148;
    int next_btn_x = layout->content_origin_x + layout->content_width - 20 - next_btn_w;
    if (wizard_hit_test(mx, my, next_btn_x, footer_y + 8, next_btn_w, 36)) {
        if (g_state.current_page < WIZARD_PAGE_COUNT - 1)
            g_state.current_page++;
        return;
    }

    /* ── Delegate to current page's click handler ── */
    switch (g_state.current_page) {
    case 0: setup_wizard_page_welcome_click(mx, my);  break;
    case 1: setup_wizard_page_account_click(mx, my);  break;
    case 2: setup_wizard_page_keyboard_click(mx, my); break;
    case 3: setup_wizard_page_datetime_click(mx, my); break;
    case 4: setup_wizard_page_sound_click(mx, my);    break;
    case 5: setup_wizard_page_done_click(mx, my);     break;
    }
}

static void handle_keyboard_event(uint16_t evdev_code, int32_t value)
{
    if (value == 0) return;  /* ignore key-up */

    /* ESC closes popup first, otherwise navigates back */
    if (evdev_code == 1 /* KEY_ESC */) {
        if (g_state.taskbar_popup) { g_state.taskbar_popup = 0; return; }
        if (g_state.current_page > 0) g_state.current_page--;
        return;
    }

    /* While a popup is open, ignore other keys */
    if (g_state.taskbar_popup) return;

    if (evdev_code == 28 /* KEY_ENTER */) {
        if (g_state.current_page < WIZARD_PAGE_COUNT - 1) g_state.current_page++;
        return;
    }
    if (evdev_code == 15 /* KEY_TAB */) {
        /* Tab cycles focused field on account page */
        if (g_state.current_page == 1)
            g_state.focused_field = (g_state.focused_field + 1) % 3;
        return;
    }

    /* Delegate typing to current page */
    if (g_state.current_page == 1)
        setup_wizard_page_account_key(evdev_code, value);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ENTRY POINT
 * ═══════════════════════════════════════════════════════════════════════════ */
void setup_main(void)
{
    serial_log("[setup] OcarinaOs Setup Wizard starting\n");

    /* ── Initialise default state ── */
    mem_set(&g_state, 0, sizeof(g_state));
    g_state.date_year    = 2026;
    g_state.date_month   = 3;
    g_state.date_day     = 17;
    g_state.time_hour    = 12;
    g_state.time_minute  = 0;
    g_state.timezone_index = 1;   /* UTC+0 */
    g_state.volume_percent = 75;
    g_state.mic_volume     = 60;
    g_state.lan_connected  = 1;   /* simulate wired active */
    g_state.focused_field  = 0;   /* username focused by default */
    g_state.mouse_x = 430;
    g_state.mouse_y = 260;

    /* ── Connect to compositor ── */
    sockaddr_un_t compositor_addr;
    mem_set(&compositor_addr, 0, sizeof(compositor_addr));
    compositor_addr.sun_family = AF_UNIX;
    str_copy(compositor_addr.sun_path, "/run/ocarina/compositor.sock");

    int compositor_socket = -1;
    for (int attempt = 0; attempt < 200; attempt++) {
        compositor_socket = (int)sys_socket(AF_UNIX, SOCK_STREAM, 0);
        if (compositor_socket < 0) {
            if (attempt == 0) serial_log("[setup] socket() failed, retrying\n");
            sys_yield();
            continue;
        }
        int64_t rc = sys_connect(compositor_socket, &compositor_addr,
                                 sizeof(compositor_addr));
        if (rc == 0) break;
        if (attempt == 0 || attempt == 10 || attempt == 50) {
            char msg[48];
            char *p = msg;
            const char *s = "[setup] connect attempt ";
            while (*s) *p++ = *s++;
            p = u32_to_dec(p, (uint32_t)attempt);
            *p++ = ' '; *p++ = 'r'; *p++ = 'c'; *p++ = '=';
            p = u32_to_dec(p, (uint32_t)(rc < 0 ? (uint32_t)(-rc) : 0));
            *p++ = '\n'; *p = '\0';
            serial_log(msg);
        }
        sys_close(compositor_socket);
        compositor_socket = -1;
        sys_yield();
    }
    if (compositor_socket < 0) {
        serial_log("[setup] ERROR: cannot connect to compositor\n");
        sys_exit(1);
    }
    serial_log("[setup] connected to compositor\n");

    /* ── Request window — ask for a large area; compositor clips to screen ── */
    msg_create_window_t create_request;
    mem_set(&create_request, 0, sizeof(create_request));
    create_request.hdr.type = MSG_CREATE_WINDOW;
    create_request.hdr.size = sizeof(create_request);
    create_request.x = 0;
    create_request.y = 0;
    create_request.w = 1280;
    create_request.h = 680;   /* leaves room for compositor title bar */
    str_copy(create_request.title, "OcarinaOs Setup");
    sys_send(compositor_socket, &create_request, sizeof(create_request));

    /* ── Receive window creation reply ── */
    msg_window_created_t window_reply;
    mem_set(&window_reply, 0, sizeof(window_reply));
    {
        pollfd_t wait_poll;
        wait_poll.fd     = compositor_socket;
        wait_poll.events = POLLIN;
        for (;;) {
            wait_poll.revents = 0;
            sys_poll(&wait_poll, 1, 100);
            if (wait_poll.revents & POLLIN) break;
        }
        int64_t n = sys_recv(compositor_socket, &window_reply, sizeof(window_reply));
        (void)n;
    }
    if (window_reply.hdr.type != MSG_WINDOW_CREATED) {
        serial_log("[setup] ERROR: did not receive MSG_WINDOW_CREATED\n");
        sys_exit(1);
    }

    /* Log actual dimensions granted by compositor */
    {
        char dbg[64];
        char *p = dbg;
        const char *pfx = "[setup] w=";
        while (*pfx) *p++ = *pfx++;
        p = u32_to_dec(p, (uint32_t)window_reply.w);
        *p++ = ' '; *p++ = 'h'; *p++ = '=';
        p = u32_to_dec(p, (uint32_t)window_reply.h);
        *p++ = '\n'; *p = '\0';
        serial_log(dbg);
    }

    serial_log("[setup] window created, initialising layout\n");

    /* ── Compute responsive layout from actual granted dimensions ── */
    wizard_layout_init(window_reply.w, window_reply.h);

    /* ── Map shared-memory framebuffer ── */
    char shm_device_path[80];
    str_copy(shm_device_path, "/dev/shm/");
    str_copy(shm_device_path + 9, window_reply.shm_name);

    int shm_file_descriptor = (int)sys_open(shm_device_path, 2 /* O_RDWR */);
    if (shm_file_descriptor < 0) {
        serial_log("[setup] ERROR: cannot open shm device\n");
        sys_exit(1);
    }

    void *mapped_memory = sys_mmap((void *)0, window_reply.shm_size,
                                   PROT_READ | PROT_WRITE, MAP_SHARED,
                                   shm_file_descriptor, 0);
    sys_close(shm_file_descriptor);
    if ((int64_t)mapped_memory < 0) {
        serial_log("[setup] ERROR: mmap failed\n");
        sys_exit(1);
    }
    g_framebuffer = (uint32_t *)mapped_memory;
    serial_log("[setup] framebuffer mapped, entering render loop\n");

    /* ── Render + event loop ── */
    msg_commit_t commit_message;
    mem_set(&commit_message, 0, sizeof(commit_message));
    commit_message.hdr.type  = MSG_COMMIT_BUFFER;
    commit_message.hdr.size  = sizeof(commit_message);
    commit_message.window_id = window_reply.window_id;

    pollfd_t event_poll;
    event_poll.fd     = compositor_socket;
    event_poll.events = POLLIN;

    for (;;) {
        render_frame();

        /* Submit rendered frame to compositor */
        commit_message.damage_x = 0;
        commit_message.damage_y = 0;
        commit_message.damage_w = (uint32_t)g_layout.window_width;
        commit_message.damage_h = (uint32_t)g_layout.window_height;
        sys_send(compositor_socket, &commit_message, sizeof(commit_message));

        /* Drain all pending input events (non-blocking: timeout=0) then yield */
        for (;;) {
            event_poll.revents = 0;
            int64_t events_ready = sys_poll(&event_poll, 1, 0);
            if (events_ready <= 0 || !(event_poll.revents & POLLIN)) break;

            msg_input_t input_event;
            mem_set(&input_event, 0, sizeof(input_event));
            int64_t bytes_read = sys_recv(compositor_socket,
                                          &input_event, sizeof(input_event));
            if (bytes_read <= 0) goto exit_loop;

            if (input_event.hdr.type == MSG_INPUT_EVENT) {
                if (input_event.ev_type == EV_REL) {
                    if (input_event.ev_code == REL_X) {
                        g_state.mouse_x += input_event.ev_value;
                        if (g_state.mouse_x < 0) g_state.mouse_x = 0;
                        if (g_state.mouse_x >= g_layout.window_width)
                            g_state.mouse_x = g_layout.window_width - 1;
                    } else if (input_event.ev_code == REL_Y) {
                        g_state.mouse_y += input_event.ev_value;
                        if (g_state.mouse_y < 0) g_state.mouse_y = 0;
                        if (g_state.mouse_y >= g_layout.window_height)
                            g_state.mouse_y = g_layout.window_height - 1;
                    }
                } else if (input_event.ev_type == EV_KEY) {
                    if (input_event.ev_code == BTN_LEFT && input_event.ev_value == 1) {
                        handle_mouse_click(g_state.mouse_x, g_state.mouse_y);
                    } else {
                        handle_keyboard_event((uint16_t)input_event.ev_code,
                                              input_event.ev_value);
                    }
                }
            }
            if (event_poll.revents & POLLHUP) goto exit_loop;
        }

        /* Yield to compositor so it can composite our frame */
        sys_yield();
    }
    exit_loop:;

    serial_log("[setup] wizard completed, exiting\n");
    sys_exit(0);
}
