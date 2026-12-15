/*
 * pages/setup_wizard_datetime.c — Date, time, and timezone page.
 *
 * Ubuntu-like world map: lighter ocean/land colors, clickable map to pick
 * timezone by longitude, red location pin, 8 timezone options shown as
 * pills, and spinner controls for year/month/day and hour/minute.
 */
#include "../setup_wizard.h"

/* ── Timezone metadata (8 common zones) ─────────────────────────────────── */
#define TZ_COUNT 8
static const char *k_tz_label[TZ_COUNT] = {
    "UTC-8 (PST)", "UTC-5 (EST)", "UTC+0 (GMT)", "UTC+1 (CET)",
    "UTC+3 (MSK)", "UTC+5 (PKT)", "UTC+8 (CST)", "UTC+9 (JST)",
};
static const char *k_tz_city[TZ_COUNT] = {
    "Los Angeles", "New York", "London", "Paris",
    "Moscow",      "Karachi",  "Beijing", "Tokyo",
};
static const int k_tz_lon_center[TZ_COUNT] = {
    -118, -74, -1, 15, 37, 67, 116, 139,
};
/* Timezone stripe half-width in degrees longitude */
static const int k_tz_stripe_hw[TZ_COUNT] = {
    14, 15, 15, 13, 16, 17, 15, 13,
};

/* ── Month metadata ────────────────────────────────────────────────────── */
static const char *k_month_names[12] = {
    "January","February","March","April","May","June",
    "July","August","September","October","November","December"
};
static const int k_month_day_count[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };

/* ── Continent bounding boxes [lon0, lat0, lon1, lat1] ─────────────────── */
static const int k_continent_boxes[][4] = {
    {-170, 70, -60, 15},   /* North America   */
    { -95, 20, -75,  5},   /* Central America */
    { -82, 12, -35,-55},   /* South America   */
    { -55, 80, -18, 60},   /* Greenland       */
    { -10, 70,  20, 36},   /* Western Europe  */
    {   5, 70,  30, 56},   /* Scandinavia     */
    {  20, 68,  40, 44},   /* Eastern Europe  */
    {  40, 72,  70, 50},   /* Russia West     */
    {  70, 75, 180, 50},   /* Russia East     */
    { -18, 37,  55,-35},   /* Africa          */
    {  25, 40,  60, 10},   /* Middle East     */
    {  60, 35,  90,  5},   /* South Asia      */
    {  95, 25, 145,-10},   /* SE Asia         */
    {  80, 55, 145, 20},   /* East Asia       */
    { 130, 45, 145, 30},   /* Japan           */
    { 113,-10, 155,-45},   /* Australia       */
    { 165,-34, 178,-47},   /* New Zealand     */
};
#define CONTINENT_COUNT 17

/* ── Map coordinate helpers ─────────────────────────────────────────────── */
static int map_lon_to_x(int map_x, int map_w, int lon)
{
    return map_x + (lon + 180) * map_w / 360;
}
static int map_lat_to_y(int map_y, int map_h, int lat)
{
    return map_y + (90 - lat) * map_h / 180;
}

/* ── World map renderer — Ubuntu-like light palette ──────────────────────── */
static int g_map_x, g_map_y, g_map_w, g_map_h;  /* saved for click handler */

static void draw_world_map(int mx, int my, int mw, int mh)
{
    g_map_x = mx; g_map_y = my; g_map_w = mw; g_map_h = mh;

    /* Ocean: medium blue */
    wizard_fill_rect(mx, my, mw, mh, 0xFF3B7EAD);
    wizard_stroke_rect(mx, my, mw, mh, 0xFF2C6A95);

    /* ── Continent blocks ── */
    for (int i = 0; i < CONTINENT_COUNT; i++) {
        int x0 = map_lon_to_x(mx, mw, k_continent_boxes[i][0]);
        int y0 = map_lat_to_y(my, mh, k_continent_boxes[i][1]);
        int x1 = map_lon_to_x(mx, mw, k_continent_boxes[i][2]);
        int y1 = map_lat_to_y(my, mh, k_continent_boxes[i][3]);
        if (x1 <= x0 || y1 <= y0) continue;
        /* Land fill */
        wizard_fill_rect(x0, y0, x1 - x0, y1 - y0, 0xFF5F8A52);
        /* Lighter top edge */
        if (y1 - y0 > 3)
            wizard_fill_rect(x0, y0, x1 - x0, 2, 0xFF7BA863);
        /* Darker bottom edge */
        if (y1 - y0 > 4)
            wizard_fill_rect(x0, y1 - 2, x1 - x0, 2, 0xFF4D7342);
    }

    /* ── Grid lines ── */
    uint32_t grid = 0xFF4B9AAA;
    /* Equator */
    wizard_horizontal_line(mx, map_lat_to_y(my, mh, 0), mw, grid);
    /* Tropics */
    wizard_horizontal_line(mx, map_lat_to_y(my, mh,  23), mw, 0xFF3D8A9A);
    wizard_horizontal_line(mx, map_lat_to_y(my, mh, -23), mw, 0xFF3D8A9A);
    /* Prime meridian */
    wizard_vertical_line(map_lon_to_x(mx, mw, 0), my, mh, grid);

    /* ── Selected timezone stripe overlay ── */
    int tz = g_state.timezone_index;
    if (tz >= 0 && tz < TZ_COUNT) {
        int lon_c  = k_tz_lon_center[tz];
        int lon_hw = k_tz_stripe_hw[tz];
        int sx0 = map_lon_to_x(mx, mw, lon_c - lon_hw);
        int sx1 = map_lon_to_x(mx, mw, lon_c + lon_hw);
        if (sx1 > sx0) {
            wizard_fill_rect_blended(sx0, my, sx1 - sx0, mh, 0x440EA5E9);
            wizard_vertical_line(sx0,     my, mh, 0xFF0EA5E9);
            wizard_vertical_line(sx0 + 1, my, mh, 0x880EA5E9);
            wizard_vertical_line(sx1 - 1, my, mh, 0x880EA5E9);
            wizard_vertical_line(sx1,     my, mh, 0xFF0EA5E9);
        }

        /* Location pin: red dot at center longitude, 35°N latitude */
        int pin_x = map_lon_to_x(mx, mw, lon_c);
        int pin_y = map_lat_to_y(my, mh, 35);
        wizard_fill_circle(pin_x, pin_y, 5, 0xFFEF4444);
        wizard_draw_ring(pin_x, pin_y, 5, 1, 0xFFDC2626);
        wizard_fill_circle(pin_x, pin_y, 2, COLOR_TEXT_WHITE);
    }
}

/* ── Spinner control ─────────────────────────────────────────────────────── */
static void draw_spinner(int x, int y, const char *label, int value, int zero_pad)
{
    wizard_draw_text(x + 4, y - 16, label, 1, COLOR_TEXT_MEDIUM);

    wizard_fill_rounded_rect(x, y, 58, 30, 7, COLOR_CARD);
    wizard_stroke_rounded_rect(x, y, 58, 30, 7, 1, COLOR_BORDER);

    char buf[8]; int bl = 0;
    if (zero_pad && value < 10) buf[bl++] = '0';
    int v = value; char tmp[8]; int tl = 0;
    do { tmp[tl++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = tl - 1; i >= 0; i--) buf[bl++] = tmp[i];
    buf[bl] = '\0';

    int tw = wizard_measure_text_width(buf, 1);
    wizard_draw_text(x + (58 - tw) / 2, y + 11, buf, 1, COLOR_TEXT_DARK);

    /* Up arrow */
    wizard_fill_rounded_rect(x + 18, y - 16, 22, 13, 4, COLOR_CARD);
    wizard_stroke_rounded_rect(x + 18, y - 16, 22, 13, 4, 1, COLOR_BORDER);
    wizard_draw_icon(x + 19, y - 16, WIZARD_ICON_ARROW_UP, COLOR_ACCENT);

    /* Down arrow */
    wizard_fill_rounded_rect(x + 18, y + 32, 22, 13, 4, COLOR_CARD);
    wizard_stroke_rounded_rect(x + 18, y + 32, 22, 13, 4, 1, COLOR_BORDER);
    wizard_draw_icon(x + 19, y + 32, WIZARD_ICON_ARROW_DOWN, COLOR_ACCENT);
}

void setup_wizard_page_datetime_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;
    int content_h = layout->content_height;

    wizard_draw_section_header("Date & Time",
                               "Select your timezone and set the system clock",
                               WIZARD_ICON_CLOCK);

    /* ── World map ── */
    int map_margin = 20;
    int map_x = content_x + map_margin;
    int map_y = 76;
    int map_w = content_w - map_margin * 2;
    int map_h = content_h * 33 / 100;
    if (map_h < 90) map_h = 90;
    if (map_h > 200) map_h = 200;

    draw_world_map(map_x, map_y, map_w, map_h);

    /* ── Selected city label below map ── */
    int tz = g_state.timezone_index;
    if (tz >= 0 && tz < TZ_COUNT) {
        int label_y = map_y + map_h + 6;
        /* Background pill */
        int lw = wizard_measure_text_width(k_tz_city[tz], 1) + 28;
        int lx = map_x;
        wizard_fill_rounded_rect(lx, label_y, lw, 18, 5, COLOR_CARD);
        wizard_stroke_rounded_rect(lx, label_y, lw, 18, 5, 1, 0xFF7DD3FC);
        /* Location pin dot */
        wizard_fill_circle(lx + 9, label_y + 9, 4, 0xFFEF4444);
        /* City name */
        wizard_draw_text(lx + 18, label_y + 5, k_tz_city[tz], 1, COLOR_TEXT_DARK);
        /* Timezone label on right */
        int tz_lw = wizard_measure_text_width(k_tz_label[tz], 1);
        wizard_draw_text(map_x + map_w - tz_lw, label_y + 5, k_tz_label[tz],
                         1, COLOR_ACCENT);
    }

    /* ── Timezone pills (4 per row, 2 rows for 8 timezones) ── */
    int pill_y = map_y + map_h + 30;
    int pill_margin = map_margin;
    int pill_cols = 4;
    int pill_gap  = 6;
    int pill_w = (content_w - pill_margin * 2 - (pill_cols - 1) * pill_gap) / pill_cols;
    int pill_h = 22;

    for (int i = 0; i < TZ_COUNT; i++) {
        int col = i % pill_cols;
        int row = i / pill_cols;
        int px_ = content_x + pill_margin + col * (pill_w + pill_gap);
        int py_ = pill_y + row * (pill_h + 5);
        int sel = (i == g_state.timezone_index);

        if (sel) {
            wizard_gradient_horizontal(px_, py_, pill_w, pill_h,
                                       0xFF0EA5E9, 0xFF6366F1);
            wizard_stroke_rounded_rect(px_, py_, pill_w, pill_h, 5, 1, 0xFF0284C7);
        } else {
            wizard_fill_rounded_rect(px_, py_, pill_w, pill_h, 5, COLOR_CARD);
            wizard_stroke_rounded_rect(px_, py_, pill_w, pill_h, 5, 1, COLOR_BORDER);
        }
        uint32_t tc = sel ? COLOR_TEXT_WHITE : COLOR_TEXT_MEDIUM;
        int lw2 = wizard_measure_text_width(k_tz_label[i], 1);
        wizard_draw_text(px_ + (pill_w - lw2) / 2, py_ + 7, k_tz_label[i], 1, tc);
    }

    /* ── Date and time spinners ── */
    int spinner_y  = pill_y + 2 * (pill_h + 5) + 28;
    int spinner_bx = content_x + map_margin;

    draw_spinner(spinner_bx +   0, spinner_y, "Year",   g_state.date_year,  0);
    draw_spinner(spinner_bx +  68, spinner_y, "Month",  g_state.date_month, 0);
    draw_spinner(spinner_bx + 136, spinner_y, "Day",    g_state.date_day,   1);

    wizard_vertical_line(spinner_bx + 206, spinner_y, 30, COLOR_BORDER);

    draw_spinner(spinner_bx + 216, spinner_y, "Hour",   g_state.time_hour,   1);
    draw_spinner(spinner_bx + 284, spinner_y, "Minute", g_state.time_minute, 1);

    wizard_draw_text(spinner_bx + 275, spinner_y + 9, ":", 2, COLOR_TEXT_MEDIUM);

    /* Month name hint */
    wizard_draw_text_centered(spinner_bx + 68 + 29, spinner_y + 34,
                              k_month_names[g_state.date_month - 1],
                              1, COLOR_TEXT_LIGHT);
}

void setup_wizard_page_datetime_click(int mx, int my)
{
    const WizardLayout *layout = &g_layout;
    int content_x  = layout->content_origin_x;
    int content_w  = layout->content_width;
    int content_h  = layout->content_height;
    int map_margin = 20;
    int map_h      = content_h * 33 / 100;
    if (map_h < 90) map_h = 90;
    if (map_h > 200) map_h = 200;
    int map_y      = 76;
    int pill_y     = map_y + map_h + 30;
    int pill_cols  = 4;
    int pill_gap   = 6;
    int pill_w     = (content_w - map_margin * 2 - (pill_cols - 1) * pill_gap) / pill_cols;
    int pill_h     = 22;
    int spinner_y  = pill_y + 2 * (pill_h + 5) + 28;
    int base_x     = content_x + map_margin;

    /* Click on map → select timezone by longitude */
    if (wizard_hit_test(mx, my, g_map_x, g_map_y, g_map_w, g_map_h)) {
        /* Convert x pixel to longitude */
        int lon = -180 + (mx - g_map_x) * 360 / g_map_w;
        /* Find nearest timezone by center longitude */
        int best = 0, best_dist = 9999;
        for (int i = 0; i < TZ_COUNT; i++) {
            int d = k_tz_lon_center[i] - lon;
            if (d < 0) d = -d;
            if (d < best_dist) { best_dist = d; best = i; }
        }
        g_state.timezone_index = best;
        return;
    }

    /* Timezone pills (2 rows of 4) */
    for (int i = 0; i < TZ_COUNT; i++) {
        int col = i % pill_cols;
        int row = i / pill_cols;
        int px_ = content_x + map_margin + col * (pill_w + pill_gap);
        int py_ = pill_y + row * (pill_h + 5);
        if (wizard_hit_test(mx, my, px_, py_, pill_w, pill_h)) {
            g_state.timezone_index = i; return;
        }
    }

    /* Spinner up arrows */
    if (wizard_hit_test(mx, my, base_x +  18, spinner_y-16, 22,13)) { g_state.date_year++;  return; }
    if (wizard_hit_test(mx, my, base_x +  86, spinner_y-16, 22,13)) { if(g_state.date_month<12)g_state.date_month++; return; }
    if (wizard_hit_test(mx, my, base_x + 154, spinner_y-16, 22,13)) { int mx2=k_month_day_count[g_state.date_month-1]; if(g_state.date_day<mx2)g_state.date_day++; return; }
    if (wizard_hit_test(mx, my, base_x + 234, spinner_y-16, 22,13)) { if(g_state.time_hour<23)g_state.time_hour++; return; }
    if (wizard_hit_test(mx, my, base_x + 302, spinner_y-16, 22,13)) { if(g_state.time_minute<59)g_state.time_minute++; return; }

    /* Spinner down arrows */
    if (wizard_hit_test(mx, my, base_x +  18, spinner_y+32, 22,13)) { if(g_state.date_year>2000)g_state.date_year--; return; }
    if (wizard_hit_test(mx, my, base_x +  86, spinner_y+32, 22,13)) { if(g_state.date_month>1)g_state.date_month--; return; }
    if (wizard_hit_test(mx, my, base_x + 154, spinner_y+32, 22,13)) { if(g_state.date_day>1)g_state.date_day--; return; }
    if (wizard_hit_test(mx, my, base_x + 234, spinner_y+32, 22,13)) { if(g_state.time_hour>0)g_state.time_hour--; return; }
    if (wizard_hit_test(mx, my, base_x + 302, spinner_y+32, 22,13)) { if(g_state.time_minute>0)g_state.time_minute--; return; }
}
