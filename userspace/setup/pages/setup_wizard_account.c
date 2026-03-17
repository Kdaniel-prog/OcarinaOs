/*
 * pages/setup_wizard_account.c — Account creation page of the setup wizard.
 *
 * Three fully editable fields: Username, Full Name, Password.
 * Click a field to focus it.  Keyboard: printable chars, backspace,
 * LEFT/RIGHT arrows, HOME, END.  TAB cycles between fields.
 */
#include "../setup_wizard.h"

/* ── Layout constants ── */
#define FIELD_H  36

/* ── Evdev key code → ASCII (US QWERTY unshifted) ── */
static const char k_ascii[58] = {
    0,   0,  '1','2','3','4','5','6','7','8','9','0','-','=', 0,  0,   /* 0-15  */
    'q','w','e','r','t','y','u','i','o','p','[',']','\n', 0, 'a','s',  /* 16-31 */
    'd','f','g','h','j','k','l',';','\'','`', 0, '\\','z','x','c','v', /* 32-47 */
    'b','n','m',',','.','/', 0,  '*', 0, ' '                           /* 48-57 */
};

/* ── Helper: insert char at cursor position ── */
static void field_insert(char *buf, int *len, int *cur, char ch)
{
    if (*len >= 63) return;
    /* shift right */
    for (int i = *len; i > *cur; i--) buf[i] = buf[i-1];
    buf[(*cur)++] = ch;
    (*len)++;
    buf[*len] = '\0';
}

/* ── Helper: delete char before cursor ── */
static void field_backspace(char *buf, int *len, int *cur)
{
    if (*cur <= 0) return;
    for (int i = *cur - 1; i < *len - 1; i++) buf[i] = buf[i+1];
    (*cur)--;
    (*len)--;
    buf[*len] = '\0';
}

/* ── Helper: delete char at cursor (DEL key) ── */
static void field_delete(char *buf, int *len, int *cur)
{
    if (*cur >= *len) return;
    for (int i = *cur; i < *len - 1; i++) buf[i] = buf[i+1];
    (*len)--;
    buf[*len] = '\0';
}

/* ── Keyboard handler ── */
void setup_wizard_page_account_key(uint16_t evdev_code, int32_t value)
{
    if (value == 0) return;

    /* Select active field */
    char *buf; int *len; int *cur;
    switch (g_state.focused_field) {
    case 1:  buf = g_state.fullname; len = &g_state.fullname_length; cur = &g_state.fullname_cursor; break;
    case 2:  buf = g_state.password; len = &g_state.password_length; cur = &g_state.password_cursor; break;
    default: buf = g_state.username; len = &g_state.username_length; cur = &g_state.username_cursor; break;
    }

    /* Navigation keys */
    if (evdev_code == 105 /* KEY_LEFT  */) { if (*cur > 0) (*cur)--; return; }
    if (evdev_code == 106 /* KEY_RIGHT */) { if (*cur < *len) (*cur)++; return; }
    if (evdev_code == 102 /* KEY_HOME  */) { *cur = 0; return; }
    if (evdev_code == 107 /* KEY_END   */) { *cur = *len; return; }

    /* Delete forward */
    if (evdev_code == 111 /* KEY_DELETE */) { field_delete(buf, len, cur); return; }

    /* Backspace */
    if (evdev_code == 14 /* KEY_BACKSPACE */) { field_backspace(buf, len, cur); return; }

    /* Skip Enter (handled globally as Next) */
    if (evdev_code == 28) return;

    /* Printable character */
    if (evdev_code < 58 && k_ascii[evdev_code] != 0) {
        char ch = k_ascii[evdev_code];
        /* Username: only lowercase letters, digits, underscore */
        if (g_state.focused_field == 0) {
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')
                field_insert(buf, len, cur, ch);
        } else {
            field_insert(buf, len, cur, ch);
        }
    }
}

/* ── Draw helper: field with label ── */
static void draw_field(int field_x, int field_y, int field_w,
                       const char *label, const char *value,
                       int cursor_pos, int focused, int is_password)
{
    wizard_draw_text(field_x, field_y, label, 2, COLOR_TEXT_MEDIUM);
    wizard_draw_input_field(field_x, field_y + 20, field_w, FIELD_H,
                            value, cursor_pos, focused, is_password);
}

/* ── Page draw ── */
void setup_wizard_page_account_draw(void)
{
    const WizardLayout *layout = &g_layout;
    int content_x = layout->content_origin_x;
    int content_w = layout->content_width;

    /* Section header */
    wizard_draw_section_header("Create Account",
                               "Set up your user profile", WIZARD_ICON_USER);

    /* Avatar circle */
    int avatar_cx = content_x + content_w - 60;
    int avatar_cy = 72;
    wizard_fill_circle(avatar_cx, avatar_cy, 34, 0xFF172554);
    wizard_draw_ring(avatar_cx, avatar_cy, 34, 2, COLOR_ACCENT);
    wizard_draw_icon(avatar_cx - 10, avatar_cy - 10, WIZARD_ICON_USER, COLOR_ACCENT_GLOW);

    int field_x = content_x + 32;
    int field_w = content_w - 110;

    /* Username */
    int is_focused_u = (g_state.focused_field == 0);
    draw_field(field_x, 90, field_w, "Username",
               g_state.username, g_state.username_cursor, is_focused_u, 0);
    wizard_draw_text(field_x, 152, "Lowercase letters, numbers, _ (3-20 chars)",
                     1, COLOR_TEXT_LIGHT);

    /* Full Name */
    int is_focused_f = (g_state.focused_field == 1);
    draw_field(field_x, 172, field_w, "Full Name",
               g_state.fullname, g_state.fullname_cursor, is_focused_f, 0);

    /* Password */
    int is_focused_p = (g_state.focused_field == 2);
    draw_field(field_x, 254, field_w, "Password",
               g_state.password, g_state.password_cursor, is_focused_p, 1);

    /* Password hint */
    wizard_draw_text(field_x, 316, "Min. 8 characters recommended",
                     1, COLOR_TEXT_LIGHT);

    /* Auto-login toggle */
    int toggle_y = 344;
    wizard_draw_toggle(field_x, toggle_y, 1);
    wizard_draw_text(field_x + 54, toggle_y + 7, "Log in automatically",
                     2, COLOR_TEXT_MEDIUM);

    /* Tab hint */
    wizard_draw_text(field_x, 390, "Press Tab to switch fields",
                     1, COLOR_TEXT_LIGHT);
}

/* ── Click handler: click to focus a field ── */
void setup_wizard_page_account_click(int mx, int my)
{
    int field_x = g_layout.content_origin_x + 32;
    int field_w = g_layout.content_width - 110;

    if (wizard_hit_test(mx, my, field_x, 110, field_w, FIELD_H)) {
        g_state.focused_field = 0; return;
    }
    if (wizard_hit_test(mx, my, field_x, 192, field_w, FIELD_H)) {
        g_state.focused_field = 1; return;
    }
    if (wizard_hit_test(mx, my, field_x, 274, field_w, FIELD_H)) {
        g_state.focused_field = 2; return;
    }
}
