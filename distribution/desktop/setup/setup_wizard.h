/*
 * distribution/desktop/setup/setup_wizard.h — Shared types, layout, palette, and API
 * for the OcarinaOs Setup Wizard compositor client.
 *
 * All rendering functions and global state are declared here so that each
 * page module (pages/setup_wizard_*.c) can include only this one header.
 */
#pragma once
#include <stdint.h>
#include "../compositor/proto.h"
#include "../../userspace/libc/syscall.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * COLOUR PALETTE  —  dark navy sidebar + light content + sky-blue accent
 * ═══════════════════════════════════════════════════════════════════════════ */
#define COLOR_SIDEBAR_DARK        0xFF0B1120
#define COLOR_SIDEBAR_BASE        0xFF0F172A
#define COLOR_SIDEBAR_ITEM_HOVER  0xFF1E293B
#define COLOR_SIDEBAR_DIVIDER     0xFF1E3A5C

#define COLOR_ACCENT              0xFF0EA5E9   /* sky-400  */
#define COLOR_ACCENT_DARK         0xFF0284C7   /* sky-600  */
#define COLOR_ACCENT_GLOW         0xFF38BDF8   /* sky-300  */
#define COLOR_PURPLE              0xFF7C3AED   /* violet-600 */
#define COLOR_GREEN               0xFF22C55E   /* green-500 */
#define COLOR_GREEN_DARK          0xFF16A34A   /* green-600 */
#define COLOR_AMBER               0xFFF59E0B   /* amber-400 */
#define COLOR_RED                 0xFFEF4444   /* red-500   */

#define COLOR_CONTENT_BG          0xFFF1F5F9   /* slate-100 */
#define COLOR_CARD                0xFFFFFFFF
#define COLOR_CARD_HOVER          0xFFF8FAFC
#define COLOR_CARD_SELECTED_BG    0xFFEFF6FF   /* blue-50   */
#define COLOR_CARD_SELECTED_BORDER 0xFF0EA5E9

#define COLOR_TEXT_DARK           0xFF0F172A   /* slate-900 */
#define COLOR_TEXT_MEDIUM         0xFF475569   /* slate-600 */
#define COLOR_TEXT_LIGHT          0xFF94A3B8   /* slate-400 */
#define COLOR_TEXT_WHITE          0xFFFFFFFF
#define COLOR_TEXT_ACCENT         0xFF0EA5E9

#define COLOR_BORDER              0xFFE2E8F0   /* slate-200 */
#define COLOR_BORDER_FOCUS        0xFF0EA5E9
#define COLOR_INPUT_BG            0xFFF8FAFC
#define COLOR_INPUT_BORDER        0xFFCBD5E1
#define COLOR_INPUT_BORDER_FOCUS  0xFF0EA5E9

#define COLOR_FOOTER_BG           0xFFFFFFFF
#define COLOR_BUTTON_NEXT_BG      0xFF0EA5E9
#define COLOR_BUTTON_BACK_BG      0xFFE2E8F0
#define COLOR_BUTTON_BACK_TEXT    0xFF475569

#define COLOR_MAP_SEA             0xFF3B7EAD   /* medium blue ocean — Ubuntu-like */
#define COLOR_MAP_LAND            0xFF5F8A52   /* olive green land */
#define COLOR_MAP_LAND_LIGHT      0xFF7BA863   /* lighter green highlight */
#define COLOR_MAP_GRID            0xFF4B9AAA   /* subtle blue grid */
#define COLOR_MAP_TZ_OVERLAY      0x550EA5E9   /* 33% alpha blue stripe */
#define COLOR_MAP_TZ_BORDER       0xFF0EA5E9

/* ═══════════════════════════════════════════════════════════════════════════
 * LAYOUT  —  computed from actual window dimensions given by compositor
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    int window_width;
    int window_height;
    int sidebar_width;       /* ≈23% of window_width */
    int footer_height;       /* fixed: 52 px */
    int taskbar_height;      /* fixed: 46 px */
    int content_origin_x;   /* == sidebar_width */
    int content_width;       /* window_width - sidebar_width */
    int content_height;      /* window_height - footer_height */
    int sidebar_item_height; /* vertical slot per page in sidebar */
    int sidebar_item_start_y;/* y where first sidebar item begins */
    /* Tray icon hit zones (updated each frame by draw_taskbar) */
    int tray_wifi_x;
    int tray_lan_x;
    int tray_bt_x;
    int tray_volume_x;
    int tray_keyboard_x;
    int tray_bell_x;
    int tray_mic_x;
} WizardLayout;

/* ═══════════════════════════════════════════════════════════════════════════
 * WIZARD STATE  —  all user-entered values
 * ═══════════════════════════════════════════════════════════════════════════ */
#define WIZARD_PAGE_COUNT  6

typedef struct {
    /* Navigation */
    int current_page;   /* 0-5 */

    /* Page 1 – Account */
    char username[64];
    int  username_length;
    int  username_cursor;    /* cursor position 0..username_length */

    char fullname[64];
    int  fullname_length;
    int  fullname_cursor;

    char password[64];
    int  password_length;
    int  password_cursor;

    int  focused_field;      /* 0=username 1=fullname 2=password */

    /* Page 2 – Keyboard */
    int keyboard_layout_index;  /* 0=US 1=HU 2=DE 3=FR */

    /* Page 3 – Date & Time */
    int date_year, date_month, date_day;
    int time_hour, time_minute;
    int timezone_index;  /* 0=UTC-5 1=UTC+0 2=UTC+1 3=UTC+8 */

    /* Page 4 – Sound */
    int volume_percent;   /* 0-100 */
    int audio_muted;      /* 0 or 1 */
    int mic_volume;       /* 0-100 */
    int mic_muted;        /* 0 or 1 */
    int output_device_index;  /* 0=Speakers 1=Headphones */

    /* Network status */
    int lan_connected;    /* 1 = wired connected */
    int wifi_connected;   /* 1 = wireless connected */

    /* Taskbar popup: 0=none 1=wifi 2=lan 3=bt 4=sound 5=keyboard */
    int taskbar_popup;

    /* Mouse */
    int mouse_x, mouse_y;
} WizardState;

/* ═══════════════════════════════════════════════════════════════════════════
 * ICON IDs
 * ═══════════════════════════════════════════════════════════════════════════ */
#define WIZARD_ICON_WELCOME   0
#define WIZARD_ICON_USER      1
#define WIZARD_ICON_KEYBOARD  2
#define WIZARD_ICON_CLOCK     3
#define WIZARD_ICON_SOUND     4
#define WIZARD_ICON_CHECKMARK 5
#define WIZARD_ICON_GLOBE     6
#define WIZARD_ICON_DISK      7
#define WIZARD_ICON_ARROW_UP  8
#define WIZARD_ICON_ARROW_DOWN 9
#define WIZARD_ICON_CHEVRON   10
#define WIZARD_ICON_WIFI    11
#define WIZARD_ICON_BT      12
#define WIZARD_ICON_LAN     13
#define WIZARD_ICON_VOLUME  14
#define WIZARD_ICON_BELL    15
#define WIZARD_ICON_MIC     16

/* ═══════════════════════════════════════════════════════════════════════════
 * GLOBAL INSTANCES  (defined in setup_wizard_main.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
extern uint32_t    *g_framebuffer;
extern WizardLayout g_layout;
extern WizardState  g_state;

/* ═══════════════════════════════════════════════════════════════════════════
 * DRAWING API  (implemented in setup_wizard_draw.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
void wizard_draw_pixel(int x, int y, uint32_t color);
void wizard_fill_rect(int x, int y, int w, int h, uint32_t color);
void wizard_fill_rect_blended(int x, int y, int w, int h, uint32_t color_argb);
void wizard_horizontal_line(int x, int y, int w, uint32_t color);
void wizard_vertical_line(int x, int y, int h, uint32_t color);
void wizard_stroke_rect(int x, int y, int w, int h, uint32_t color);
void wizard_fill_rounded_rect(int x, int y, int w, int h, int radius, uint32_t color);
void wizard_stroke_rounded_rect(int x, int y, int w, int h, int radius, int thickness, uint32_t color);
void wizard_fill_circle(int cx, int cy, int radius, uint32_t color);
void wizard_draw_ring(int cx, int cy, int radius, int thickness, uint32_t color);
void wizard_gradient_vertical(int x, int y, int w, int h, uint32_t color_top, uint32_t color_bottom);
void wizard_gradient_horizontal(int x, int y, int w, int h, uint32_t color_left, uint32_t color_right);
void wizard_draw_character(int x, int y, char ch, int scale, uint32_t color);
void wizard_draw_text(int x, int y, const char *text, int scale, uint32_t color);
void wizard_draw_text_centered(int cx, int y, const char *text, int scale, uint32_t color);
int  wizard_measure_text_width(const char *text, int scale);
void wizard_draw_shadow_rect(int x, int y, int w, int h, int radius);

/* ═══════════════════════════════════════════════════════════════════════════
 * ICON API  (implemented in setup_wizard_icons.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
void wizard_draw_icon(int x, int y, int icon_id, uint32_t color);

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE API  (implemented in pages/setup_wizard_*.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
void setup_wizard_page_welcome_draw(void);
void setup_wizard_page_account_draw(void);
void setup_wizard_page_keyboard_draw(void);
void setup_wizard_page_datetime_draw(void);
void setup_wizard_page_sound_draw(void);
void setup_wizard_page_done_draw(void);

void setup_wizard_page_welcome_click(int mx, int my);
void setup_wizard_page_account_click(int mx, int my);
void setup_wizard_page_keyboard_click(int mx, int my);
void setup_wizard_page_datetime_click(int mx, int my);
void setup_wizard_page_sound_click(int mx, int my);
void setup_wizard_page_done_click(int mx, int my);

void setup_wizard_page_account_key(uint16_t evdev_code, int32_t value);

/* ═══════════════════════════════════════════════════════════════════════════
 * SHARED UI HELPERS  (implemented in setup_wizard_main.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Draw a labelled section header (icon + large title + subtitle + divider) */
void wizard_draw_section_header(const char *title, const char *subtitle, int icon_id);
/* Draw a card panel (white rounded rect with optional shadow) */
void wizard_draw_card(int x, int y, int w, int h, int selected);
/* Draw a text input field; cursor_pos = -1 means cursor at end */
void wizard_draw_input_field(int x, int y, int w, int h, const char *value,
                              int cursor_pos, int focused, int is_password);
/* Draw a toggle switch */
void wizard_draw_toggle(int x, int y, int on);
/* Draw a horizontal progress bar */
void wizard_draw_progress_bar(int x, int y, int w, int h,
                               int value_percent, uint32_t color_fill);

/* ═══════════════════════════════════════════════════════════════════════════
 * LAYOUT HELPERS
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Convert a percentage of content area to absolute coordinates */
static inline int layout_content_x_pct(int pct)
{
    return g_layout.content_origin_x + g_layout.content_width * pct / 100;
}
static inline int layout_content_y_pct(int pct)
{
    return g_layout.content_height * pct / 100;
}
static inline int layout_content_abs_x(int offset_from_content_left)
{
    return g_layout.content_origin_x + offset_from_content_left;
}

/* Helpers to check hit inside a rectangle */
static inline int wizard_hit_test(int px, int py, int rx, int ry, int rw, int rh)
{
    return px >= rx && px < rx+rw && py >= ry && py < ry+rh;
}
