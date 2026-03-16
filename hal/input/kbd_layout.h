/*
 * kbd_layout.h — OcarinaOs keyboard layout system
 *
 * Scancode Set 1 → character translation tables.
 * Supports: normal, shifted, altgr layers.
 * Available layouts: US QWERTY, HU 101, DE QWERTZ, FR AZERTY
 */
#pragma once
#include <stdint.h>

#define KBD_SCAN_MAX  0x80   /* scancode set 1 max */

typedef struct {
    const char  *name;                   /* display name, e.g. "HU 101"    */
    const char  *id;                     /* short id,  e.g. "hu"           */
    const char   normal [KBD_SCAN_MAX];  /* no modifier                    */
    const char   shifted[KBD_SCAN_MAX];  /* Shift held                     */
    const char   altgr  [KBD_SCAN_MAX];  /* AltGr (RightAlt) held          */
} kbd_layout_t;

/* Built-in layouts */
extern const kbd_layout_t kbd_layout_us;
extern const kbd_layout_t kbd_layout_hu;
extern const kbd_layout_t kbd_layout_de;
extern const kbd_layout_t kbd_layout_fr;

/* Active layout pointer — defaults to &kbd_layout_us */
extern const kbd_layout_t *kbd_active_layout;

/* Switch layout by short id ("us", "hu", "de", "fr").
 * Returns 0 on success, -1 if unknown. */
int  kbd_set_layout(const char *id);

/* Translate scancode → ASCII char using active layout.
 * Pass shift=1 / altgr=1 as needed. Returns 0 for non-printable. */
char kbd_translate(uint8_t scancode, int shift, int altgr);

/* Print available layouts to fb */
void kbd_list_layouts(void);