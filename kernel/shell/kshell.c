#include "kshell.h"
#include "version.h"
#include "../../hal/kbd.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/mouse.h"
#include "../../hal/serial.h"
#include "../../hal/firmware.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/wm/wm.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include <stdint.h>

extern volatile uint64_t tick_count;

/* ── tiny helpers (no libc) ────────────────────────────────────────────── */

static void ksh_putdec(uint64_t v) {
    if (v == 0) { fb_putc('0'); return; }
    char buf[20]; int i = 0;
    while (v) { buf[i++] = '0' + (int)(v % 10); v /= 10; }
    for (int j = i - 1; j >= 0; j--) fb_putc(buf[j]);
}

static int ksh_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static int ksh_strncmp(const char *a, const char *b, int n) {
    while (n-- > 0 && *a && *a == *b) { a++; b++; }
    return (n < 0) ? 0 : (unsigned char)*a - (unsigned char)*b;
}

/* Return pointer to first non-space char after command name */
static const char *arg_start(const char *line, const char *cmd) {
    int n = 0; while (cmd[n]) n++;
    const char *p = line + n;
    while (*p == ' ') p++;
    return p;
}

/* ── line input ─────────────────────────────────────────────────────────── */

#define LINE_MAX 256

static void read_line(char *buf, int max) {
    int pos = 0;
    while (1) {
        int c = kbd_getc();
        if (c == '\n' || c == '\r') { fb_putc('\n'); buf[pos] = '\0'; return; }
        if (c == 0x03) { /* Ctrl+C */ fb_puts(" ^C\n"); buf[0] = '\0'; return; }
        if (c == 0x0C) { /* Ctrl+L */ fb_clear(); buf[0] = '\0'; return; }
        if (c == '\b') { if (pos > 0) { pos--; fb_putc('\b'); } continue; }
        if ((unsigned char)c < 0x20) continue;  /* ignore other control chars */
        if (pos < max - 1) { fb_putc((char)c); buf[pos++] = (char)c; }
    }
}

/* ── commands ───────────────────────────────────────────────────────────── */

static void cmd_help(void) {
    fb_set_color(FB_COL_CYAN, FB_COL_BG);
    fb_puts(" OcarinaOs Kernel Shell\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    fb_puts("  help     show this message\n");
    fb_puts("  clear    clear the screen\n");
    fb_puts("  version  OS version info\n");
    fb_puts("  ps       list running threads\n");
    fb_puts("  uptime   ticks since boot\n");
    fb_puts("  echo     print text\n");
    fb_puts("  mouse    show mouse position\n");
    fb_puts("  gfxdemo  draw graphics demo\n");
    fb_puts("  mem      show heap stats\n");
    fb_puts("  win open <title>  open a window\n");
    fb_puts("  win list          list windows\n");
    fb_puts("  win close <id>    close a window\n");
    fb_puts("  reboot   reboot system\n");
    fb_puts("  bios     reboot into firmware setup\n");
    fb_puts("  shutdown power off the machine\n");
    fb_puts("  ls [path]         list directory\n");
    fb_puts("  cat <path>        print file\n");
    fb_puts("  pwd               print working directory\n");
    fb_puts("  whoami            print current user\n");
    fb_puts("  uname             print OS info\n");
    fb_puts("  mkdir <name>      create directory\n");
    fb_puts("  touch <name>      create empty file\n");
    fb_puts("  rm <name>         remove file/dir\n");
    fb_puts("  neofetch          system info\n");
    fb_puts("  write <name> <content>  write file\n");
}

static void draw_banner(void) {
    fb_set_color(FB_COL_CYAN, FB_COL_BG);
    fb_puts(" " OS_NAME_VER "  --  " OS_TAGLINE "\n");
    fb_set_color(0x8888AA, FB_COL_BG);
    fb_puts(" Linux  *  Windows  *  macOS\n");
    fb_set_color(FB_COL_GREY, FB_COL_BG);
    fb_puts(" -------------------------------------------------------\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
}

static void cmd_clear(void) {
    fb_clear();
    draw_banner();
}

static void cmd_version(void) {
    fb_set_color(FB_COL_CYAN, FB_COL_BG);
    fb_puts(" " OS_NAME);
    fb_set_color(FB_COL_FG, FB_COL_BG);
    fb_puts(" " OS_VERSION_STR "  (Phase 11 - Desktop Environment)\n");
    fb_puts("  Personalities : Linux (ELF), Windows (PE), macOS (Mach-O)\n");
    fb_puts("  Architecture  : x86_64\n");
    fb_puts("  Bootloader    : Limine\n");
    fb_puts("  Build date    : " __DATE__ "\n");
}

static const char *personality_name(personality_t p) {
    switch (p) {
        case PERSONALITY_KERNEL:  return "kernel ";
        case PERSONALITY_LINUX:   return "linux  ";
        case PERSONALITY_WINDOWS: return "windows";
        case PERSONALITY_MACOS:   return "macos  ";
        default:                  return "?      ";
    }
}

static const char *state_name(thread_state_t s) {
    switch (s) {
        case THREAD_READY:   return "ready";
        case THREAD_RUNNING: return "run  ";
        case THREAD_BLOCKED: return "blk  ";
        case THREAD_DEAD:    return "dead ";
        default:             return "?    ";
    }
}

static void cmd_ps(void) {
    thread_t *head = sched_run_queue_head();
    fb_set_color(FB_COL_CYAN, FB_COL_BG);
    fb_puts("  TID  PID  PERSONALITY  STATE\n");
    fb_puts("  ---  ---  -----------  -----\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    if (!head) { fb_puts("  (empty)\n"); return; }
    thread_t *t = head;
    do {
        fb_puts("  ");
        ksh_putdec(t->tid);
        fb_puts("    ");
        ksh_putdec(t->process ? t->process->pid : 0);
        fb_puts("    ");
        fb_puts(personality_name(t->process ? t->process->personality
                                             : PERSONALITY_KERNEL));
        fb_puts("  ");
        fb_puts(state_name(t->state));
        fb_putc('\n');
        t = t->next;
    } while (t && t != head);
}

static void cmd_uptime(void) {
    uint64_t ticks = tick_count;
    uint64_t secs  = ticks / 100;
    fb_puts("  Uptime: ");
    ksh_putdec(secs);
    fb_puts("s  (");
    ksh_putdec(ticks);
    fb_puts(" ticks @ 100 Hz)\n");
}

static void cmd_echo(const char *args) {
    fb_puts("  ");
    fb_puts(args);
    fb_putc('\n');
}

static void cmd_mouse(void) {
    fb_puts("  Mouse: x=");
    ksh_putdec((uint64_t)mouse_get_x());
    fb_puts("  y=");
    ksh_putdec((uint64_t)mouse_get_y());
    fb_puts("  buttons=0x");
    fb_putc("0123456789abcdef"[mouse_get_buttons() & 0xF]);
    fb_putc('\n');
}

static void cmd_gfxdemo(void) {
    gfx_cursor_hide();

    uint64_t w = fb_get_width();
    uint64_t h = fb_get_height();

    /* Coloured panel strip across the top */
    static const uint32_t cols[] = {
        0xFF4444, 0xFF8800, 0xFFCC00, 0x33CC55,
        0x00D4FF, 0x4488FF, 0x9944FF, 0xFF44AA
    };
    int stripe_w = (int)w / 8;
    for (int i = 0; i < 8; i++)
        gfx_fill_rect(i * stripe_w, 0, stripe_w, 24, cols[i]);

    /* Three coloured windows */
    struct { int x,y,w,h; uint32_t border, fill; } wins[] = {
        { 40,  50,  200, 110, 0x00D4FF, 0x182030 },
        { 270, 70,  220, 120, 0x33CC55, 0x101A10 },
        { 130, 190, 240, 100, 0xFF8800, 0x201810 },
    };
    for (int i = 0; i < 3; i++) {
        gfx_fill_rect(wins[i].x + 1, wins[i].y + 1,
                      wins[i].w - 2, wins[i].h - 2, wins[i].fill);
        gfx_draw_rect(wins[i].x, wins[i].y,
                      wins[i].w, wins[i].h, wins[i].border);
        /* Title bar */
        gfx_fill_rect(wins[i].x + 1, wins[i].y + 1,
                      wins[i].w - 2, 14, wins[i].border);
    }

    /* Diagonal gradient dots */
    for (int i = 0; i < 80; i++) {
        int gx = (int)w - 120 + (i % 10) * 10;
        int gy = 40 + (i / 10) * 10;
        uint32_t c = 0x002020 + (uint32_t)(i * 3) * 0x010101;
        gfx_fill_rect(gx, gy, 8, 8, c);
    }

    /* Border around entire screen */
    gfx_draw_rect(0, 0, (int)w, (int)h, 0x444466);

    /* Restore cursor at centre */
    gfx_cursor_init((int)w / 2, (int)h / 2);

    fb_set_color(FB_COL_GREEN, FB_COL_BG);
    fb_puts("  gfxdemo drawn.\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
}

static void cmd_mem(void) {
    uint64_t used, free_b, total;
    heap_stats(&used, &free_b, &total);
    fb_puts("  Heap: used=");  ksh_putdec(used / 1024);
    fb_puts(" KB  free=");     ksh_putdec(free_b / 1024);
    fb_puts(" KB  total=");    ksh_putdec(total / 1024);
    fb_puts(" KB\n");
}

static void cmd_win(const char *args) {
    while (*args == ' ') args++;

    if (ksh_strncmp(args, "open ", 5) == 0) {
        const char *title = args + 5;
        while (*title == ' ') title++;
        /* Default position: cascade based on win count */
        int n = wm_count();
        int x = 60  + n * 24;
        int y = 80  + n * 24;
        int id = wm_open(title, x, y, 280, 160);
        if (id < 0) { fb_puts("  error: too many windows\n"); return; }
        fb_puts("  opened window id=");
        ksh_putdec((uint64_t)id);
        fb_putc('\n');
        return;
    }

    if (ksh_strcmp(args, "list") == 0) {
        int found = 0;
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            window_t *w = wm_get_by_index(i);
            if (!w) continue;
            found = 1;
            fb_puts("  id="); ksh_putdec((uint64_t)w->id);
            fb_puts("  \"");  fb_puts(w->title); fb_puts("\"");
            fb_puts(w->focused ? "  [focused]" : "");
            fb_putc('\n');
        }
        if (!found) fb_puts("  (no windows)\n");
        return;
    }

    if (ksh_strncmp(args, "close ", 6) == 0) {
        uint64_t id = 0;
        const char *p = args + 6;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_close((int)id);
        fb_puts("  closed\n");
        return;
    }

    fb_puts("  usage: win open <title> | win list | win close <id>\n");
}

static void cmd_reboot(void) {
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts(" Rebooting...\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    __asm__ volatile ("mov $0xFE, %%al; out %%al, $0x64" ::: "rax");
    for (;;) __asm__ volatile ("hlt");
}

static void cmd_bios(void) {
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts(" Rebooting into firmware setup...\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    firmware_enter_setup();
}

static void cmd_shutdown(void) {
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts(" Shutting down...\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    firmware_shutdown();
}

/* ── helper: print integer ── */
__attribute__((unused))
static void ksh_putint(int v) {
    if (v < 0) { fb_putc('-'); v = -v; }
    ksh_putdec((uint64_t)v);
}

/* ── ls [path] ── */
static void cmd_ls(const char *arg) {
    const char *path = (arg && arg[0]) ? arg : "/";
    vnode_t *dir = (void*)0;
    if (vfs_lookup(path, &dir) != 0 || !dir) {
        fb_set_color(FB_COL_RED, FB_COL_BG);
        fb_puts(" ls: no such directory: "); fb_puts(path); fb_putc('\n');
        fb_set_color(FB_COL_FG, FB_COL_BG);
        return;
    }
    if (dir->type != VFS_TYPE_DIR) {
        fb_set_color(FB_COL_RED, FB_COL_BG);
        fb_puts(" ls: not a directory\n");
        fb_set_color(FB_COL_FG, FB_COL_BG);
        return;
    }
    char name[64]; uint16_t type;
    for (int i = 0; ramfs_readdir(dir, i, name, &type) == 0; i++) {
        if (type == VFS_TYPE_DIR) {
            fb_set_color(0x4488FF, FB_COL_BG);
            fb_puts(" "); fb_puts(name); fb_puts("/\n");
        } else {
            fb_set_color(FB_COL_FG, FB_COL_BG);
            fb_puts(" "); fb_puts(name); fb_putc('\n');
        }
    }
    fb_set_color(FB_COL_FG, FB_COL_BG);
}

/* ── cat <path> ── */
static void cmd_cat(const char *arg) {
    if (!arg || !arg[0]) { fb_puts(" Usage: cat <path>\n"); return; }
    vnode_t *vn = (void*)0;
    if (vfs_open(arg, VFS_O_RDONLY, &vn) != 0 || !vn) {
        fb_set_color(FB_COL_RED, FB_COL_BG);
        fb_puts(" cat: cannot open: "); fb_puts(arg); fb_putc('\n');
        fb_set_color(FB_COL_FG, FB_COL_BG);
        return;
    }
    char buf[256]; int64_t n; uint64_t off = 0;
    while ((n = vfs_read(vn, buf, off, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        fb_puts(buf);
        off += (uint64_t)n;
    }
    vfs_close(vn);
}

/* ── pwd ── */
static void cmd_pwd(void) { fb_puts(" /\n"); }

/* ── whoami ── */
static void cmd_whoami(void) { fb_puts(" root\n"); }

/* ── uname ── */
static void cmd_uname(const char *arg) {
    (void)arg;
    fb_set_color(FB_COL_CYAN, FB_COL_BG);
    fb_puts(" " OS_NAME " " OS_VERSION_STR " x86_64\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
}

/* ── mkdir <name> ── */
static void cmd_mkdir(const char *arg) {
    if (!arg || !arg[0]) { fb_puts(" Usage: mkdir <name>\n"); return; }
    vnode_t *v = ramfs_mkdir(ramfs_root(), arg);
    if (v) { fb_puts(" mkdir: created /"); fb_puts(arg); fb_putc('\n'); }
    else   { fb_set_color(FB_COL_RED, FB_COL_BG); fb_puts(" mkdir: failed\n"); fb_set_color(FB_COL_FG, FB_COL_BG); }
}

/* ── touch <name> ── */
static void cmd_touch(const char *arg) {
    if (!arg || !arg[0]) { fb_puts(" Usage: touch <name>\n"); return; }
    vnode_t *v = ramfs_create_file(ramfs_root(), arg, "", 0);
    if (v) { fb_puts(" touch: created /"); fb_puts(arg); fb_putc('\n'); }
    else   { fb_set_color(FB_COL_RED, FB_COL_BG); fb_puts(" touch: failed\n"); fb_set_color(FB_COL_FG, FB_COL_BG); }
}

/* ── rm <name> ── */
static void cmd_rm(const char *arg) {
    if (!arg || !arg[0]) { fb_puts(" Usage: rm <name>\n"); return; }
    if (ramfs_remove(ramfs_root(), arg) == 0) {
        fb_puts(" rm: removed /"); fb_puts(arg); fb_putc('\n');
    } else {
        fb_set_color(FB_COL_RED, FB_COL_BG);
        fb_puts(" rm: not found: /"); fb_puts(arg); fb_putc('\n');
        fb_set_color(FB_COL_FG, FB_COL_BG);
    }
}

/* ── neofetch ── */
static void cmd_neofetch(void) {
    fb_set_color(0x00D4FF, FB_COL_BG);
    fb_puts("      _____\n");
    fb_puts("    /       \\___      ");
    fb_set_color(0x00D4FF, FB_COL_BG); fb_puts(OS_NAME " " OS_VERSION_STR "\n");
    fb_set_color(0x00D4FF, FB_COL_BG);
    fb_puts("   | o  o  o \\     ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts("-------------------\n");
    fb_set_color(0x00D4FF, FB_COL_BG);
    fb_puts("   |    [=] /      ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("OS:   ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts(OS_NAME " " OS_VERSION_STR "\n");
    fb_set_color(0x00D4FF, FB_COL_BG);
    fb_puts("    \\ o  o /       ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("Kernel: ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts("x86_64 ring-0\n");
    fb_set_color(0x00D4FF, FB_COL_BG);
    fb_puts("     \\____/        ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("Shell:  ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts("kshell\n");
    fb_puts("                   ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("Pers:   ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts("Linux / Windows / macOS\n");
    fb_puts("                   ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("Boot:   ");
    fb_set_color(FB_COL_FG, FB_COL_BG); fb_puts("Limine UEFI/BIOS\n");
    fb_puts("                   ");
    fb_set_color(0x888899, FB_COL_BG); fb_puts("Uptime: ");
    fb_set_color(FB_COL_FG, FB_COL_BG); ksh_putdec(tick_count / 100); fb_puts("s\n");
}

/* ── write <path> <content> ── */
static void cmd_write(const char *arg) {
    if (!arg || !arg[0]) { fb_puts(" Usage: write <name> <content>\n"); return; }
    /* Find space between name and content */
    const char *p = arg;
    while (*p && *p != ' ') p++;
    if (!*p) { fb_puts(" Usage: write <name> <content>\n"); return; }
    char name[64]; int ni = 0;
    while (arg + ni < p && ni < 63) { name[ni] = arg[ni]; ni++; }
    name[ni] = '\0';
    const char *content = p + 1;
    int clen = 0; while (content[clen]) clen++;
    vnode_t *v = ramfs_create_file(ramfs_root(), name, content, (uint32_t)clen);
    if (v) { fb_puts(" write: created /"); fb_puts(name); fb_putc('\n'); }
    else   { fb_set_color(FB_COL_RED, FB_COL_BG); fb_puts(" write: failed\n"); fb_set_color(FB_COL_FG, FB_COL_BG); }
}

/* ── dispatch ───────────────────────────────────────────────────────────── */

static void dispatch(char *line) {
    while (*line == ' ') line++;
    if (!*line) return;

    if (ksh_strcmp(line, "help")    == 0) { cmd_help();    return; }
    if (ksh_strcmp(line, "clear")   == 0) { cmd_clear();   return; }
    if (ksh_strcmp(line, "version") == 0) { cmd_version(); return; }
    if (ksh_strcmp(line, "ps")      == 0) { cmd_ps();      return; }
    if (ksh_strcmp(line, "uptime")  == 0) { cmd_uptime();  return; }
    if (ksh_strcmp(line, "reboot")   == 0) { cmd_reboot();   return; }
    if (ksh_strcmp(line, "bios")     == 0) { cmd_bios();     return; }
    if (ksh_strcmp(line, "shutdown") == 0) { cmd_shutdown(); return; }
    if (ksh_strcmp(line, "mouse")   == 0) { cmd_mouse();   return; }
    if (ksh_strcmp(line, "gfxdemo") == 0) { cmd_gfxdemo(); return; }
    if (ksh_strcmp(line, "mem")     == 0) { cmd_mem();     return; }
    if (ksh_strncmp(line, "win ", 4)  == 0) { cmd_win(line + 4); return; }
    if (ksh_strcmp(line, "win")     == 0) { cmd_win("");   return; }
    if (ksh_strncmp(line, "echo ", 5) == 0) { cmd_echo(line + 5); return; }
    if (ksh_strcmp(line, "echo")    == 0) { fb_putc('\n'); return; }
    if (ksh_strncmp(line, "ls",      2) == 0 && (line[2] == ' ' || line[2] == '\0'))
        { cmd_ls(arg_start(line, "ls")); return; }
    if (ksh_strncmp(line, "cat",     3) == 0 && (line[3] == ' ' || line[3] == '\0'))
        { cmd_cat(arg_start(line, "cat")); return; }
    if (ksh_strcmp(line, "pwd")      == 0) { cmd_pwd();    return; }
    if (ksh_strcmp(line, "whoami")   == 0) { cmd_whoami(); return; }
    if (ksh_strncmp(line, "uname",   5) == 0 && (line[5] == ' ' || line[5] == '\0'))
        { cmd_uname(arg_start(line, "uname")); return; }
    if (ksh_strncmp(line, "mkdir",   5) == 0 && (line[5] == ' ' || line[5] == '\0'))
        { cmd_mkdir(arg_start(line, "mkdir")); return; }
    if (ksh_strncmp(line, "touch",   5) == 0 && (line[5] == ' ' || line[5] == '\0'))
        { cmd_touch(arg_start(line, "touch")); return; }
    if (ksh_strncmp(line, "rm",      2) == 0 && (line[2] == ' ' || line[2] == '\0'))
        { cmd_rm(arg_start(line, "rm")); return; }
    if (ksh_strcmp(line, "neofetch") == 0) { cmd_neofetch(); return; }
    if (ksh_strncmp(line, "write",   5) == 0 && (line[5] == ' ' || line[5] == '\0'))
        { cmd_write(arg_start(line, "write")); return; }

    fb_set_color(FB_COL_RED, FB_COL_BG);
    fb_puts("  unknown: ");
    fb_puts(line);
    fb_set_color(FB_COL_FG, FB_COL_BG);
    fb_putc('\n');
}

/* ── main shell loop ────────────────────────────────────────────────────── */

void kshell_run(void) {
    /* pause spin */
    uint64_t start = tick_count;
    uint64_t spin  = 0;
    while (tick_count - start < 50 && spin < 20000000ULL) {
        spin++;
        __asm__ volatile ("pause");
    }

    serial_puts("[kshell] Interactive kernel shell started.\n");

    fb_set_color(FB_COL_GREEN, FB_COL_BG);
    fb_puts("\n [kshell] ready. Type 'help' for commands.\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);

    char line[LINE_MAX];
    while (1) {
        fb_set_color(FB_COL_GREEN, FB_COL_BG);
        fb_puts(" ocarina> ");
        fb_set_color(FB_COL_FG, FB_COL_BG);
        read_line(line, LINE_MAX);
        dispatch(line);
    }
}
