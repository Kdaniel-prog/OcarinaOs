/*
 * kernel/setup/wizard_internal.h
 *
 * Shared includes, constants, types, and prototypes for all wizard page files.
 * Include this at the top of every wz_*.c file.
 */
#pragma once

#include "setup_wizard.h"
#include "../i18n/locale.h"
#include "storage/ata.h"
#include "../../include/ocarina_cfg.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "platform/serial.h"
#include "input/kbd.h"
#include "input/kbd_layout.h"
#include "input/mouse.h"
#include "audio/sound.h"
#include "../gui/compositor.h"
#include "../gui/surface.h"
#include "assets/icons/tray_icons.h"
struct user_config; typedef struct user_config user_config_t;
#include "../gui/taskbar.h"
#include <stdint.h>
#include <stddef.h>

/* ═══════════════════════════════════════════════════════════════════════════
 * Palette
 * ═══════════════════════════════════════════════════════════════════════════ */
#define C_SB_BG         0x0F172A
#define C_SB_ACTIVE_BG  0x142340
#define C_SB_DIVIDER    0x1E293B
#define C_SB_BRAND      0xE2E8F0
#define C_SB_TAG        0x334155
#define C_SB_LBL_ACT    0xE2E8F0
#define C_SB_LBL_DONE   0x475569
#define C_SB_LBL_PEND   0x334155
#define C_SB_NUM_PEND   0x1E293B
#define C_SB_VER        0x1E293B

#define C_BG            0xF0F4F8
#define C_PANEL         0xFFFFFF
#define C_INPUT_BG      0xF8FAFC
#define C_BORDER        0xE2E8F0
#define C_BORDER_FOCUS  0x0EA5E9

#define C_ACCENT        0x0EA5E9
#define C_ACCENT2       0x6366F1
#define C_ACCENT_GLOW   0xD0EDFB

#define C_T1            0x0F172A
#define C_T2            0x475569
#define C_T3            0x94A3B8

#define C_OK            0x10B981
#define C_OK_BG         0xD1FAE5
#define C_ERR           0xF43F5E
#define C_WARN          0xF59E0B

#define C_BTN_FG        0xFFFFFF
#define C_BTN_SEC_BG    0xF8FAFC
#define C_BTN_SEC_FG    0x475569
#define C_BTN_SEC_BDR   0xE2E8F0
#define C_BTN_SEC_HOV   0xF1F5F9

#define C_TB_BG         0x0D1117
#define C_TB_ICON       0x334155
#define C_TB_ICON_HOV   0x94A3B8
#define C_TB_ICON_ON    0x38BDF8
#define C_TB_TIME       0x94A3B8
#define C_TB_DATE       0x1E293B
#define C_TB_DIV        0x1A2030

#define C_CARD_SEL_BG   0xEFF8FF
#define C_CARD_SEL_BDR  0x0EA5E9

#define C_VOL_TRACK     0xE2E8F0
#define C_VOL_FILL      0x0EA5E9
#define C_VOL_MUTE      0xF43F5E

/* ═══════════════════════════════════════════════════════════════════════════
 * Layout
 * ═══════════════════════════════════════════════════════════════════════════ */
#define SIDEBAR_W       200
#define TB_H             48
#define FOOTER_H         52
#define R_BTN             9
#define R_CARD           14
#define R_CARD_SM         9
#define R_INP             9
#define R_BADGE           5
#define BTN_H            40
#define BTN_NEXT_W      160
#define BTN_BACK_W      100
#define NUM_PAGES         7
#define SB_STEP_H        40
#define SB_STEP_FIRST_Y  82
#define PAD              36

/* These reference shared globals defined in setup_wizard.c */
#define USE_W        (g_cont_w - PAD*2)
#define BTN_NEXT_X   (g_cont_x + g_cont_w - PAD - BTN_NEXT_W)
#define BTN_NEXT_Y   (g_foot_y + (FOOTER_H - BTN_H)/2)
#define BTN_BACK_X   (g_cont_x + PAD)
#define BTN_BACK_Y   BTN_NEXT_Y

/* ═══════════════════════════════════════════════════════════════════════════
 * Types
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct { int x,y,w,h; } rect_t;
typedef struct { rect_t r; const char *label; int primary; } btn_t;
typedef struct {
    rect_t r;
    char buf[128]; int len;
    int focused, password;
    const char *placeholder;
    int cur;   /* caret position, 0..len */
} inp_t;

/* ═══════════════════════════════════════════════════════════════════════════
 * Shared globals  (defined in setup_wizard.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
extern int g_sw, g_sh;
extern int g_cont_x, g_cont_y, g_cont_w, g_cont_h, g_foot_y, g_tb_y;
extern int g_current_page;

/* ═══════════════════════════════════════════════════════════════════════════
 * Shared utility prototypes  (defined in setup_wizard.c)
 * ═══════════════════════════════════════════════════════════════════════════ */
int   wz_slen(const char *s);
void  wz_scopy(char *d, const char *s, int max);
int   wz_streq(const char *a, const char *b);
void  wz_itoa(int v, char *buf);
void  wz_itoa2(int v, char *buf);
void  wz_strcat(char *d, const char *s);

int   wz_text(int x, int y, const char *s, uint32_t fg, uint32_t bg, int sz);
void  wz_textc(int cx, int y, const char *s, uint32_t fg, uint32_t bg, int sz);
int   wz_strw(const char *s, int sz);
int   wz_glyphh(int sz);

void  wz_icon_draw(int x, int y, const uint8_t *mask, uint32_t fg, uint32_t bg);
void  wz_icon_at(int cx, int cy, const uint8_t *mask, uint32_t fg, uint32_t bg);

int   hit(const rect_t *r, int mx, int my);
void  grad_h(int x, int y, int w, int h, uint32_t c0, uint32_t c1);

void  btn_draw(const btn_t *b, int hov);
int   btn_hov(const btn_t *b, int mx, int my);

void  inp_draw(const inp_t *f);
void  inp_feed(inp_t *f, int c);

void  draw_vol_bar(int x, int y, int w, int vol, int muted);
void  draw_page_header(const char *title, const char *sub);
void  wz_pause(void);
int   wz_blink_on(void);

/* ═══════════════════════════════════════════════════════════════════════════
 * Page function prototypes
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_welcome(void);
int page_language(void);
int page_account(void);
int page_keyboard(void);
int page_datetime(void);
int page_partition(void);
int page_done(void);
