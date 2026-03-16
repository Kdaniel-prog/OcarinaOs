/*
 * kernel/desktop/partmgr.c — OcarinaOs Disk & Partition Manager
 *
 * Opens a WM window showing:
 *   • Detected ATA disks (model, size)
 *   • Partition table (MBR or GPT)
 *   • Buttons: [Create Partition] [Format] [Set as Install Target]
 *
 * Reads the disk via ata_read().  Parses MBR (446-byte table) and GPT
 * (EFI PART header at LBA 1 + partition array at LBA 2).
 *
 * No actual write operations are performed yet —
 * the partition writer (fdisk-style) is the next phase.
 */

#include "partmgr.h"
#include "../wm/wm.h"
#include "display/gfx.h"
#include "display/fb.h"
#include "platform/serial.h"
#include "storage/ata.h"
#include <stdint.h>

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define PM_BG      0x0D1117
#define PM_BG2     0x161B22
#define PM_FG      0xC9D1D9
#define PM_DIM     0x484F58
#define PM_ACCENT  0x0EA5E9
#define PM_GREEN   0x3FB950
#define PM_RED     0xF85149
#define PM_YELLOW  0xD29922
#define PM_BORDER  0x21262D

/* ── Window size ─────────────────────────────────────────────────────────── */
#define PM_W  560
#define PM_H  380

/* ── Partition table structures ──────────────────────────────────────────── */
/* MBR partition entry (16 bytes at offset 446, 462, 478, 494) */
typedef struct __attribute__((packed)) {
    uint8_t  status;
    uint8_t  chs_start[3];
    uint8_t  type;
    uint8_t  chs_end[3];
    uint32_t lba_start;
    uint32_t lba_count;
} mbr_part_t;

/* GPT header (LBA 1, first 92 bytes are critical) */
typedef struct __attribute__((packed)) {
    uint64_t signature;      /* "EFI PART" = 0x5452415020494645 */
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved;
    uint64_t my_lba;
    uint64_t alt_lba;
    uint64_t first_usable;
    uint64_t last_usable;
    uint8_t  disk_guid[16];
    uint64_t part_array_lba;
    uint32_t num_parts;
    uint32_t part_entry_size;
    uint32_t part_crc32;
} gpt_header_t;

/* GPT partition entry (128 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t start_lba;
    uint64_t end_lba;
    uint64_t attrs;
    uint16_t name[36];       /* UTF-16LE name */
} gpt_part_t;

#define GPT_MAGIC  0x5452415020494645ULL   /* "EFI PART" little-endian */

/* ── Parsed partition info ───────────────────────────────────────────────── */
#define MAX_PARTS 16
typedef struct {
    int      valid;
    uint64_t start_lba;
    uint64_t end_lba;
    uint64_t size_lba;
    uint8_t  type_byte;     /* MBR type byte (0 if GPT) */
    char     type_name[24];
    int      is_gpt;
} part_info_t;

/* ── Per-window state ────────────────────────────────────────────────────── */
typedef struct {
    wm_window_t *win;
    int          disk_idx;        /* currently displayed disk (0-based)    */
    ata_disk_t   disk;
    int          ndisks;
    int          is_gpt;
    int          nparts;
    part_info_t  parts[MAX_PARTS];
    int          sel_part;        /* selected partition row (-1 = none)    */
    int          install_target;  /* part index chosen as install target   */
    /* button hover */
    int          hov_prev, hov_next, hov_new, hov_fmt, hov_inst;
} pm_state_t;

static pm_state_t g_pm;

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static int pm_slen(const char *s){ int n=0; while(s[n]) n++; return n; }

static void pm_itoa(uint64_t v, char *buf){
    if(v==0){ buf[0]='0'; buf[1]='\0'; return; }
    char tmp[20]; int i=0;
    while(v){ tmp[i++]='0'+(int)(v%10); v/=10; }
    int j=0; while(i>0) buf[j++]=tmp[--i]; buf[j]='\0';
}

static void pm_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]='\0';
}

/* Format size in MB or GB */
static void pm_size_str(uint64_t sectors, char *buf){
    uint64_t mb = sectors / 2048;    /* 512-byte sectors → MiB */
    if(mb >= 1024){
        uint64_t gb = mb / 1024, frac = (mb % 1024)*10/1024;
        char gb_s[12], fr_s[4]; int i=0,j=0;
        pm_itoa(gb, gb_s); pm_itoa(frac, fr_s);
        while(gb_s[i]) buf[j++]=gb_s[i++];
        buf[j++]='.'; i=0; while(fr_s[i]) buf[j++]=fr_s[i++];
        buf[j++]='G'; buf[j++]='B'; buf[j]='\0';
    } else {
        char ms[12]; pm_itoa(mb, ms); int i=0,j=0;
        while(ms[i]) buf[j++]=ms[i++];
        buf[j++]='M'; buf[j++]='B'; buf[j]='\0';
    }
}

/* MBR type byte → human name */
static const char *mbr_type_name(uint8_t t){
    switch(t){
    case 0x00: return "Empty";
    case 0x01: return "FAT12";
    case 0x04: return "FAT16 <32M";
    case 0x05: return "Extended";
    case 0x06: return "FAT16";
    case 0x07: return "NTFS / exFAT";
    case 0x0B: return "FAT32 CHS";
    case 0x0C: return "FAT32 LBA";
    case 0x0E: return "FAT16 LBA";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux ext";
    case 0x8E: return "Linux LVM";
    case 0xEE: return "GPT protective";
    case 0xEF: return "EFI System";
    case 0xFD: return "Linux RAID";
    default:   return "Unknown";
    }
}

/* ── Disk parsing ─────────────────────────────────────────────────────────── */
static void parse_disk(pm_state_t *s)
{
    s->nparts = 0;
    s->is_gpt = 0;
    s->sel_part = -1;

    if(!s->disk.present) return;

    uint8_t sector[512];
    if(ata_read(s->disk_idx, 0, 1, sector) != 0) return;

    /* Check MBR signature */
    if(sector[510] != 0x55 || sector[511] != 0xAAu) return;

    /* Read MBR partition table */
    mbr_part_t *tbl = (mbr_part_t *)(sector + 446);
    int has_gpt = 0;
    for(int i = 0; i < 4; i++){
        if(tbl[i].type == 0xEE) has_gpt = 1;
    }

    if(has_gpt){
        /* Try to read GPT header at LBA 1 */
        uint8_t gpt_sec[512];
        if(ata_read(s->disk_idx, 1, 1, gpt_sec) == 0){
            gpt_header_t *gh = (gpt_header_t *)gpt_sec;
            if(gh->signature == GPT_MAGIC){
                s->is_gpt = 1;
                /* Read up to 4 sectors of partition array (LBA 2+) */
                uint8_t parray[512*4];
                if(ata_read(s->disk_idx, (uint32_t)gh->part_array_lba, 4, parray) == 0){
                    uint32_t max_e = gh->num_parts;
                    if(max_e > MAX_PARTS) max_e = MAX_PARTS;
                    uint32_t esize = gh->part_entry_size;
                    if(esize == 0 || esize > 256) esize = 128;
                    for(uint32_t e = 0; e < max_e && s->nparts < MAX_PARTS; e++){
                        gpt_part_t *pe = (gpt_part_t *)(parray + e * esize);
                        /* Skip empty entries (type GUID = all zeros) */
                        int empty = 1;
                        for(int b = 0; b < 16; b++) if(pe->type_guid[b]){ empty=0; break; }
                        if(empty) continue;
                        part_info_t *pi = &s->parts[s->nparts++];
                        pi->valid     = 1;
                        pi->is_gpt    = 1;
                        pi->start_lba = pe->start_lba;
                        pi->end_lba   = pe->end_lba;
                        pi->size_lba  = pe->end_lba - pe->start_lba + 1;
                        pi->type_byte = 0;
                        /* Decode UTF-16LE name (first 23 chars) */
                        int ni = 0;
                        for(int c = 0; c < 23 && pe->name[c]; c++)
                            pi->type_name[ni++] = (char)(pe->name[c] & 0x7F);
                        pi->type_name[ni] = '\0';
                        if(ni == 0) pm_scopy(pi->type_name, "GPT Partition", 24);
                    }
                }
            }
        }
    }

    if(!s->is_gpt){
        /* MBR mode */
        for(int i = 0; i < 4; i++){
            if(tbl[i].type == 0x00 || tbl[i].lba_count == 0) continue;
            if(s->nparts >= MAX_PARTS) break;
            part_info_t *pi = &s->parts[s->nparts++];
            pi->valid     = 1;
            pi->is_gpt    = 0;
            pi->start_lba = tbl[i].lba_start;
            pi->size_lba  = tbl[i].lba_count;
            pi->end_lba   = pi->start_lba + pi->size_lba - 1;
            pi->type_byte = tbl[i].type;
            pm_scopy(pi->type_name, mbr_type_name(tbl[i].type), 24);
        }
    }
}

/* ── Drawing ─────────────────────────────────────────────────────────────── */
#define TBH   18   /* table header row height */
#define TBR   16   /* table data row height   */
#define BROW_H 24  /* bottom button bar height */

static void pm_str(int x, int y, const char *s, uint32_t fg, uint32_t bg){
    fb_draw_str_at(x, y, s, fg, bg);
}

static void pm_draw(void *ud)
{
    pm_state_t *s = (pm_state_t *)ud;
    wm_window_t *w = s->win;
    if(!w) return;

    int wx = w->x+2, wy = w->y+29;
    int cw = w->w-4, ch = w->h-31;

    gfx_fill_rect(wx, wy, cw, ch, PM_BG);

    /* ── Disk selector bar ── */
    int bary = wy + 4;
    gfx_fill_rect(wx, bary, cw, 20, PM_BG2);

    /* Prev / Next disk buttons */
    if(s->ndisks > 1){
        uint32_t pc = s->hov_prev ? PM_ACCENT : PM_DIM;
        pm_str(wx+6, bary+6, "< Prev", pc, PM_BG2);
        uint32_t nc = s->hov_next ? PM_ACCENT : PM_DIM;
        pm_str(wx+cw-60, bary+6, "Next >", nc, PM_BG2);
    }

    /* Disk info */
    char dinfo[80]; int di=0;
    if(s->disk.present){
        const char *pref = "Disk 0: ";
        if(s->disk_idx==1) pref = "Disk 1: ";
        while(pref[di]){ dinfo[di]=pref[di]; di++; }
        /* model */
        int mi=0;
        while(s->disk.model[mi]&&di<72) dinfo[di++]=s->disk.model[mi++];
        dinfo[di++]=' '; dinfo[di++]='(';
        char sz[16]; pm_size_str(s->disk.lba48_sectors?s->disk.lba48_sectors:s->disk.lba28_sectors, sz);
        int si=0; while(sz[si]&&di<78) dinfo[di++]=sz[si++];
        dinfo[di++]=')'; dinfo[di]='\0';
    } else {
        const char *nd = "No disk detected  (add -drive file=disk.img,if=ide to QEMU)";
        while(nd[di]){ dinfo[di]=nd[di]; di++; }
        dinfo[di]='\0';
    }
    pm_str(wx + (s->ndisks>1 ? 60 : 8), bary+6, dinfo, PM_FG, PM_BG2);

    int ry = bary + 26;

    if(!s->disk.present){
        pm_str(wx+8, ry+8, "No ATA disk found.", PM_DIM, PM_BG);
        pm_str(wx+8, ry+22, "Run QEMU with:  -drive file=disk.img,format=raw,if=ide", PM_DIM, PM_BG);
        pm_str(wx+8, ry+36, "Create a disk:  qemu-img create -f raw disk.img 8G", PM_DIM, PM_BG);
        return;
    }

    /* ── Partition table header ── */
    uint32_t thdr = s->is_gpt ? PM_ACCENT : PM_YELLOW;
    pm_str(wx+8, ry+2, s->is_gpt ? "GPT" : "MBR", thdr, PM_BG);
    pm_str(wx+50, ry+2, "Start LBA",  PM_DIM, PM_BG);
    pm_str(wx+160,ry+2, "End LBA",    PM_DIM, PM_BG);
    pm_str(wx+260,ry+2, "Size",       PM_DIM, PM_BG);
    pm_str(wx+320,ry+2, "Type / Name",PM_DIM, PM_BG);
    gfx_fill_rect(wx, ry+TBH-1, cw, 1, PM_BORDER);
    ry += TBH;

    if(s->nparts == 0){
        pm_str(wx+8, ry+4, "No partitions found.  Disk may be unformatted.", PM_DIM, PM_BG);
        ry += TBR + 4;
    } else {
        for(int i = 0; i < s->nparts && i < 12; i++){
            part_info_t *pi = &s->parts[i];
            int sel = (i == s->sel_part);
            int inst= (i == s->install_target);
            uint32_t rbg = sel ? 0x0D2236 : PM_BG;
            uint32_t rfg = sel ? 0x7DD3FC : PM_FG;
            gfx_fill_rect(wx, ry, cw, TBR, rbg);
            if(sel) gfx_fill_rect(wx, ry, 3, TBR, PM_ACCENT);

            /* Number */
            char nb[4]; nb[0]='p'; nb[1]='0'+(i+1); nb[2]='\0';
            pm_str(wx+8, ry+4, nb, sel?PM_ACCENT:PM_DIM, rbg);

            /* Start LBA */
            char sl[16]; pm_itoa(pi->start_lba, sl);
            pm_str(wx+50, ry+4, sl, rfg, rbg);

            /* End LBA */
            char el[16]; pm_itoa(pi->end_lba, el);
            pm_str(wx+160, ry+4, el, rfg, rbg);

            /* Size */
            char sz[16]; pm_size_str(pi->size_lba, sz);
            pm_str(wx+260, ry+4, sz, rfg, rbg);

            /* Type / Name */
            pm_str(wx+320, ry+4, pi->type_name, inst?PM_GREEN:rfg, rbg);
            if(inst){
                pm_str(wx+cw-80, ry+4, "[INSTALL]", PM_GREEN, rbg);
            }

            gfx_fill_rect(wx+4, ry+TBR-1, cw-8, 1, PM_BORDER);
            ry += TBR;
        }
    }

    /* ── Bottom button bar ── */
    int bby = w->y + w->h - BROW_H - 4;
    gfx_fill_rect(wx, bby-1, cw, 1, PM_BORDER);
    gfx_fill_rect(wx, bby, cw, BROW_H+4, PM_BG2);

    struct { const char *lbl; int *hov; uint32_t color; } btns[] = {
        { "Create",  &s->hov_new,  PM_ACCENT },
        { "Format",  &s->hov_fmt,  PM_YELLOW },
        { "Install", &s->hov_inst, PM_GREEN  },
    };
    int bx = wx + 8;
    for(int b = 0; b < 3; b++){
        int bw = pm_slen(btns[b].lbl)*9 + 20;
        uint32_t bbg = *btns[b].hov ? btns[b].color : PM_BG;
        uint32_t bfg = *btns[b].hov ? 0xFFFFFF : btns[b].color;
        gfx_fill_rect_rounded(bx, bby+2, bw, BROW_H-2, 5, bbg);
        gfx_draw_rect_rounded(bx, bby+2, bw, BROW_H-2, 5, btns[b].color);
        pm_str(bx+10, bby+7, btns[b].lbl, bfg, bbg);
        bx += bw + 8;
    }

    /* Status note */
    if(s->sel_part < 0)
        pm_str(bx+8, bby+7, "Select a partition above", PM_DIM, PM_BG2);
    else if(s->install_target == s->sel_part)
        pm_str(bx+8, bby+7, "Install target set!", PM_GREEN, PM_BG2);
}

/* ── Click handler ─────────────────────────────────────────────────────── */
static void pm_click(void *ud, int mx, int my, int btn)
{
    if(btn != 1) return;
    pm_state_t *s = (pm_state_t *)ud;
    wm_window_t *w = s->win;
    if(!w) return;

    int wx = w->x+2, wy = w->y+29;
    int cw = w->w-4;

    /* Disk nav buttons */
    int bary = wy + 4;
    if(s->ndisks > 1){
        if(mx>=wx+4&&mx<wx+50&&my>=bary&&my<bary+20){
            if(s->disk_idx > 0){ s->disk_idx--; ata_get_disk(s->disk_idx,&s->disk); parse_disk(s); pm_draw(s); }
            return;
        }
        if(mx>=wx+cw-62&&mx<wx+cw&&my>=bary&&my<bary+20){
            if(s->disk_idx < s->ndisks-1){ s->disk_idx++; ata_get_disk(s->disk_idx,&s->disk); parse_disk(s); pm_draw(s); }
            return;
        }
    }

    /* Partition rows */
    int ry = bary + 26 + TBH;
    for(int i = 0; i < s->nparts && i < 12; i++){
        if(mx>=wx&&mx<wx+cw&&my>=ry&&my<ry+TBR){
            s->sel_part = (s->sel_part == i) ? -1 : i;
            pm_draw(s); return;
        }
        ry += TBR;
    }

    /* Bottom buttons */
    int bby = w->y + w->h - BROW_H - 4;
    const char *btn_lbl[3] = {"Create","Format","Install"};
    int bx = wx + 8;
    for(int b = 0; b < 3; b++){
        int bw = pm_slen(btn_lbl[b])*9 + 20;
        if(mx>=bx&&mx<bx+bw&&my>=bby+2&&my<bby+BROW_H){
            if(b==0){ /* Create — placeholder */
                serial_puts("[PartMgr] Create partition (not yet implemented)\n");
            } else if(b==1){ /* Format — placeholder */
                serial_puts("[PartMgr] Format partition (not yet implemented)\n");
            } else if(b==2){ /* Set install target */
                if(s->sel_part >= 0){
                    s->install_target = s->sel_part;
                    serial_puts("[PartMgr] Install target set to partition ");
                    char nb[4]; nb[0]='0'+(s->sel_part+1); nb[1]='\n'; nb[2]='\0';
                    serial_puts(nb);
                }
            }
            pm_draw(s); return;
        }
        bx += bw + 8;
    }
}

/* ── Hover handler ─────────────────────────────────────────────────────── */
static void pm_hover(void *ud, int mx, int my)
{
    pm_state_t *s = (pm_state_t *)ud;
    wm_window_t *w = s->win;
    if(!w) return;

    int wx = w->x+2, wy = w->y+29;
    int cw = w->w-4;
    int bby = w->y + w->h - BROW_H - 4;

    const char *lbl[3] = {"Create","Format","Install"};
    int *hovs[3] = {&s->hov_new, &s->hov_fmt, &s->hov_inst};

    int changed = 0;
    int bx = wx + 8;
    for(int b = 0; b < 3; b++){
        int bw = pm_slen(lbl[b])*9 + 20;
        int nh = (mx>=bx&&mx<bx+bw&&my>=bby+2&&my<bby+BROW_H) ? 1 : 0;
        if(nh != *hovs[b]){ *hovs[b]=nh; changed=1; }
        bx += bw+8;
    }
    /* Nav buttons */
    int bary = wy+4;
    int np = (s->ndisks>1&&mx>=wx+4&&mx<wx+50&&my>=bary&&my<bary+20)?1:0;
    int nn = (s->ndisks>1&&mx>=wx+cw-62&&mx<wx+cw&&my>=bary&&my<bary+20)?1:0;
    if(np!=s->hov_prev||nn!=s->hov_next){ s->hov_prev=np; s->hov_next=nn; changed=1; }
    (void)changed;
    if(changed) pm_draw(s);
}

/* ── Public entry ─────────────────────────────────────────────────────────── */
int app_open_partmgr(void)
{
    int n = wm_window_count();
    wm_window_t *win = wm_open("Disk Manager", 80+n*16, 60+n*16, PM_W, PM_H, 0);
    if(!win) return -1;

    g_pm.win = win;
    g_pm.disk_idx = 0;
    g_pm.install_target = -1;
    g_pm.hov_prev = g_pm.hov_next = 0;
    g_pm.hov_new  = g_pm.hov_fmt  = g_pm.hov_inst = 0;
    g_pm.ndisks = ata_disk_count();
    ata_get_disk(0, &g_pm.disk);
    parse_disk(&g_pm);

    win->userdata  = &g_pm;
    win->on_click  = pm_click;
    win->on_hover  = pm_hover;
    pm_draw(&g_pm);

    serial_puts("[App] Disk Manager opened.\n");
    return win->id;
}
