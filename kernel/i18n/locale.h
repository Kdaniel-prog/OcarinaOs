/*
 * kernel/i18n/locale.h — OcarinaOs UI Localization
 *
 * Provides loc(str_id_t) which returns a const char* for the current
 * display language.  The terminal and shell commands always stay in
 * English — locale only affects the setup wizard and taskbar popup text.
 *
 * Usage:
 *   locale_set_code("de");          // called after language page
 *   draw_page_header(loc(S_WZ_ACCT_TITLE), loc(S_WZ_ACCT_SUB));
 */

#pragma once

/* ── Supported OS display languages ─────────────────────────────────────── */
typedef enum {
    LANG_EN = 0, /* English       */
    LANG_HU,     /* Magyar        */
    LANG_DE,     /* Deutsch       */
    LANG_FR,     /* Francais      */
    LANG_ES,     /* Espanol       */
    LANG_IT,     /* Italiano      */
    LANG_PT,     /* Portugues     */
    LANG_PL,     /* Polski        */
    LANG_NL,     /* Nederlands    */
    LANG_SV,     /* Svenska       */
    LANG_CS,     /* Cestina       */
    LANG_RO,     /* Romana        */
    LANG_TR,     /* Turkce        */
    LANG_FI,     /* Suomi         */
    LANG_NO,     /* Norsk         */
    LANG_COUNT
} lang_id_t;

/* ── UI string identifiers ───────────────────────────────────────────────── */
typedef enum {
    /* Navigation */
    S_CONTINUE = 0,
    S_BACK,
    S_START,
    /* Welcome page */
    S_WZ_WELCOME_TITLE,
    S_WZ_WELCOME_SUB,
    /* Language page */
    S_WZ_LANG_TITLE,
    S_WZ_LANG_SUB,
    /* Account page */
    S_WZ_ACCT_TITLE,
    S_WZ_ACCT_SUB,
    S_WZ_ACCT_USER,
    S_WZ_ACCT_PASS,
    S_WZ_ACCT_OPT,
    S_WZ_ACCT_REQ,
    /* Keyboard layout page */
    S_WZ_KBD_TITLE,
    S_WZ_KBD_SUB,
    /* Date & Time page */
    S_WZ_DT_TITLE,
    S_WZ_DT_SUB,
    /* Sound page */
    S_WZ_SND_TITLE,
    S_WZ_SND_SUB,
    S_WZ_SND_SKIP,
    /* Disk page */
    S_WZ_DISK_TITLE,
    S_WZ_DISK_SUB,
    /* Done page */
    S_WZ_DONE_TITLE,
    S_WZ_DONE_SUB,
    /* Taskbar popup titles */
    S_TB_KBD_TITLE,
    S_TB_KBD_ADD,
    S_TB_KBD_BACK,
    S_TB_KBD_ADDTITLE,
    S_TB_WIFI,
    S_TB_BT,
    S_TB_LAN,
    S_TB_VOL,
    S_TB_MIC,
    S_TB_CLOCK,
    S_TB_NOTIF,
    S_COUNT
} str_id_t;

/* Set active locale by language code string (e.g. "de", "fr") */
void locale_set_code(const char *code);

/* Set active locale by enum id */
void locale_set(lang_id_t id);

/* Return current locale id */
lang_id_t locale_get(void);

/* Return localized string for id — never returns NULL */
const char *loc(str_id_t id);
