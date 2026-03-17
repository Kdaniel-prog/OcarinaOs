/* kernel/setup/wz_datetime.c — PAGE 4: Date & Time */
#include "wizard_internal.h"
#include "net/tcpip.h"

/* ── Timezone table ── */
#define DT_TZ_COUNT 18
static const struct { const char *region; const char *city; int utc_h; }
g_tzp[DT_TZ_COUNT] = {
    {"Americas","Los Angeles",-8}, {"Americas","Denver",   -7},
    {"Americas","Chicago",   -6}, {"Americas","New York", -5},
    {"Americas","Sao Paulo", -3}, {"Atlantic","Azores",   -1},
    {"Europe",  "London",     0}, {"Europe",  "Paris",     1},
    {"Africa",  "Cairo",      2}, {"Europe",  "Moscow",    3},
    {"Asia",    "Dubai",      4}, {"Asia",    "Karachi",   5},
    {"Asia",    "Dhaka",      6}, {"Asia",    "Bangkok",   7},
    {"Asia",    "Shanghai",   8}, {"Asia",    "Tokyo",     9},
    {"Pacific", "Sydney",    10}, {"Pacific", "Auckland", 12},
};
static const char *g_mnth_s[12]={
    "Jan","Feb","Mar","Apr","May","Jun",
    "Jul","Aug","Sep","Oct","Nov","Dec"
};

/* ── State bundle ── */
typedef struct {
    int hour, minute, day, month, year;
    int use_24h, net_time, tz_idx;
    char tz_search[32];
    int  tz_search_len, tz_search_cur, tz_search_focused;
    int  last_blink2;
    int  dt_type_buf, dt_type_cnt;
    int  hn, hb;
    int body_y, lp_x, lp_w;
    int srch_bar_y, srch_bar_h, map_h, map_y;
    int rp_x, rp_w;
    int net_y, sep_y, tlbl_y;
    int tarr_up_y, time_y, tarr_dn_y, radio_y;
    int dlbl_y, darr_up_y, date_y, darr_dn_y;
    int thw, tmw, tcolon, thx, tmx;
    int ddw, dmonw, dyw, dgap, ddx, dmonx, dyx;
    btn_t *bnext, *bback;
    /* network sync status */
    char     sync_msg[48];
    uint32_t sync_color;
} dt_state_t;

/* Latitude % table for map pin */
static const int g_tz_lat_pct[DT_TZ_COUNT] = {
    36, 34, 33, 33,   /* LA, Denver, Chicago, NY   */
    74, 39,           /* Sao Paulo, Azores          */
    27, 28,           /* London, Paris              */
    40, 24,           /* Cairo, Moscow              */
    43, 43,           /* Dubai, Karachi             */
    45, 51,           /* Dhaka, Bangkok             */
    39, 36,           /* Shanghai, Tokyo            */
    82, 84,           /* Sydney, Auckland           */
};

/* ── Spin / large box helpers ── */
static void dt_draw_spin_box(int x, int y, int w, int h,
                              const char *val, const char *lbl, int foc)
{
    uint32_t bdr = foc ? C_BORDER_FOCUS : C_BORDER;
    uint32_t bg  = foc ? C_PANEL        : C_INPUT_BG;
    gfx_fill_rect_rounded(x, y, w, h, R_INP, bg);
    gfx_draw_rect_rounded(x, y, w, h, R_INP, bdr);
    if (foc)
        gfx_draw_rect_rounded(x-1, y-1, w+2, h+2, R_INP+1, C_ACCENT_GLOW);
    int gh = wz_glyphh(13);
    wz_textc(x+w/2, y+(h-gh)/2, val, foc ? C_ACCENT : C_T1, bg, 13);
    gfx_fill_rect(x, y+h+2, w, 14, C_PANEL);
    wz_textc(x+w/2, y+h+3, lbl, C_T3, C_PANEL, 11);
}

static void dt_draw_large_box(int x, int y, int w, const char *val, int foc)
{
    uint32_t bdr = foc ? C_BORDER_FOCUS : C_BORDER;
    uint32_t bg  = foc ? C_PANEL        : C_INPUT_BG;
    gfx_fill_rect_rounded(x, y, w, 48, R_INP, bg);
    gfx_draw_rect_rounded(x, y, w, 48, R_INP, bdr);
    if (foc)
        gfx_draw_rect_rounded(x-1, y-1, w+2, 50, R_INP+1, C_ACCENT_GLOW);
    int gh = wz_glyphh(20);
    wz_textc(x+w/2, y+(48-gh)/2, val, foc ? C_ACCENT : C_T1, bg, 20);
}

static void dt_draw_arr(int cx, int y, int up, int foc)
{
    uint32_t ac = foc ? C_ACCENT : C_T3;
    if (up) {
        gfx_fill_rect(cx-1, y,   3, 2, ac);
        gfx_fill_rect(cx-2, y+3, 5, 2, ac);
        gfx_fill_rect(cx-5, y+6,11, 2, ac);
        gfx_fill_rect(cx-7, y+9,15, 2, ac);
    } else {
        gfx_fill_rect(cx-7, y,  15, 2, ac);
        gfx_fill_rect(cx-5, y+3,11, 2, ac);
        gfx_fill_rect(cx-2, y+6, 5, 2, ac);
        gfx_fill_rect(cx-1, y+9, 3, 2, ac);
    }
}

/* ── World map ── */
static void dt_draw_map(dt_state_t *s)
{
    int mapx = s->lp_x, mapy = s->map_y, mw = s->lp_w, mh = s->map_h;
    uint32_t ocean = 0x5B9DBF, land = 0x6B9E55, grat = 0x4A88A8;

    gfx_fill_rect_rounded(mapx, mapy, mw, mh, 6, ocean);
    for (int i = 1; i < 3; i++) gfx_hline(mapx, mapy+i*mh/3, mw, grat);
    for (int i = 1; i < 4; i++) gfx_vline(mapx+i*mw/4, mapy, mh, grat);

#define M(xp,yp,wp,hp) gfx_fill_rect(mapx+(xp)*mw/100,mapy+(yp)*mh/100, \
    (wp)*mw/100+1,(hp)*mh/100+1,land)
    /* North America */
    M( 1, 8,18,16); M( 7,18,22,18); M(14,31,16,12);
    M(22,30, 8,14); M(23,41, 2, 8); M(13,39, 8,12); M(15,48, 5, 9);
    M(25, 0,11,16); /* Greenland */
    /* South America */
    M(15,50, 8, 7); M(14,54,12,12); M(15,63,13,15); M(16,75,10,10);
    M(17,83, 7, 9); M(17,91, 4, 6);
    /* Europe */
    M(46, 7, 4,10); M(48,12, 6,14); M(44,18,13,12); M(44,25, 4, 6);
    M(49,25, 3, 8); M(52,22, 7, 8); M(56,26, 5, 5);
    /* Africa */
    M(44,27,14,20); M(44,44,16,14); M(54,36, 8,10); M(44,55,18,18);
    M(46,70,14,18); M(61,64, 4,11);
    /* Asia: Russia */
    M(57, 2,42,20); M(86, 4,14,18);
    /* Middle East */
    M(56,24,12,14); M(60,30,10,18); M(59,43, 9,14);
    /* Central Asia */
    M(62,18,15,14);
    /* South / East Asia */
    M(66,28, 8,10); M(67,36, 8,20); M(74,28,16,10); M(72,16,18,14);
    M(84,16, 6,16); M(85,19, 6,18);
    /* SE Asia */
    M(74,40, 9,14); M(77,52, 5, 8); M(82,42, 5,12); M(75,55, 8, 5);
    M(79,56,10, 6); M(79,60, 8, 4); M(82,56, 4, 6); M(85,55,10, 6);
    /* Australia */
    M(81,59,14,22); M(87,58, 5, 4); M(96,68, 3,10);
    /* Antarctica */
    M( 0,92,100, 8);
#undef M

    int bw = mw/28; if (bw < 4) bw = 4;
    int bx = mapx + (g_tzp[s->tz_idx].utc_h + 12)*mw/24 - bw/2;
    gfx_fill_rect(bx,   mapy, bw,   mh, 0x3090D8);
    gfx_fill_rect(bx+1, mapy, bw-2, mh, 0x60B8FF);
    gfx_vline(bx+bw/2, mapy, mh, 0xB0DDFF);

    int pin_x = mapx + (g_tzp[s->tz_idx].utc_h + 12)*mw/24;
    int pin_y = mapy + g_tz_lat_pct[s->tz_idx]*mh/100;
    gfx_fill_ellipse(pin_x, pin_y, 6, 6, 0xEF4444);
    gfx_draw_ellipse(pin_x, pin_y, 6, 6, 0xFFFFFF);
    gfx_fill_ellipse(pin_x, pin_y, 2, 2, 0xFFFFFF);

    {
        char utcbuf[12];
        int  h = g_tzp[s->tz_idx].utc_h;
        utcbuf[0]='U'; utcbuf[1]='T'; utcbuf[2]='C';
        int p = 3;
        if (h >= 0) { utcbuf[p++] = '+'; }
        else        { utcbuf[p++] = '-'; h = -h; }
        if (h >= 10) utcbuf[p++] = '0' + h/10;
        utcbuf[p++] = '0' + h%10;
        utcbuf[p] = 0;
        int tw = font_atlas_str_w(utcbuf, 10);
        int tx = bx + bw/2 - tw/2;
        if (tx + tw > mapx + mw - 2) tx = mapx + mw - 2 - tw;
        if (tx < mapx + 2)           tx = mapx + 2;
        font_atlas_draw_str(tx, mapy+4, utcbuf, 0xFFFFFF, 0xFF000000, 10);
    }
    gfx_draw_rect_rounded(mapx, mapy, mw, mh, 6, 0x2563A0);
}

/* ── TZ search bar ── */
static void dt_draw_tz_search(dt_state_t *s)
{
    uint32_t sbg = s->tz_search_focused ? C_PANEL    : C_INPUT_BG;
    uint32_t sbd = s->tz_search_focused ? C_ACCENT   : C_BORDER;
    gfx_fill_rect_rounded(s->lp_x, s->srch_bar_y, s->lp_w, s->srch_bar_h, R_INP, sbg);
    gfx_draw_rect_rounded(s->lp_x, s->srch_bar_y, s->lp_w, s->srch_bar_h, R_INP, sbd);
    if (s->tz_search_focused)
        gfx_draw_rect_rounded(s->lp_x-1, s->srch_bar_y-1,
                              s->lp_w+2,  s->srch_bar_h+2, R_INP+1, C_ACCENT_GLOW);
    int tx = s->lp_x + 18;
    int ty = s->srch_bar_y + (s->srch_bar_h - wz_glyphh(13)) / 2;
    if (s->tz_search_len == 0)
        wz_text(tx, ty, "Search for a city...", C_T3, sbg, 13);
    else
        wz_text(tx, ty, s->tz_search, C_T1, sbg, 13);
    if (s->tz_search_focused) {
        char tmp[32]; int k = 0;
        int cp = s->tz_search_cur;
        if (cp > s->tz_search_len) cp = s->tz_search_len;
        while (k < cp) { tmp[k] = s->tz_search[k]; k++; }
        tmp[k] = 0;
        int cw = wz_strw(tmp, 13);
        uint32_t cc = wz_blink_on() ? C_ACCENT : sbg;
        gfx_fill_rect(tx + cw, s->srch_bar_y+8, 2, s->srch_bar_h-16, cc);
    }
}

/* ── TZ region/city row ── */
static void dt_draw_tz_row(dt_state_t *s)
{
    int rx = s->lp_x, ry = s->map_y + s->map_h + 10, rw = s->lp_w;
    int bw = (rw - 8) / 2;
    gfx_fill_rect(rx, ry, rw, 42, C_PANEL);
    gfx_fill_rect_rounded(rx,      ry, bw, 38, R_INP, C_INPUT_BG);
    gfx_draw_rect_rounded(rx,      ry, bw, 38, R_INP, C_BORDER_FOCUS);
    font_atlas_draw_str(rx+8, ry+4,  "Region",                 C_T3, C_INPUT_BG, 11);
    font_atlas_draw_str(rx+8, ry+18, g_tzp[s->tz_idx].region,  C_T1, C_INPUT_BG, 13);
    int cx = rx + bw + 8;
    gfx_fill_rect_rounded(cx,      ry, bw, 38, R_INP, C_INPUT_BG);
    gfx_draw_rect_rounded(cx,      ry, bw, 38, R_INP, C_BORDER_FOCUS);
    font_atlas_draw_str(cx+8, ry+4,  "City",                   C_T3, C_INPUT_BG, 11);
    font_atlas_draw_str(cx+8, ry+18, g_tzp[s->tz_idx].city,    C_T1, C_INPUT_BG, 13);
}

/* ── Network time sync via HTTP Date header ── */
/*
 * Makes a HEAD / HTTP/1.0 request to any HTTP server (google.com) and
 * parses the Date: response header which is always in UTC.
 * Applies the currently selected UTC offset to derive local time.
 */
static void dt_net_sync(dt_state_t *s)
{
    if (!net_ready()) {
        wz_scopy(s->sync_msg, "No network available.", 48);
        s->sync_color = C_ERR; return;
    }

    /* DNS lookup — google.com is always reachable via SLIRP */
    uint8_t ip[4];
    if (net_dns_lookup("google.com", ip) != 0) {
        wz_scopy(s->sync_msg, "DNS failed.", 48);
        s->sync_color = C_ERR; return;
    }

    if (net_tcp_connect(ip, 80) != 0) {
        wz_scopy(s->sync_msg, "Connection failed.", 48);
        s->sync_color = C_ERR; return;
    }

    /* Minimal HTTP HEAD request to get Date header */
    const char *req = "HEAD / HTTP/1.0\r\nHost: google.com\r\n\r\n";
    int rl = 0; while(req[rl]) rl++;
    net_tcp_send((const uint8_t *)req, rl);

    char buf[1024];
    int n = net_tcp_recv((uint8_t *)buf, 1023, 4000);
    net_tcp_close();

    if (n <= 0) {
        wz_scopy(s->sync_msg, "No response.", 48);
        s->sync_color = C_ERR; return;
    }
    buf[n] = 0;

    /* Find "Date: " header (case-sensitive, standard HTTP) */
    char *p = buf;
    for (; *p; p++) {
        if (p[0]=='D'&&p[1]=='a'&&p[2]=='t'&&p[3]=='e'&&p[4]==':'&&p[5]==' ')
            break;
    }
    if (!*p) {
        wz_scopy(s->sync_msg, "No Date header.", 48);
        s->sync_color = C_ERR; return;
    }
    p += 6; /* skip "Date: " */

    /* Format: "Thu, 01 Jan 2026 12:00:00 GMT" */
    /* Skip weekday abbreviation + ", " */
    while (*p && *p != ',') p++;
    if (*p == ',') p++;          /* skip comma */
    while (*p == ' ') p++;       /* skip space */

    /* Day (1-2 digits + space) */
    int dd = 0;
    while (*p >= '0' && *p <= '9') { dd = dd*10 + (*p-'0'); p++; }
    while (*p == ' ') p++;

    /* Month abbreviation */
    static const char mon3[12][4]={"Jan","Feb","Mar","Apr","May","Jun",
                                   "Jul","Aug","Sep","Oct","Nov","Dec"};
    int mo = 1;
    for (int i = 0; i < 12; i++) {
        if (p[0]==mon3[i][0] && p[1]==mon3[i][1] && p[2]==mon3[i][2])
            { mo = i+1; break; }
    }
    p += 3; while (*p == ' ') p++;

    /* Year */
    int yyyy = 0;
    while (*p >= '0' && *p <= '9') { yyyy = yyyy*10 + (*p-'0'); p++; }
    while (*p == ' ') p++;

    /* HH:MM */
    int hh = 0, mm = 0;
    hh = (*p-'0')*10 + (*(p+1)-'0'); p += 3; /* HH + ':' */
    mm = (*p-'0')*10 + (*(p+1)-'0');

    /* Apply UTC offset for selected timezone */
    int utc_off = g_tzp[s->tz_idx].utc_h;
    hh += utc_off;
    if (hh >= 24) { hh -= 24; dd++; } /* simple day rollover */
    if (hh <  0)  { hh += 24; dd--; if(dd<1){mo--;if(mo<1){mo=12;yyyy--;}dd=28;} }

    /* Validate parsed values */
    if (yyyy < 2020 || yyyy > 2099 || mo < 1 || mo > 12 || dd < 1 || dd > 31
        || hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        wz_scopy(s->sync_msg, "Parse error.", 48);
        s->sync_color = C_ERR; return;
    }

    s->hour = hh; s->minute = mm;
    s->day = dd;  s->month = mo; s->year = yyyy;

    /* Build "Synced: HH:MM DD.MM.YYYY" */
    char msg[48]; int mi=0;
    const char *ok="Synced: ";
    for(int k=0;ok[k];k++) msg[mi++]=ok[k];
    msg[mi++]='0'+hh/10; msg[mi++]='0'+hh%10; msg[mi++]=':';
    msg[mi++]='0'+mm/10; msg[mi++]='0'+mm%10; msg[mi++]=' ';
    msg[mi++]='0'+dd/10; msg[mi++]='0'+dd%10; msg[mi++]='.';
    msg[mi++]='0'+mo/10; msg[mi++]='0'+mo%10; msg[mi++]='.';
    int y=yyyy;
    char yb[8]; int yi=0; while(y){yb[yi++]='0'+y%10;y/=10;}
    while(yi>0) msg[mi++]=yb[--yi];
    msg[mi]=0;
    wz_scopy(s->sync_msg, msg, 48);
    s->sync_color = C_OK;
}

/* ── Network time toggle ── */
static void dt_draw_net_toggle(dt_state_t *s)
{
    int row_h = 58;   /* taller row to fit label + status msg */
    gfx_fill_rect(s->rp_x, s->net_y, s->rp_w, row_h, C_PANEL);

    /* Label */
    font_atlas_draw_str(s->rp_x, s->net_y + 6, "Network Time", C_T1, C_PANEL, 13);

    /* Sync status message (below label) */
    if (s->sync_msg[0]) {
        font_atlas_draw_str(s->rp_x, s->net_y + 6 + wz_glyphh(13) + 3,
                            s->sync_msg, s->sync_color, C_PANEL, 11);
    }

    /* Toggle pill — vertically centered in row */
    int pw=52, ph=26;
    int px = s->rp_x + s->rp_w - pw;
    int py = s->net_y + (row_h - ph) / 2;
    uint32_t pill = s->net_time ? C_ACCENT : 0xCBD5E1;
    gfx_fill_rect_rounded(px, py, pw, ph, ph/2, pill);
    int kx = s->net_time ? px+pw-ph+2 : px+2;
    gfx_fill_rect_rounded(kx, py+2, ph-4, ph-4, (ph-4)/2, C_PANEL);
    int tlx = s->net_time ? px+4 : px+ph+2;
    int tly = py + (ph - wz_glyphh(11)) / 2;
    font_atlas_draw_str(tlx, tly, s->net_time ? "ON" : "OFF", C_PANEL, pill, 11);
}

/* ── 24h / AM-PM radio row ── */
static void dt_draw_radio_row(dt_state_t *s)
{
    gfx_fill_rect(s->rp_x, s->radio_y, s->rp_w, 36, C_PANEL);
    int ow = (s->rp_w - 8) / 2, gap = 8;
    for (int i = 0; i < 2; i++) {
        int ox  = s->rp_x + i*(ow+gap);
        int sel = (i == 0) ? s->use_24h : !s->use_24h;
        uint32_t bg  = sel ? C_CARD_SEL_BG  : C_INPUT_BG;
        uint32_t bdr = sel ? C_CARD_SEL_BDR : C_BORDER;
        gfx_fill_rect_rounded(ox, s->radio_y, ow, 32, R_INP, bg);
        gfx_draw_rect_rounded(ox, s->radio_y, ow, 32, R_INP, bdr);
        gfx_draw_rect_rounded(ox+8, s->radio_y+10, 12, 12, 6, bdr);
        if (sel)
            gfx_fill_rect_rounded(ox+11, s->radio_y+13, 6, 6, 3, C_ACCENT);
        font_atlas_draw_str(ox+24, s->radio_y + (32-wz_glyphh(13))/2,
                            i==0 ? "24-hour" : "AM/PM", C_T1, bg, 13);
    }
}

/* ── Full panel redraw ── */
static void dt_draw_all(dt_state_t *s, int focus)
{
    gfx_fill_rect(g_cont_x, g_cont_y, g_cont_w, g_cont_h, C_PANEL);
    draw_page_header(loc(S_WZ_DT_TITLE), loc(S_WZ_DT_SUB));

    dt_draw_tz_search(s);
    dt_draw_map(s);
    dt_draw_tz_row(s);

    dt_draw_net_toggle(s);
    gfx_fill_rect(s->rp_x, s->sep_y, s->rp_w, 1, C_BORDER);

    gfx_fill_rect(s->rp_x, s->tlbl_y, s->rp_w, 16, C_PANEL);
    font_atlas_draw_str(s->rp_x, s->tlbl_y, "Time", C_T2, C_PANEL, 13);

    gfx_fill_rect(s->rp_x, s->tarr_up_y, s->rp_w, 28, C_PANEL);
    dt_draw_arr(s->thx + s->thw/2, s->tarr_up_y+4, 1, focus==0);
    dt_draw_arr(s->tmx + s->tmw/2, s->tarr_up_y+4, 1, focus==1);

    gfx_fill_rect(s->rp_x, s->time_y-2, s->rp_w, 54, C_PANEL);
    char hbuf[4], mbuf[4];
    int disp_h = s->hour;
    if (!s->use_24h) { disp_h = s->hour % 12; if (!disp_h) disp_h = 12; }
    wz_itoa2(disp_h,   hbuf);
    wz_itoa2(s->minute, mbuf);
    dt_draw_large_box(s->thx, s->time_y, s->thw, hbuf, focus==0);
    wz_textc(s->thx + s->thw + s->tcolon/2,
             s->time_y + (48 - wz_glyphh(20))/2,
             ":", C_T2, C_PANEL, 20);
    dt_draw_large_box(s->tmx, s->time_y, s->tmw, mbuf, focus==1);
    if (!s->use_24h) {
        const char *ap = (s->hour >= 12) ? "PM" : "AM";
        int apy = s->time_y + (48 - wz_glyphh(13))/2;
        gfx_fill_rect(s->tmx + s->tmw + 2, apy-2, 34, wz_glyphh(13)+4, C_PANEL);
        font_atlas_draw_str(s->tmx + s->tmw + 4, apy, ap, C_ACCENT, C_PANEL, 13);
    }

    gfx_fill_rect(s->rp_x, s->tarr_dn_y, s->rp_w, 28, C_PANEL);
    dt_draw_arr(s->thx + s->thw/2, s->tarr_dn_y+4, 0, focus==0);
    dt_draw_arr(s->tmx + s->tmw/2, s->tarr_dn_y+4, 0, focus==1);

    dt_draw_radio_row(s);

    gfx_fill_rect(s->rp_x, s->dlbl_y, s->rp_w, 16, C_PANEL);
    font_atlas_draw_str(s->rp_x, s->dlbl_y, "Date", C_T2, C_PANEL, 13);

    gfx_fill_rect(s->rp_x, s->darr_up_y, s->rp_w, 28, C_PANEL);
    dt_draw_arr(s->ddx  + s->ddw/2,    s->darr_up_y+4, 1, focus==2);
    dt_draw_arr(s->dmonx+ s->dmonw/2,  s->darr_up_y+4, 1, focus==3);
    dt_draw_arr(s->dyx  + s->dyw/2,    s->darr_up_y+4, 1, focus==4);

    gfx_fill_rect(s->rp_x, s->date_y-2, s->rp_w, 64, C_PANEL);
    char dbuf[4], ybuf[8];
    wz_itoa2(s->day,  dbuf);
    wz_itoa(s->year,  ybuf);
    dt_draw_spin_box(s->ddx,   s->date_y, s->ddw,   44, dbuf,                "Day",   focus==2);
    dt_draw_spin_box(s->dmonx, s->date_y, s->dmonw, 44, g_mnth_s[s->month-1],"Month", focus==3);
    dt_draw_spin_box(s->dyx,   s->date_y, s->dyw,   44, ybuf,                "Year",  focus==4);

    gfx_fill_rect(s->rp_x, s->darr_dn_y, s->rp_w, 28, C_PANEL);
    dt_draw_arr(s->ddx  + s->ddw/2,    s->darr_dn_y+4, 0, focus==2);
    dt_draw_arr(s->dmonx+ s->dmonw/2,  s->darr_dn_y+4, 0, focus==3);
    dt_draw_arr(s->dyx  + s->dyw/2,    s->darr_dn_y+4, 0, focus==4);

    btn_draw(s->bnext, s->hn);
    btn_draw(s->bback, s->hb);
}

/* ── TZ search: prefix match ── */
static void dt_tz_find(dt_state_t *s)
{
    if (s->tz_search_len == 0) return;
    for (int i = 0; i < DT_TZ_COUNT; i++) {
        const char *fields[2] = { g_tzp[i].city, g_tzp[i].region };
        int found = 0;
        for (int fi = 0; fi < 2 && !found; fi++) {
            const char *hay = fields[fi];
            int ok = 1;
            for (int k = 0; k < s->tz_search_len; k++) {
                char a = hay[k], b = s->tz_search[k];
                if (!a) { ok = 0; break; }
                if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                if (a != b) { ok = 0; break; }
            }
            if (ok) found = 1;
        }
        if (found) { s->tz_idx = i; return; }
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 4 — Date & Time
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_datetime(void)
{
    btn_t bnext = {{BTN_NEXT_X, BTN_NEXT_Y, BTN_NEXT_W, BTN_H}, "Continue >", 1};
    btn_t bback = {{BTN_BACK_X, BTN_BACK_Y, BTN_BACK_W, BTN_H}, "< Back",     0};
    bnext.label = loc(S_CONTINUE);
    bback.label = loc(S_BACK);

    dt_state_t s;
    for (int i = 0; i < (int)sizeof(s); i++) ((uint8_t*)&s)[i] = 0;

    s.hour     = g_wz_config.hour;
    s.minute   = g_wz_config.minute;
    s.day      = g_wz_config.day;
    s.month    = g_wz_config.month;
    s.year     = g_wz_config.year;
    s.use_24h  = 1;
    s.net_time = 0;
    s.tz_idx   = 6;   /* default: London UTC+0 */
    s.last_blink2 = -1;
    s.hn = 0; s.hb = 0;
    s.bnext = &bnext; s.bback = &bback;

    s.body_y     = g_cont_y + 106;
    s.lp_x       = g_cont_x + PAD;
    s.lp_w       = (USE_W * 56) / 100;
    s.srch_bar_y = s.body_y;
    s.srch_bar_h = 40;
    s.map_h      = 190;
    s.map_y      = s.body_y + s.srch_bar_h + 8;
    s.rp_x       = s.lp_x + s.lp_w + 20;
    s.rp_w       = (g_cont_x + PAD + USE_W) - s.rp_x;

    s.net_y      = s.body_y;
    s.sep_y      = s.net_y + 58;   /* 58px = label + sync msg + pill */
    s.tlbl_y     = s.sep_y + 10;
    s.tarr_up_y  = s.tlbl_y + 20;
    s.time_y     = s.tarr_up_y + 26;
    s.tarr_dn_y  = s.time_y + 52;
    s.radio_y    = s.tarr_dn_y + 30;
    s.dlbl_y     = s.radio_y + 42;
    s.darr_up_y  = s.dlbl_y + 20;
    s.date_y     = s.darr_up_y + 26;
    s.darr_dn_y  = s.date_y + 62;

    s.thw = 64; s.tmw = 64; s.tcolon = 26;
    s.thx = s.rp_x + (s.rp_w - s.thw - s.tcolon - s.tmw) / 2;
    s.tmx = s.thx + s.thw + s.tcolon;

    s.ddw  = 50; s.dmonw = 80; s.dyw = 68; s.dgap = 10;
    s.ddx  = s.rp_x + (s.rp_w - s.ddw - s.dmonw - s.dyw - s.dgap*2) / 2;
    s.dmonx= s.ddx + s.ddw  + s.dgap;
    s.dyx  = s.dmonx + s.dmonw + s.dgap;

    while (kbd_poll() != -1) {}
    int prev_btn = (int)(mouse_get_buttons() & 1);
    int focus    = 0;

    dt_draw_all(&s, focus);

    for (;;) {
        int mx = mouse_get_x(), my = mouse_get_y();
        int cur_btn  = (int)(mouse_get_buttons() & 1);
        int clicked  = cur_btn && !prev_btn;
        prev_btn     = cur_btn;
        mx = mouse_get_x(); my = mouse_get_y();

        if (clicked && btn_hov(&bnext, mx, my)) {
            taskbar_close_popup();
            g_wz_config.year=s.year; g_wz_config.month=s.month;
            g_wz_config.day=s.day;  g_wz_config.hour=s.hour;
            g_wz_config.minute=s.minute;
            taskbar_set_time(s.hour, s.minute, s.day, s.month, s.year);
            return 1;
        }
        if (clicked && btn_hov(&bback, mx, my)) { taskbar_close_popup(); return 0; }
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());

        {
            int nhn = btn_hov(&bnext, mx, my);
            int nhb = btn_hov(&bback, mx, my);
            if (nhn != s.hn || nhb != s.hb) {
                s.hn = nhn; s.hb = nhb;
                btn_draw(&bnext, s.hn); btn_draw(&bback, s.hb);
            }
        }

        {
            int over_s = (mx >= s.lp_x && mx < s.lp_x + s.lp_w &&
                          my >= s.srch_bar_y && my < s.srch_bar_y + s.srch_bar_h);
            gfx_cursor_set_shape(over_s ? GFX_CURSOR_TEXT : GFX_CURSOR_ARROW);
        }

        {
            int bp = wz_blink_on();
            if (bp != s.last_blink2 && s.tz_search_focused) {
                s.last_blink2 = bp;
                dt_draw_tz_search(&s);
            }
        }

        if (clicked) {
            int over_srch = (mx >= s.lp_x && mx < s.lp_x + s.lp_w &&
                             my >= s.srch_bar_y && my < s.srch_bar_y + s.srch_bar_h);
            if (over_srch) {
                s.tz_search_focused = 1; dt_draw_tz_search(&s); goto dt_next;
            } else if (s.tz_search_focused) {
                s.tz_search_focused = 0; dt_draw_tz_search(&s);
            }

            { int pw=52, ph=26;
              int px_ = s.rp_x + s.rp_w - pw;
              int py_ = s.net_y + (58 - ph) / 2;
              if (mx>=px_&&mx<px_+pw&&my>=py_&&my<py_+ph) {
                  s.net_time = !s.net_time;
                  if (s.net_time) {
                      /* Show "Syncing…" immediately, then fetch */
                      wz_scopy(s.sync_msg, "Syncing...", 48);
                      s.sync_color = C_T2;
                      dt_draw_net_toggle(&s);
                      dt_net_sync(&s);
                  } else {
                      s.sync_msg[0] = 0;
                  }
                  dt_draw_all(&s, focus); goto dt_next;
              } }

            { int tz_ry = s.map_y + s.map_h + 10;
              if (mx>=s.lp_x&&mx<s.lp_x+s.lp_w&&my>=tz_ry&&my<tz_ry+38) {
                  int old_utc=g_tzp[s.tz_idx].utc_h;
                  s.tz_idx=(s.tz_idx+1)%DT_TZ_COUNT;
                  s.hour=((s.hour+(g_tzp[s.tz_idx].utc_h-old_utc))+24)%24;
                  dt_draw_all(&s,focus); goto dt_next;
              } }

            if (mx>=s.lp_x&&mx<s.lp_x+s.lp_w&&my>=s.map_y&&my<s.map_y+s.map_h) {
                int rel=mx-s.lp_x, ch=rel*26/s.lp_w-12;
                int best=s.tz_idx, bd=99;
                for(int i=0;i<DT_TZ_COUNT;i++){int d=g_tzp[i].utc_h-ch;if(d<0)d=-d;if(d<bd){bd=d;best=i;}}
                int old_utc=g_tzp[s.tz_idx].utc_h;
                s.hour=((s.hour+(g_tzp[best].utc_h-old_utc))+24)%24;
                s.tz_idx=best; dt_draw_all(&s,focus); goto dt_next;
            }

            { int ow=(s.rp_w-8)/2, gap=8;
              for(int i=0;i<2;i++){
                  int ox=s.rp_x+i*(ow+gap);
                  if(mx>=ox&&mx<ox+ow&&my>=s.radio_y&&my<s.radio_y+32){
                      s.use_24h=(i==0); dt_draw_all(&s,focus); goto dt_next;
                  }
              } }

            if(mx>=s.thx&&mx<s.thx+s.thw){
                if(my>=s.tarr_up_y&&my<s.tarr_up_y+26){s.hour=(s.hour+1)%24;focus=0;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.tarr_dn_y&&my<s.tarr_dn_y+26){s.hour=(s.hour+23)%24;focus=0;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.time_y&&my<s.time_y+48&&focus!=0){focus=0;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
            }
            if(mx>=s.tmx&&mx<s.tmx+s.tmw){
                if(my>=s.tarr_up_y&&my<s.tarr_up_y+26){s.minute=(s.minute+1)%60;focus=1;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.tarr_dn_y&&my<s.tarr_dn_y+26){s.minute=(s.minute+59)%60;focus=1;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.time_y&&my<s.time_y+48&&focus!=1){focus=1;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
            }
            if(mx>=s.ddx&&mx<s.ddx+s.ddw){
                if(my>=s.darr_up_y&&my<s.darr_up_y+26){if(s.day<31)s.day++;else s.day=1;focus=2;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.darr_dn_y&&my<s.darr_dn_y+26){if(s.day>1)s.day--;else s.day=31;focus=2;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.date_y&&my<s.date_y+44&&focus!=2){focus=2;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
            }
            if(mx>=s.dmonx&&mx<s.dmonx+s.dmonw){
                if(my>=s.darr_up_y&&my<s.darr_up_y+26){if(s.month<12)s.month++;else s.month=1;focus=3;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.darr_dn_y&&my<s.darr_dn_y+26){if(s.month>1)s.month--;else s.month=12;focus=3;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.date_y&&my<s.date_y+44&&focus!=3){focus=3;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
            }
            if(mx>=s.dyx&&mx<s.dyx+s.dyw){
                if(my>=s.darr_up_y&&my<s.darr_up_y+26){if(s.year<2099)s.year++;focus=4;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.darr_dn_y&&my<s.darr_dn_y+26){if(s.year>2020)s.year--;focus=4;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
                if(my>=s.date_y&&my<s.date_y+44&&focus!=4){focus=4;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);goto dt_next;}
            }
        }

        {
            int c = kbd_poll();
            if (c != -1) {
                taskbar_handle_key(c);
                if (s.tz_search_focused && c != '\r' && c != '\n') {
                    if(c==0x4B){if(s.tz_search_cur>0){s.tz_search_cur--;dt_draw_tz_search(&s);}}
                    else if(c==0x4D){if(s.tz_search_cur<s.tz_search_len){s.tz_search_cur++;dt_draw_tz_search(&s);}}
                    else if((c==8||c==127)&&s.tz_search_cur>0){
                        for(int i=s.tz_search_cur-1;i<s.tz_search_len-1;i++) s.tz_search[i]=s.tz_search[i+1];
                        s.tz_search_len--; s.tz_search[s.tz_search_len]=0; s.tz_search_cur--;
                        { int old_utc=g_tzp[s.tz_idx].utc_h; dt_tz_find(&s);
                          s.hour=((s.hour+(g_tzp[s.tz_idx].utc_h-old_utc))+24)%24; }
                        dt_draw_all(&s,focus);
                    } else if(c>=32&&c<127&&s.tz_search_len<31){
                        for(int i=s.tz_search_len;i>s.tz_search_cur;i--) s.tz_search[i]=s.tz_search[i-1];
                        s.tz_search[s.tz_search_cur++]=(char)c;
                        s.tz_search_len++; s.tz_search[s.tz_search_len]=0;
                        { int old_utc=g_tzp[s.tz_idx].utc_h; dt_tz_find(&s);
                          s.hour=((s.hour+(g_tzp[s.tz_idx].utc_h-old_utc))+24)%24; }
                        dt_draw_all(&s,focus);
                    }
                    goto dt_next;
                }
                if(c=='\t'){focus=(focus+1)%5;s.dt_type_buf=0;s.dt_type_cnt=0;dt_draw_all(&s,focus);}
                else if(c=='\r'||c=='\n'){
                    taskbar_close_popup();
                    g_wz_config.year=s.year; g_wz_config.month=s.month;
                    g_wz_config.day=s.day;  g_wz_config.hour=s.hour;
                    g_wz_config.minute=s.minute;
                    taskbar_set_time(s.hour, s.minute, s.day, s.month, s.year);
                    return 1;
                } else if(c>='0'&&c<='9'){
                    int digit=c-'0', maxd=(focus==4)?4:2;
                    if(s.dt_type_cnt==0) s.dt_type_buf=0;
                    s.dt_type_buf=s.dt_type_buf*10+digit; s.dt_type_cnt++;
                    if(focus==0){s.hour=s.dt_type_buf;if(s.hour>23)s.hour=23;}
                    else if(focus==1){s.minute=s.dt_type_buf;if(s.minute>59)s.minute=59;}
                    else if(focus==2){s.day=s.dt_type_buf;if(s.day<1)s.day=1;if(s.day>31)s.day=31;}
                    else if(focus==3){s.month=s.dt_type_buf;if(s.month<1)s.month=1;if(s.month>12)s.month=12;}
                    else if(focus==4){s.year=s.dt_type_buf;if(s.year<1)s.year=1;if(s.year>9999)s.year=9999;}
                    if(s.dt_type_cnt>=maxd&&focus<4){focus++;s.dt_type_buf=0;s.dt_type_cnt=0;}
                    else if(s.dt_type_cnt>=maxd){s.dt_type_buf=0;s.dt_type_cnt=0;}
                    dt_draw_all(&s,focus);
                } else if(c=='+'||c==0x48){
                    s.dt_type_buf=0;s.dt_type_cnt=0;
                    if(focus==0)s.hour=(s.hour+1)%24;
                    else if(focus==1)s.minute=(s.minute+1)%60;
                    else if(focus==2){if(s.day<31)s.day++;else s.day=1;}
                    else if(focus==3){if(s.month<12)s.month++;else s.month=1;}
                    else if(focus==4&&s.year<2099)s.year++;
                    dt_draw_all(&s,focus);
                } else if(c=='-'||c==0x50){
                    s.dt_type_buf=0;s.dt_type_cnt=0;
                    if(focus==0)s.hour=(s.hour+23)%24;
                    else if(focus==1)s.minute=(s.minute+59)%60;
                    else if(focus==2){if(s.day>1)s.day--;else s.day=31;}
                    else if(focus==3){if(s.month>1)s.month--;else s.month=12;}
                    else if(focus==4&&s.year>2020)s.year--;
                    dt_draw_all(&s,focus);
                }
            }
        }

        taskbar_tick();
        wz_pause();
        dt_next:;
    }
}
