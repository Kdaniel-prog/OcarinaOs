/*
 * kernel/desktop/partmgr.c — OcarinaOs Disk & Partition Manager
 */

#include "partmgr.h"
#include "../wm/wm.h"
#include "../gui/surface.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "display/fb.h"
#include "platform/serial.h"
#include "storage/ata.h"
#include "input/kbd.h"
#include <stdint.h>
#include <stddef.h>

extern volatile uint64_t tick_count;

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
#define PM_W  600
#define PM_H  400

/* ── MBR partition entry ─────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint8_t  status;
    uint8_t  chs_start[3];
    uint8_t  type;
    uint8_t  chs_end[3];
    uint32_t lba_start;
    uint32_t lba_count;
} mbr_part_t;

/* ── GPT structures ──────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint64_t signature;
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

typedef struct __attribute__((packed)) {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t start_lba;
    uint64_t end_lba;
    uint64_t attrs;
    uint16_t name[36];
} gpt_part_t;

#define GPT_MAGIC  0x5452415020494645ULL

/* ── Parsed partition info ───────────────────────────────────────────────── */
#define MAX_PARTS 16
typedef struct {
    int      valid;
    uint64_t start_lba;
    uint64_t end_lba;
    uint64_t size_lba;
    uint8_t  type_byte;
    char     type_name[24];
    int      is_gpt;
    int      mbr_slot;   /* MBR table index (0-3), -1 for GPT */
} part_info_t;

/* ── Per-window state ────────────────────────────────────────────────────── */
typedef struct {
    wm_window_t *win;
    int          disk_idx;
    ata_disk_t   disk;
    int          ndisks;
    int          is_gpt;
    int          nparts;
    part_info_t  parts[MAX_PARTS];
    int          sel_part;
    int          install_target;
    int          hov_prev, hov_next, hov_new, hov_fmt, hov_inst, hov_reset;
    /* create dialog */
    int          create_mode;
    char         size_str[16];
    int          size_len;
    int          size_cur;
    int          hov_ok, hov_cancel;
    /* status message */
    char         msg[64];
    uint32_t     msg_color;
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

/* Always show GB for >= 1 GB, else MB */
static void pm_size_str(uint64_t sectors, char *buf){
    uint64_t mb = sectors / 2048;
    if(mb >= 1024){
        uint64_t gb = mb/1024, frac = (mb%1024)*10/1024;
        char gs[12],fs[4]; int i=0,j=0;
        pm_itoa(gb,gs); pm_itoa(frac,fs);
        while(gs[i]) buf[j++]=gs[i++];
        buf[j++]='.'; i=0; while(fs[i]) buf[j++]=fs[i++];
        buf[j++]='G'; buf[j++]='B'; buf[j]='\0';
    } else {
        char ms[12]; int i=0,j=0; pm_itoa(mb,ms);
        while(ms[i]) buf[j++]=ms[i++];
        buf[j++]='M'; buf[j++]='B'; buf[j]='\0';
    }
}

/* "4.5" GB string → sectors */
static uint64_t pm_parse_gb(const char *s){
    uint64_t whole=0; uint32_t frac=0,fdiv=1; int dot=0;
    for(int i=0;s[i];i++){
        if(s[i]>='0'&&s[i]<='9'){
            if(!dot) whole=whole*10+(uint64_t)(s[i]-'0');
            else{ frac=frac*10+(uint32_t)(s[i]-'0'); fdiv*=10; }
        } else if(s[i]=='.'&&!dot) dot=1;
    }
    uint64_t mib=whole*1024+(uint64_t)frac*1024/fdiv;
    return mib*2048;
}

static const char *mbr_type_name(uint8_t t){
    switch(t){
    case 0x01: return "FAT12";
    case 0x04: return "FAT16 <32M";
    case 0x05: return "Extended";
    case 0x06: return "FAT16";
    case 0x07: return "NTFS/exFAT";
    case 0x0B: return "FAT32 CHS";
    case 0x0C: return "FAT32 LBA";
    case 0x0E: return "FAT16 LBA";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux ext4";
    case 0x8E: return "Linux LVM";
    case 0xEE: return "GPT prot.";
    case 0xEF: return "EFI System";
    case 0xFD: return "Linux RAID";
    default:   return "Unknown";
    }
}

/* ── Disk parsing ─────────────────────────────────────────────────────────── */
static void parse_disk(pm_state_t *s){
    s->nparts=0; s->is_gpt=0; s->sel_part=-1;
    if(!s->disk.present) return;

    uint8_t sector[512];
    if(ata_read(s->disk_idx,0,1,sector)!=0) return;
    if(sector[510]!=0x55||sector[511]!=0xAAu) return;

    mbr_part_t *tbl=(mbr_part_t *)(sector+446);
    int has_gpt=0;
    for(int i=0;i<4;i++) if(tbl[i].type==0xEE) has_gpt=1;

    if(has_gpt){
        uint8_t gpt_sec[512];
        if(ata_read(s->disk_idx,1,1,gpt_sec)==0){
            gpt_header_t *gh=(gpt_header_t *)gpt_sec;
            if(gh->signature==GPT_MAGIC){
                s->is_gpt=1;
                uint8_t parray[512*4];
                if(ata_read(s->disk_idx,(uint32_t)gh->part_array_lba,4,parray)==0){
                    uint32_t max_e=gh->num_parts; if(max_e>MAX_PARTS) max_e=MAX_PARTS;
                    uint32_t esize=gh->part_entry_size; if(!esize||esize>256) esize=128;
                    for(uint32_t e=0;e<max_e&&s->nparts<MAX_PARTS;e++){
                        gpt_part_t *pe=(gpt_part_t *)(parray+e*esize);
                        int empty=1; for(int b=0;b<16;b++) if(pe->type_guid[b]){empty=0;break;}
                        if(empty) continue;
                        part_info_t *pi=&s->parts[s->nparts++];
                        pi->valid=1; pi->is_gpt=1; pi->mbr_slot=-1;
                        pi->start_lba=pe->start_lba; pi->end_lba=pe->end_lba;
                        pi->size_lba=pe->end_lba-pe->start_lba+1; pi->type_byte=0;
                        int ni=0;
                        for(int c2=0;c2<23&&pe->name[c2];c2++)
                            pi->type_name[ni++]=(char)(pe->name[c2]&0x7F);
                        pi->type_name[ni]='\0';
                        if(!ni) pm_scopy(pi->type_name,"GPT Partition",24);
                    }
                }
            }
        }
    }

    if(!s->is_gpt){
        for(int i=0;i<4;i++){
            if(tbl[i].type==0||tbl[i].lba_count==0) continue;
            if(s->nparts>=MAX_PARTS) break;
            part_info_t *pi=&s->parts[s->nparts++];
            pi->valid=1; pi->is_gpt=0; pi->mbr_slot=i;
            pi->start_lba=tbl[i].lba_start; pi->size_lba=tbl[i].lba_count;
            pi->end_lba=pi->start_lba+pi->size_lba-1;
            pi->type_byte=tbl[i].type;
            pm_scopy(pi->type_name,mbr_type_name(tbl[i].type),24);
        }
    }
}

/* ── Surface-aware draw helper ───────────────────────────────────────────── */
#define FONT_SZ  11
#define TBH  20
#define TBR  18
#define BROW_H 28

static void pm_push(pm_state_t *s){
    wm_window_t *w=s->win;
    if(w&&w->surface)
        gfx_push_target(w->surface->pixels,w->x,w->y,w->w,w->h);
}
static void pm_pop(pm_state_t *s){
    wm_window_t *w=s->win;
    gfx_pop_target();
    if(w&&w->surface) surface_mark_dirty(w->surface);
}

static void pm_str(int x, int y, const char *str, uint32_t fg, uint32_t bg){
    font_atlas_draw_str(x, y, str, fg, bg, FONT_SZ);
}
static int pm_sw(const char *str){ return font_atlas_str_w(str, FONT_SZ); }
static int pm_fh(void){ int h=font_atlas_glyph_h(FONT_SZ); return h>0?h:13; }

/* ── Drawing ─────────────────────────────────────────────────────────────── */
static void pm_draw(void *ud){
    pm_state_t *s=(pm_state_t *)ud;
    wm_window_t *w=s->win; if(!w) return;

    pm_push(s);

    int wx=w->x+4, wy=w->y+WM_TITLEBAR_H+2;
    int cw=w->w-8, ch=w->h-WM_TITLEBAR_H-4;
    int fh=pm_fh();

    gfx_fill_rect(wx,wy,cw,ch,PM_BG);

    /* ── Disk selector bar ── */
    int bary=wy+2;
    gfx_fill_rect(wx,bary,cw,22,PM_BG2);
    gfx_fill_rect(wx,bary+22,cw,1,PM_BORDER);

    if(s->ndisks>1){
        pm_str(wx+6,bary+(22-fh)/2,"< Prev",s->hov_prev?PM_ACCENT:PM_DIM,PM_BG2);
        pm_str(wx+cw-pm_sw("Next >")-6,bary+(22-fh)/2,"Next >",s->hov_next?PM_ACCENT:PM_DIM,PM_BG2);
    }
    char dinfo[80]; int di=0;
    if(s->disk.present){
        const char *pf=(s->disk_idx==1)?"Disk 1: ":"Disk 0: ";
        while(pf[di]){dinfo[di]=pf[di];di++;}
        int mi=0; while(s->disk.model[mi]&&di<60) dinfo[di++]=s->disk.model[mi++];
        dinfo[di++]=' '; dinfo[di++]='(';
        char sz[16]; pm_size_str(s->disk.lba48_sectors?s->disk.lba48_sectors:s->disk.lba28_sectors,sz);
        int si=0; while(sz[si]&&di<76) dinfo[di++]=sz[si++];
        dinfo[di++]=')'; dinfo[di]='\0';
    } else {
        const char *nd="No disk detected";
        while(nd[di]){dinfo[di]=nd[di];di++;} dinfo[di]='\0';
    }
    pm_str(wx+(s->ndisks>1?pm_sw("< Prev")+14:8),bary+(22-fh)/2,dinfo,PM_FG,PM_BG2);

    int ry=bary+26;
    if(!s->disk.present){
        pm_str(wx+8,ry+8,"No ATA disk found.",PM_DIM,PM_BG);
        pm_str(wx+8,ry+8+fh+4,"Run QEMU with:  -drive file=disk.img,format=raw,if=ide",PM_DIM,PM_BG);
        pm_pop(s); return;
    }

    /* ── Partition table header ── */
    uint32_t thdr=s->is_gpt?PM_ACCENT:PM_YELLOW;
    pm_str(wx+6,ry+3,s->is_gpt?"GPT":"MBR",thdr,PM_BG);
    pm_str(wx+54,ry+3,"Start LBA",PM_DIM,PM_BG);
    pm_str(wx+170,ry+3,"End LBA",PM_DIM,PM_BG);
    pm_str(wx+270,ry+3,"Size",PM_DIM,PM_BG);
    pm_str(wx+340,ry+3,"Type",PM_DIM,PM_BG);
    gfx_fill_rect(wx,ry+TBH-1,cw,1,PM_BORDER);
    ry+=TBH;

    if(s->nparts==0){
        pm_str(wx+8,ry+4,"No partitions.  Use Create to add one.",PM_DIM,PM_BG);
        ry+=TBR+4;
    } else {
        for(int i=0;i<s->nparts&&i<10;i++){
            part_info_t *pi=&s->parts[i];
            int sel=(i==s->sel_part), inst=(i==s->install_target);
            uint32_t rbg=sel?0x0D2236:PM_BG, rfg=sel?0x7DD3FC:PM_FG;
            gfx_fill_rect(wx,ry,cw,TBR,rbg);
            if(sel) gfx_fill_rect(wx,ry,3,TBR,PM_ACCENT);
            char nb[4]; nb[0]='p'; nb[1]='0'+(char)(i+1); nb[2]='\0';
            pm_str(wx+6,ry+(TBR-fh)/2,nb,sel?PM_ACCENT:PM_DIM,rbg);
            char sl[16]; pm_itoa(pi->start_lba,sl); pm_str(wx+54,ry+(TBR-fh)/2,sl,rfg,rbg);
            char el[16]; pm_itoa(pi->end_lba,el);   pm_str(wx+170,ry+(TBR-fh)/2,el,rfg,rbg);
            char sz[16]; pm_size_str(pi->size_lba,sz); pm_str(wx+270,ry+(TBR-fh)/2,sz,rfg,rbg);
            pm_str(wx+340,ry+(TBR-fh)/2,pi->type_name,inst?PM_GREEN:rfg,rbg);
            if(inst) pm_str(wx+cw-pm_sw("[TARGET]")-4,ry+(TBR-fh)/2,"[TARGET]",PM_GREEN,rbg);
            gfx_fill_rect(wx+4,ry+TBR-1,cw-8,1,PM_BORDER);
            ry+=TBR;
        }
    }

    /* ── Status message ── */
    if(s->msg[0]){
        pm_str(wx+8, ry+2, s->msg, s->msg_color, PM_BG);
        ry += fh+6;
    }

    /* ── Bottom button bar ── */
    int bby=w->y+w->h-BROW_H-4;
    gfx_fill_rect(wx,bby-1,cw,1,PM_BORDER);
    gfx_fill_rect(wx,bby,cw,BROW_H+4,PM_BG2);

    struct { const char *lbl; int *hov; uint32_t col; } btns[]={
        {"Create", &s->hov_new,  PM_ACCENT},
        {"Format", &s->hov_fmt,  PM_YELLOW},
        {"Install",&s->hov_inst, PM_GREEN },
        {"Reset",  &s->hov_reset,PM_RED   },
    };
    int bx=wx+8;
    for(int b=0;b<4;b++){
        int bw=pm_sw(btns[b].lbl)+20;
        uint32_t bbg=*btns[b].hov?btns[b].col:PM_BG;
        uint32_t bfg=*btns[b].hov?0xFFFFFF:btns[b].col;
        gfx_fill_rect_rounded(bx,bby+4,bw,BROW_H-6,4,bbg);
        gfx_draw_rect_rounded(bx,bby+4,bw,BROW_H-6,4,btns[b].col);
        pm_str(bx+(bw-pm_sw(btns[b].lbl))/2,bby+4+(BROW_H-6-fh)/2,btns[b].lbl,bfg,bbg);
        bx+=bw+8;
    }
    if(!s->create_mode&&s->sel_part<0)
        pm_str(bx+6,bby+4+(BROW_H-6-fh)/2,"Select a partition above",PM_DIM,PM_BG2);

    /* ── Create partition dialog ── */
    if(s->create_mode){
        int dy=wy+ch/2;
        gfx_fill_rect(wx,dy,cw,ch/2,0x080D14);
        gfx_fill_rect(wx,dy,cw,2,PM_ACCENT);

        pm_str(wx+8,dy+6,"Create New Partition",PM_ACCENT,0x080D14);

        uint64_t dsec=s->disk.lba48_sectors?s->disk.lba48_sectors:s->disk.lba28_sectors;
        uint64_t used=0; for(int i=0;i<s->nparts;i++) used+=s->parts[i].size_lba;
        uint64_t avail=dsec>used?dsec-used:0;
        char av[16]; pm_size_str(avail,av);
        char avmsg[48]; int ai=0; const char *ap="Available: ";
        while(ap[ai]){avmsg[ai]=ap[ai];ai++;} int bi=0;
        while(av[bi]) avmsg[ai++]=av[bi++]; avmsg[ai]='\0';
        pm_str(wx+8,dy+6+fh+4,avmsg,PM_DIM,0x080D14);

        /* Size input row */
        int ily=dy+6+fh*2+10;
        pm_str(wx+8,ily+(18-fh)/2,"Size (GB):",PM_FG,0x080D14);

        int box=wx+8+pm_sw("Size (GB):")+8, bow=130, boh=18;
        gfx_fill_rect(box,ily,bow,boh,0x0D1E30);
        gfx_draw_rect(box,ily,bow,boh,PM_ACCENT);
        pm_str(box+5,ily+(boh-fh)/2,s->size_str,0xE8F4FF,0x0D1E30);
        /* cursor at size_cur using variable-width font */
        {
            char pre[16]; int pi2=0;
            while(pi2<s->size_cur){pre[pi2]=s->size_str[pi2];pi2++;} pre[pi2]=0;
            int cx2=box+5+font_atlas_str_w(pre,FONT_SZ);
            gfx_fill_rect(cx2,ily+2,2,boh-4,0x58A6FF);
        }

        /* Live GB → size feedback */
        if(s->size_len>0){
            uint64_t sec2=pm_parse_gb(s->size_str);
            char fb2[16]; pm_size_str(sec2,fb2);
            char eq[32]; eq[0]='='; eq[1]=' '; int ei=2; int fj=0;
            while(fb2[fj]) eq[ei++]=fb2[fj++]; eq[ei]='\0';
            pm_str(box+bow+6,ily+(boh-fh)/2,eq,PM_DIM,0x080D14);
        }

        /* Create / Cancel buttons */
        int bty=ily+boh+8, btw=pm_sw("Create")+16, bth=20;
        int okx2=wx+8, cax2=okx2+btw+8;
        uint32_t okbg=s->hov_ok?PM_GREEN:0x080D14;
        uint32_t cabg=s->hov_cancel?PM_RED:0x080D14;
        gfx_fill_rect_rounded(okx2,bty,btw,bth,4,okbg);
        gfx_draw_rect_rounded(okx2,bty,btw,bth,4,PM_GREEN);
        pm_str(okx2+(btw-pm_sw("Create"))/2,bty+(bth-fh)/2,"Create",s->hov_ok?0xFFFFFF:PM_GREEN,okbg);
        int cw2=pm_sw("Cancel")+16;
        gfx_fill_rect_rounded(cax2,bty,cw2,bth,4,cabg);
        gfx_draw_rect_rounded(cax2,bty,cw2,bth,4,PM_RED);
        pm_str(cax2+(cw2-pm_sw("Cancel"))/2,bty+(bth-fh)/2,"Cancel",s->hov_cancel?0xFFFFFF:PM_RED,cabg);
    }

    pm_pop(s);
}

/* ── MBR write helpers ───────────────────────────────────────────────────── */
static int mbr_erase_partition(pm_state_t *s, int mbr_slot){
    if(s->is_gpt) return -1;
    uint8_t sec[512];
    if(ata_read(s->disk_idx,0,1,sec)!=0) return -1;
    if(sec[510]!=0x55||sec[511]!=0xAAu) return -1;
    int off=446+mbr_slot*16;
    for(int i=0;i<16;i++) sec[off+i]=0;
    return ata_write(s->disk_idx,0,1,sec);
}

static int mbr_create_partition(pm_state_t *s, uint64_t sectors){
    if(s->is_gpt) return -1;
    uint8_t sec[512];
    if(ata_read(s->disk_idx,0,1,sec)!=0) return -1;
    if(sec[510]!=0x55||sec[511]!=0xAAu){
        /* Write fresh MBR signature */
        for(int i=0;i<446;i++) sec[i]=0;
        sec[510]=0x55; sec[511]=0xAA;
    }
    mbr_part_t *tbl=(mbr_part_t *)(sec+446);
    /* Find free slot */
    int slot=-1;
    for(int i=0;i<4;i++) if(tbl[i].type==0&&tbl[i].lba_count==0){slot=i;break;}
    if(slot<0) return -2; /* table full */
    /* Find start LBA: after last partition or at 2048 */
    uint32_t start=2048;
    for(int i=0;i<4;i++){
        if(tbl[i].lba_count==0) continue;
        uint32_t end=tbl[i].lba_start+tbl[i].lba_count;
        if(end>start) start=end;
    }
    uint32_t count=(uint32_t)(sectors>0xFFFFFFFFULL?0xFFFFFFFFULL:sectors);
    tbl[slot].status   = 0x00;
    tbl[slot].type     = 0x83; /* Linux ext4 */
    tbl[slot].lba_start= start;
    tbl[slot].lba_count= count;
    /* CHS left as zero — LBA-only */
    return ata_write(s->disk_idx,0,1,sec);
}

static int mbr_reset_table(pm_state_t *s){
    uint8_t sec[512];
    if(ata_read(s->disk_idx,0,1,sec)!=0) return -1;
    for(int i=446;i<510;i++) sec[i]=0;
    if(sec[510]!=0x55) { sec[510]=0x55; sec[511]=0xAA; }
    return ata_write(s->disk_idx,0,1,sec);
}

/* ── Click handler ─────────────────────────────────────────────────────── */
static void pm_click(void *ud, int mx, int my, int btn){
    if(btn!=1) return;
    pm_state_t *s=(pm_state_t *)ud;
    wm_window_t *w=s->win; if(!w) return;

    int wx=w->x+4, wy=w->y+WM_TITLEBAR_H+2;
    int cw=w->w-8, fh=pm_fh();

    /* Create dialog clicks */
    if(s->create_mode){
        int dy=wy+(w->h-WM_TITLEBAR_H-4)/2;
        int ily=dy+6+fh*2+10, boh=18;
        int bty=ily+boh+8, btw=pm_sw("Create")+16, bth=20;
        int okx2=wx+8, cax2=okx2+btw+8, cw2=pm_sw("Cancel")+16;
        if(mx>=okx2&&mx<okx2+btw&&my>=bty&&my<bty+bth&&s->size_len>0){
            uint64_t sec2=pm_parse_gb(s->size_str);
            int r=mbr_create_partition(s,sec2);
            s->create_mode=0;
            if(r==0){ pm_scopy(s->msg,"Partition created.",24); s->msg_color=PM_GREEN; }
            else if(r==-2){ pm_scopy(s->msg,"Partition table full (max 4).",40); s->msg_color=PM_YELLOW; }
            else { pm_scopy(s->msg,"Write failed.",20); s->msg_color=PM_RED; }
            parse_disk(s); pm_draw(s); return;
        }
        if(mx>=cax2&&mx<cax2+cw2&&my>=bty&&my<bty+bth){
            s->create_mode=0; pm_draw(s); return;
        }
        /* Click in size input box — position cursor */
        int box=wx+8+pm_sw("Size (GB):")+8, boxy=ily, bow=130;
        if(mx>=box&&mx<box+bow&&my>=boxy&&my<boxy+18){
            int rel=mx-(box+5); s->size_cur=0;
            for(int i=1;i<=s->size_len;i++){
                char tmp[16]; for(int j=0;j<i;j++) tmp[j]=s->size_str[j]; tmp[i]=0;
                if(font_atlas_str_w(tmp,FONT_SZ)>rel) break;
                s->size_cur=i;
            }
            pm_draw(s);
        }
        return;
    }

    /* Disk nav */
    int bary=wy+2;
    if(s->ndisks>1){
        if(mx>=wx+4&&mx<wx+pm_sw("< Prev")+10&&my>=bary&&my<bary+22){
            if(s->disk_idx>0){s->disk_idx--;ata_get_disk(s->disk_idx,&s->disk);parse_disk(s);pm_draw(s);}
            return;
        }
        if(mx>=wx+cw-pm_sw("Next >")-10&&mx<wx+cw&&my>=bary&&my<bary+22){
            if(s->disk_idx<s->ndisks-1){s->disk_idx++;ata_get_disk(s->disk_idx,&s->disk);parse_disk(s);pm_draw(s);}
            return;
        }
    }

    /* Partition rows */
    int ry=bary+26+TBH;
    for(int i=0;i<s->nparts&&i<10;i++){
        if(mx>=wx&&mx<wx+cw&&my>=ry&&my<ry+TBR){
            s->sel_part=(s->sel_part==i)?-1:i;
            s->msg[0]='\0'; pm_draw(s); return;
        }
        ry+=TBR;
    }

    /* Bottom buttons */
    int bby=w->y+w->h-BROW_H-4;
    const char *lbl[4]={"Create","Format","Install","Reset"};
    int bx=wx+8;
    for(int b=0;b<4;b++){
        int bw=pm_sw(lbl[b])+20;
        if(mx>=bx&&mx<bx+bw&&my>=bby+4&&my<bby+BROW_H-2){
            s->msg[0]='\0';
            if(b==0){ /* Create */
                s->create_mode=1; s->size_str[0]='\0'; s->size_len=0; s->size_cur=0;
            } else if(b==1){ /* Format = erase selected partition */
                if(s->sel_part<0){
                    pm_scopy(s->msg,"Select a partition first.",32); s->msg_color=PM_YELLOW;
                } else if(s->parts[s->sel_part].is_gpt){
                    pm_scopy(s->msg,"GPT format not yet supported.",36); s->msg_color=PM_YELLOW;
                } else {
                    int slot=s->parts[s->sel_part].mbr_slot;
                    int r=mbr_erase_partition(s,slot);
                    if(r==0){ pm_scopy(s->msg,"Partition removed.",24); s->msg_color=PM_GREEN; }
                    else     { pm_scopy(s->msg,"Write failed.",20); s->msg_color=PM_RED; }
                    parse_disk(s);
                }
            } else if(b==2){ /* Install target */
                if(s->sel_part>=0){
                    s->install_target=s->sel_part;
                    pm_scopy(s->msg,"Install target set.",24); s->msg_color=PM_GREEN;
                }
            } else if(b==3){ /* Reset table */
                int r=mbr_reset_table(s);
                if(r==0){ pm_scopy(s->msg,"Partition table cleared.",28); s->msg_color=PM_GREEN; }
                else     { pm_scopy(s->msg,"Write failed.",20); s->msg_color=PM_RED; }
                parse_disk(s);
            }
            pm_draw(s); return;
        }
        bx+=bw+8;
    }
}

/* ── Key handler ───────────────────────────────────────────────────────── */
static void pm_key(void *ud, char c){
    pm_state_t *s=(pm_state_t *)ud;
    if(!s->create_mode) return;

    if(c==0x1B){ s->create_mode=0; pm_draw(s); return; }
    if(c=='\r'||c=='\n'){
        if(s->size_len>0){
            uint64_t sec2=pm_parse_gb(s->size_str);
            int r=mbr_create_partition(s,sec2);
            s->create_mode=0;
            if(r==0){ pm_scopy(s->msg,"Partition created.",24); s->msg_color=PM_GREEN; }
            else if(r==-2){ pm_scopy(s->msg,"Partition table full.",28); s->msg_color=PM_YELLOW; }
            else { pm_scopy(s->msg,"Write failed.",20); s->msg_color=PM_RED; }
            parse_disk(s);
        } else { s->create_mode=0; }
        pm_draw(s); return;
    }
    if((uint8_t)c==0x4B){ if(s->size_cur>0){s->size_cur--;pm_draw(s);} return; }
    if((uint8_t)c==0x4D){ if(s->size_cur<s->size_len){s->size_cur++;pm_draw(s);} return; }
    if(c==8||c==127){
        if(s->size_cur>0){
            for(int i=s->size_cur-1;i<s->size_len-1;i++) s->size_str[i]=s->size_str[i+1];
            s->size_len--; s->size_cur--; s->size_str[s->size_len]='\0';
            pm_draw(s);
        }
        {
            static uint64_t bsp_since=0,bsp_last=0;
            if(kbd_key_held(KBD_SC_BACKSPACE)&&s->size_cur>0){
                if(!bsp_since){bsp_since=tick_count;bsp_last=tick_count;}
                uint64_t held=tick_count-bsp_since;
                uint64_t rate=(held>80)?1:(held>40)?3:9999;
                if(tick_count!=bsp_last&&tick_count-bsp_last>=rate){
                    for(int i=s->size_cur-1;i<s->size_len-1;i++) s->size_str[i]=s->size_str[i+1];
                    s->size_len--; s->size_cur--; s->size_str[s->size_len]='\0';
                    bsp_last=tick_count; pm_draw(s);
                }
            } else { bsp_since=0; bsp_last=0; }
        }
        return;
    }
    int has_dot=0; for(int i=0;i<s->size_len;i++) if(s->size_str[i]=='.') has_dot=1;
    if(((c>='0'&&c<='9')||(c=='.'&&!has_dot))&&s->size_len<14){
        for(int i=s->size_len;i>s->size_cur;i--) s->size_str[i]=s->size_str[i-1];
        s->size_str[s->size_cur++]=(char)c; s->size_len++; s->size_str[s->size_len]='\0';
        pm_draw(s);
    }
}

/* ── Hover handler ─────────────────────────────────────────────────────── */
static void pm_hover(void *ud, int mx, int my){
    pm_state_t *s=(pm_state_t *)ud;
    wm_window_t *w=s->win; if(!w) return;
    int wx=w->x+4, fh=pm_fh();
    int bby=w->y+w->h-BROW_H-4;
    int changed=0;

    const char *lbl[4]={"Create","Format","Install","Reset"};
    int *hovs[4]={&s->hov_new,&s->hov_fmt,&s->hov_inst,&s->hov_reset};
    int bx=wx+8;
    for(int b=0;b<4;b++){
        int bw=pm_sw(lbl[b])+20;
        int nh=(mx>=bx&&mx<bx+bw&&my>=bby+4&&my<bby+BROW_H-2)?1:0;
        if(nh!=*hovs[b]){*hovs[b]=nh;changed=1;}
        bx+=bw+8;
    }
    int cw2=w->w-8; int bary=w->y+WM_TITLEBAR_H+2+2;
    if(s->ndisks>1){
        int np=(mx>=wx+4&&mx<wx+pm_sw("< Prev")+10&&my>=bary&&my<bary+22)?1:0;
        int nn=(mx>=wx+cw2-pm_sw("Next >")-10&&mx<wx+cw2&&my>=bary&&my<bary+22)?1:0;
        if(np!=s->hov_prev||nn!=s->hov_next){s->hov_prev=np;s->hov_next=nn;changed=1;}
    }
    if(s->create_mode){
        int dy=w->y+WM_TITLEBAR_H+2+(w->h-WM_TITLEBAR_H-4)/2;
        int ily=dy+6+fh*2+10, boh=18;
        int bty=ily+boh+8, btw=pm_sw("Create")+16, bth=20;
        int okx2=wx+8, cax2=okx2+btw+8, cw3=pm_sw("Cancel")+16;
        int nok=(mx>=okx2&&mx<okx2+btw&&my>=bty&&my<bty+bth)?1:0;
        int nca=(mx>=cax2&&mx<cax2+cw3&&my>=bty&&my<bty+bth)?1:0;
        if(nok!=s->hov_ok||nca!=s->hov_cancel){s->hov_ok=nok;s->hov_cancel=nca;changed=1;}
    }
    (void)changed;
    if(changed) pm_draw(s);
}

/* ── Public entry ─────────────────────────────────────────────────────────── */
int app_open_partmgr(void){
    int n=wm_window_count();
    wm_window_t *win=wm_open("Disk Manager",80+n*16,60+n*16,PM_W,PM_H,0);
    if(!win) return -1;

    g_pm.win=win; g_pm.disk_idx=0; g_pm.install_target=-1;
    g_pm.hov_prev=g_pm.hov_next=g_pm.hov_new=g_pm.hov_fmt=g_pm.hov_inst=g_pm.hov_reset=0;
    g_pm.create_mode=0; g_pm.size_str[0]='\0'; g_pm.size_len=0; g_pm.size_cur=0;
    g_pm.msg[0]='\0';
    g_pm.ndisks=ata_disk_count();
    ata_get_disk(0,&g_pm.disk);
    parse_disk(&g_pm);

    win->userdata=&g_pm;
    win->on_click=pm_click;
    win->on_hover=pm_hover;
    win->on_key  =pm_key;
    pm_draw(&g_pm);

    serial_puts("[App] Disk Manager opened.\n");
    return win->id;
}
