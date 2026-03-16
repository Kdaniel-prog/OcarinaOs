/*
 * kbd_layout.c — OcarinaOs keyboard layouts
 *
 * Data derived from Linux kernel keymaps (drivers/input/keyboard) and
 * xkeyboard-config. Scancode Set 1 (PS/2 XT).
 *
 * Index = PS/2 scancode (set 1, make code, 0x01–0x7F)
 * 0x00 in a table entry = no mapping / non-printable
 */

#include "kbd_layout.h"
#include "display/fb.h"
#include <stdint.h>

/* ══════════════════════════════════════════════════════════════════════════ *
 * US QWERTY  (standard US 101/104 key)                                     *
 * ══════════════════════════════════════════════════════════════════════════ */
const kbd_layout_t kbd_layout_us = {
    .name = "US QWERTY",
    .id   = "us",
    .normal = {
/* 00 */  0,
/* 01 */  0,       /* Esc        */
/* 02 */ '1','2','3','4','5','6','7','8','9','0',
/* 0C */ '-','=',
/* 0E */  0,       /* Backspace  */
/* 0F */ '\t',
/* 10 */ 'q','w','e','r','t','y','u','i','o','p',
/* 1A */ '[',']',
/* 1C */ '\n',
/* 1D */  0,       /* LCtrl      */
/* 1E */ 'a','s','d','f','g','h','j','k','l',
/* 27 */ ';','\'',
/* 29 */ '`',
/* 2A */  0,       /* LShift     */
/* 2B */ '\\',
/* 2C */ 'z','x','c','v','b','n','m',
/* 33 */ ',','.','/',
/* 36 */  0,       /* RShift     */
/* 37 */ '*',
/* 38 */  0,       /* LAlt       */
/* 39 */ ' ',
    },
    .shifted = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '!','@','#','$','%','^','&','*','(',')',
/* 0C */ '_','+',
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'Q','W','E','R','T','Y','U','I','O','P',
/* 1A */ '{','}',
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'A','S','D','F','G','H','J','K','L',
/* 27 */ ':','"',
/* 29 */ '~',
/* 2A */  0,
/* 2B */ '|',
/* 2C */ 'Z','X','C','V','B','N','M',
/* 33 */ '<','>','?',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
    },
    .altgr = { 0 }   /* US has no AltGr mappings */
};

/* ══════════════════════════════════════════════════════════════════════════ *
 * Hungarian 101  (HU ISO standard as used on Windows/Linux HU keyboards)   *
 *                                                                           *
 * Key differences from US:                                                  *
 *  - Y and Z are swapped (QWERTZ)                                          *
 *  - Number row: 0 1 2 3 4 5 6 7 8 9 Ö Ü Ó                               *
 *  - Dedicated keys for: Á É Í Ó Ö Ő Ú Ü Ű                              *
 *  - AltGr combinations for: @ # { [ ] } \ | <                            *
 * ══════════════════════════════════════════════════════════════════════════ */
const kbd_layout_t kbd_layout_hu = {
    .name = "HU 101",
    .id   = "hu",
    .normal = {
/* 00 */  0,
/* 01 */  0,        /* Esc        */
/* 02 */ '1','2','3','4','5','6','7','8','9','0',
/* 0C */ '\xf6',    /* ö          */
          '\xfc',   /* ü          */
/* 0E */  0,        /* Backspace  */
/* 0F */ '\t',
/* 10 */ 'q','w','e','r','t','z','u','i','o','p',   /* z<->y */
/* 1A */ '\xf5',    /* ő          */
          '\xfa',   /* ú          */
/* 1C */ '\n',
/* 1D */  0,        /* LCtrl      */
/* 1E */ 'a','s','d','f','g','h','j','k','l',
/* 27 */ '\xe9',    /* é          */
          '\xe1',   /* á          */
/* 29 */ '0',       /* row-left of 1 = 0 on HU */
/* 2A */  0,        /* LShift     */
/* 2B */ '\xfb',    /* ű          */
/* 2C */ 'y','x','c','v','b','n','m',               /* y<->z */
/* 33 */ ',','.','-',
/* 36 */  0,        /* RShift     */
/* 37 */ '*',
/* 38 */  0,        /* LAlt       */
/* 39 */ ' ',
/* 3A-55: F-keys & numpad — 0 */
          0,0,0,0,0,0,0,0,0,0,0,0,
          0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
/* 56 */ '\xed',    /* í  (the key between LShift and Z on 101-key HU) */
/* 57 */  0,0       /* F11,F12    */
    },
    .shifted = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '\'','"','+','!','%','/','=','(',')',
          '\xd3',   /* Ó — shifted 0 */
/* 0C */ '\xd6',    /* Ö          */
          '\xdc',   /* Ü          */
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'Q','W','E','R','T','Z','U','I','O','P',
/* 1A */ '\xd5',    /* Ő          */
          '\xda',   /* Ú          */
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'A','S','D','F','G','H','J','K','L',
/* 27 */ '\xc9',    /* É          */
          '\xc1',   /* Á          */
/* 29 */  0,
/* 2A */  0,
/* 2B */ '\xdb',    /* Ű          */
/* 2C */ 'Y','X','C','V','B','N','M',
/* 33 */ '?',':','_',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
          0,0,0,0,0,0,0,0,0,0,0,0,
          0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
/* 56 */ '\xcd',    /* Í          */
/* 57 */  0,0
    },
    .altgr = {
/* 00 */  0,
/* 01 */  0,
/* 02 */  0,        /* 1          */
/* 03 */ '~',       /* AltGr+2    */
/* 04 */  0,        /* 3 — caret ^ in some variants, skip */
/* 05 */ '{',       /* AltGr+4    */
/* 06 */ '[',       /* AltGr+5    */
/* 07 */ ']',       /* AltGr+6    */
/* 08 */ '}',       /* AltGr+7    */
/* 09 */  0,        /* 8          */
/* 0A */  0,        /* 9          */
/* 0B */  0,        /* 0          */
/* 0C */  0,
/* 0D */  0,
/* 0E */  0,
/* 0F */  0,
/* 10 */ '\\',      /* AltGr+Q    */
/* 11 */  0,
/* 12 */ '\xa4',    /* AltGr+E = € (Euro, common HU remapping) */
/* 13 */  0,0,0,0,0,0,0,
/* 1A */  0,
/* 1B */ '\xa4',    /* AltGr+] = ¤ (currency sign)             */
/* 1C */  0,
/* 1D */  0,
/* 1E */  0,
/* 1F */ '|',       /* AltGr+S    */
/* 20 */  0,0,0,0,0,0,0,0,0,
/* 29 */  0,
/* 2A */  0,
/* 2B */  0,
/* 2C */  0,
/* 2D */  0,
/* 2E */  0,
/* 2F */  0,
/* 30 */  0,
/* 31 */  0,
/* 32 */ '@',       /* AltGr+M (some HU variants put @ here)   */
/* 33 */  0,
/* 34 */ '>',       /* AltGr+. = > */
/* 35 */  0,
    }
};

/* ══════════════════════════════════════════════════════════════════════════ *
 * German QWERTZ  (DE standard, ISO 9995)                                   *
 *                                                                           *
 * Notable: Y<->Z swap, ä ö ü keys, ß, AltGr for @ € { } [ ] \ |         *
 * ══════════════════════════════════════════════════════════════════════════ */
const kbd_layout_t kbd_layout_de = {
    .name = "DE QWERTZ",
    .id   = "de",
    .normal = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '1','2','3','4','5','6','7','8','9','0',
/* 0C */ '\xdf',    /* ß          */
          '\'',
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'q','w','e','r','t','z','u','i','o','p',
/* 1A */ '\xfc',    /* ü          */
          '+',
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'a','s','d','f','g','h','j','k','l',
/* 27 */ '\xf6',    /* ö          */
          '\xe4',   /* ä          */
/* 29 */ '^',
/* 2A */  0,
/* 2B */ '#',
/* 2C */ 'y','x','c','v','b','n','m',
/* 33 */ ',','.','-',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
    },
    .shifted = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '!','"','\xa7','$','%','&','/','(',')','=',
/* 0C */ '?','`',
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'Q','W','E','R','T','Z','U','I','O','P',
/* 1A */ '\xdc',    /* Ü          */
          '*',
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'A','S','D','F','G','H','J','K','L',
/* 27 */ '\xd6',    /* Ö          */
          '\xc4',   /* Ä          */
/* 29 */ '\xb0',    /* °          */
/* 2A */  0,
/* 2B */ '\'',
/* 2C */ 'Y','X','C','V','B','N','M',
/* 33 */ ';',':','_',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
    },
    .altgr = {
/* 00 */  0,
/* 01 */  0,
/* 02 */  0,
/* 03 */ '@',       /* AltGr+2    */
/* 04 */  0,
/* 05 */  0,
/* 06 */  0,
/* 07 */  0,
/* 08 */ '{',       /* AltGr+7    */
/* 09 */ '[',       /* AltGr+8    */
/* 0A */ ']',       /* AltGr+9    */
/* 0B */ '}',       /* AltGr+0    */
/* 0C */ '\\',      /* AltGr+ß    */
/* 0D */  0,
/* 0E */  0,0,0,
/* 11 */  0,
/* 12 */ '\xa4',    /* AltGr+E = € */
/* 13 */  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
/* 28 */  0,
/* 29 */  0,
/* 2A */  0,
/* 2B */  0,
/* 2C */  0,
/* 2D */  0,
/* 2E */  0,
/* 2F */  0,
/* 30 */  0,
/* 31 */  0,
/* 32 */ '~',       /* AltGr+M (some DE variants)  */
/* 33 */  0,
/* 34 */  0,
/* 35 */  0,
    }
};

/* ══════════════════════════════════════════════════════════════════════════ *
 * French AZERTY  (FR standard)                                              *
 *                                                                           *
 * Notable: AZERTY layout, accented chars on number row (unshifted),        *
 * digits only with Shift, AltGr for ~ { } [ ] \ @ # etc.                  *
 * ══════════════════════════════════════════════════════════════════════════ */
const kbd_layout_t kbd_layout_fr = {
    .name = "FR AZERTY",
    .id   = "fr",
    .normal = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '&','\xe9','\"','\'','(','-','\xe8','_','\xe7','\xe0',
/* 0C */ ')',  '=',
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'a','z','e','r','t','y','u','i','o','p',
/* 1A */ '^','$',
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'q','s','d','f','g','h','j','k','l','m',
/* 27 */ '\xf9','*',
/* 29 */ '\xb2',    /* ² (superscript 2) */
/* 2A */  0,
/* 2B */ '<',
/* 2C */ 'w','x','c','v','b','n',',',
/* 33 */ ';',':','!',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
    },
    .shifted = {
/* 00 */  0,
/* 01 */  0,
/* 02 */ '1','2','3','4','5','6','7','8','9','0',
/* 0C */ '\xb0','+',
/* 0E */  0,
/* 0F */ '\t',
/* 10 */ 'A','Z','E','R','T','Y','U','I','O','P',
/* 1A */ '\xa8','\xa3',
/* 1C */ '\n',
/* 1D */  0,
/* 1E */ 'Q','S','D','F','G','H','J','K','L','M',
/* 27 */ '\xd9','%',
/* 29 */  0,
/* 2A */  0,
/* 2B */ '>',
/* 2C */ 'W','X','C','V','B','N','?',
/* 33 */ '.','/','\xa7',
/* 36 */  0,
/* 37 */ '*',
/* 38 */  0,
/* 39 */ ' ',
    },
    .altgr = {
/* 00 */  0,
/* 01 */  0,
/* 02 */  0,
/* 03 */ '~',       /* AltGr+2    */
/* 04 */ '#',       /* AltGr+3    */
/* 05 */ '{',       /* AltGr+4    */
/* 06 */ '[',       /* AltGr+5    */
/* 07 */ '|',       /* AltGr+6    */
/* 08 */ '`',       /* AltGr+7    */
/* 09 */ '\\',      /* AltGr+8    */
/* 0A */ '^',       /* AltGr+9    */
/* 0B */ '@',       /* AltGr+0    */
/* 0C */ ']',       /* AltGr+)    */
/* 0D */ '}',       /* AltGr+=    */
/* 0E */  0,0,0,0,0,0,0,0,0,0,0,0,
/* 1A */  0,
/* 1B */ '\xa4',    /* AltGr+$ = ¤ */
/* 1C */  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
/* 2E */  0,
/* 2F */  0,
/* 30 */  0,
/* 31 */  0,
/* 32 */  0,
/* 33 */  0,
/* 34 */  0,
/* 35 */  0,
    }
};

/* ══════════════════════════════════════════════════════════════════════════ *
 * Active layout + public API                                                *
 * ══════════════════════════════════════════════════════════════════════════ */

const kbd_layout_t *kbd_active_layout = &kbd_layout_us;

static const kbd_layout_t *all_layouts[] = {
    &kbd_layout_us,
    &kbd_layout_hu,
    &kbd_layout_de,
    &kbd_layout_fr,
    (void*)0
};

/* Case-insensitive strcmp (no libc) */
static int ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

int kbd_set_layout(const char *id) {
    for (int i = 0; all_layouts[i]; i++) {
        if (ci_eq(all_layouts[i]->id, id)) {
            kbd_active_layout = all_layouts[i];
            return 0;
        }
    }
    return -1;
}

char kbd_translate(uint8_t scancode, int shift, int altgr) {
    if (scancode >= KBD_SCAN_MAX) return 0;
    const kbd_layout_t *l = kbd_active_layout;
    if (altgr  && l->altgr [scancode]) return l->altgr [scancode];
    if (shift  && l->shifted[scancode]) return l->shifted[scancode];
    return l->normal[scancode];
}

void kbd_list_layouts(void) {
    fb_puts("  Available layouts:\n");
    for (int i = 0; all_layouts[i]; i++) {
        fb_puts("    ");
        fb_puts(all_layouts[i]->id);
        fb_puts("  —  ");
        fb_puts(all_layouts[i]->name);
        if (all_layouts[i] == kbd_active_layout)
            fb_puts("  [active]");
        fb_putc('\n');
    }
}