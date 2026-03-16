/* kernel/setup/wz_partition.c — PAGE 6: Disk Setup */
#include "wizard_internal.h"

/* ── On-disk structures ── */
typedef struct __attribute__((packed)){
    uint8_t  status, chs_s[3], type, chs_e[3];
    uint32_t lba_start, lba_count;
} wz_mbr_pe_t;

typedef struct __attribute__((packed)){
    uint64_t sig;
    uint32_t rev,hsz,hcrc,res;
    uint64_t my_lba,alt_lba,fst,lst;
    uint8_t  guid[16];
    uint64_t pe_lba;
    uint32_t npe,pes,pcrc;
} wz_gpt_hdr_t;

typedef struct __attribute__((packed)){
    uint8_t  tguid[16],uguid[16];
    uint64_t slba,elba,attr;
    uint16_t name[36];
} wz_gpt_pe_t;

#define WZ_MAX_PARTS   8
#define WZ_MAX_DISKS   4
#define DRV_LETTERS    "CDEFGHIJ"

typedef struct {
    int      valid, is_gpt;
    uint64_t start_lba, size_lba;
    uint8_t  type_byte;
    char     type_name[28];
    char     drive_letter;   /* 'C'-'J', or 0 */
    int      is_system;      /* 1 = marked as system partition */
} wz_pi_t;

/* ── State ── */
typedef struct {
    /* layout */
    int ca_x,ca_y,ca_w,ca_h;
    int toolbar_h;
    int list_x,list_y,list_w,list_h;
    int detail_x,detail_y,detail_w,detail_h;
    int bar_x,bar_y,bar_w,bar_h;
    /* disk data */
    int realdisks;
    ata_disk_t disks[WZ_MAX_DISKS];
    wz_pi_t   parts[WZ_MAX_DISKS][WZ_MAX_PARTS];
    int       nparts[WZ_MAX_DISKS];
    int       sys_disk;    /* which disk is selected as system disk */
    int       sel_disk;
    int       sel_part;
    /* modal: 0=none, 1=format confirm, 2=remove confirm, 3=create partition */
    int modal;
    /* create-partition modal state */
    inp_t new_size;        /* text input: size in MB */
    int   new_type;        /* 0=FAT32(0x0C)  1=NTFS(0x07)  2=ext4(0x83) */
    char  new_err[48];     /* validation error shown in modal */
    /* nav buttons */
    int hn,hb;
    btn_t bnext,bback;
} part_state_t;

/* file-scope sector buffer reused by rescan after create */
static uint8_t g_part_mbr[512];

/* ── Color helpers ── */
static uint32_t wz_part_col(uint8_t t, int gpt){
    if(gpt)   return 0x0EA5E9;
    switch(t){
        case 0x83: return 0x10B981;
        case 0x82: return 0xF59E0B;
        case 0x07: return 0x6366F1;
        case 0x0B: case 0x0C:
        case 0x06: return 0x8B5CF6;
        case 0xEF: return 0xEC4899;
        case 0x00: return 0xCBD5E1;
        default:   return 0xF43F5E;
    }
}

static const char *wz_mbr_type(uint8_t t){
    switch(t){
        case 0x00: return "Empty";
        case 0x05: case 0x0F: return "Extended";
        case 0x06: return "FAT16";
        case 0x07: return "NTFS / exFAT";
        case 0x0B: return "FAT32 CHS";
        case 0x0C: return "FAT32 LBA";
        case 0x82: return "Linux Swap";
        case 0x83: return "Linux ext4";
        case 0xEE: return "GPT Protective";
        case 0xEF: return "EFI System";
        case 0xFD: return "Linux RAID";
        default:   return "Unknown";
    }
}

static void wz_secs_to_str(uint64_t secs, char *buf){
    uint64_t mb=secs/2048;
    if(mb<1024){ char t[8]; wz_itoa((int)mb,t); wz_scopy(buf,t,24); wz_strcat(buf," MB"); }
    else { uint64_t g10=(mb*10)/1024; char t[8]; wz_itoa((int)(g10/10),t);
           wz_scopy(buf,t,24); wz_strcat(buf,"."); t[0]='0'+(char)(g10%10); t[1]=0;
           wz_strcat(buf,t); wz_strcat(buf," GB"); }
}

/* assign drive letters to partitions sequentially */
static void wz_assign_letters(part_state_t *s){
    int letter_idx=0;
    for(int d=0;d<s->realdisks;d++){
        for(int p=0;p<s->nparts[d];p++){
            wz_pi_t *pi=&s->parts[d][p];
            if(pi->type_byte==0xEE||pi->type_byte==0xEF||pi->type_byte==0x82){
                pi->drive_letter=0; /* no letter for swap/EFI/GPT-prot */
            } else if(letter_idx<8){
                pi->drive_letter=DRV_LETTERS[letter_idx++];
            } else pi->drive_letter=0;
        }
    }
}

/* ── Disk list panel (left) ── */
static void part_draw_disk_list(part_state_t *s){
    int x=s->list_x, y=s->list_y, w=s->list_w;
    gfx_fill_rect_rounded(x,y,w,s->list_h,R_CARD,C_PANEL);
    gfx_draw_rect_rounded(x,y,w,s->list_h,R_CARD,C_BORDER);

    wz_text(x+14,y+10,"Disks",C_T2,C_PANEL,12);
    int gy=y+32;
    int row_h=60, row_gap=6;
    for(int d=0;d<s->realdisks;d++){
        int sel=(d==s->sel_disk);
        int sys=(d==s->sys_disk);
        uint32_t cbg=sel?C_CARD_SEL_BG:C_INPUT_BG;
        uint32_t cbdr=sel?C_CARD_SEL_BDR:C_BORDER;
        int rx=x+8, rw=w-16;
        gfx_fill_rect_rounded(rx,gy,rw,row_h,R_CARD_SM,cbg);
        gfx_draw_rect_rounded(rx,gy,rw,row_h,R_CARD_SM,cbdr);
        if(sys){ /* system badge */
            gfx_fill_rect_rounded(rx+rw-56,gy+6,52,18,R_BADGE,0x0EA5E9);
            wz_textc(rx+rw-30,gy+6+(18-wz_glyphh(11))/2,"System",C_BTN_FG,0x0EA5E9,11);
        }
        /* HDD icon (simple) */
        int ix=rx+18, iy=gy+row_h/2;
        gfx_fill_rect_rounded(ix-14,iy-10,28,20,5,sel?0x1A3A5A:0x1A2640);
        gfx_draw_rect_rounded(ix-14,iy-10,28,20,5,0x2D4470);
        gfx_fill_ellipse(ix,iy,5,5,sel?C_ACCENT:0x475569);
        gfx_fill_rect(ix+6,iy-1,8,2,sel?C_ACCENT:0x475569);
        /* text */
        int tx=rx+42, ty2=gy+10;
        /* disk label: Disk 0, Disk 1 ... */
        char dlbl[12]="Disk "; dlbl[5]='0'+(char)d; dlbl[6]=0;
        wz_text(tx,ty2,dlbl,sel?C_ACCENT:C_T1,cbg,13);
        ty2+=wz_glyphh(13)+3;
        char model[20]; wz_scopy(model,s->disks[d].model,19);
        wz_text(tx,ty2,model,C_T3,cbg,11);
        ty2+=wz_glyphh(11)+3;
        uint64_t secs=s->disks[d].lba48_sectors?s->disks[d].lba48_sectors:s->disks[d].lba28_sectors;
        char szs[24]=""; wz_secs_to_str(secs,szs);
        wz_text(tx,ty2,szs,C_T2,cbg,11);
        gy+=row_h+row_gap;
    }
    if(s->realdisks==0){
        wz_textc(x+w/2,y+80,"No disks detected",C_T3,C_PANEL,13);
    }
}

/* ── Partition visual bar (GParted-style) ── */
static void part_draw_bar(part_state_t *s){
    if(s->sel_disk<0||s->realdisks==0) return;
    int bx=s->bar_x,by=s->bar_y,bw=s->bar_w,bh=s->bar_h;
    uint64_t total=s->disks[s->sel_disk].lba48_sectors?
                   s->disks[s->sel_disk].lba48_sectors:
                   s->disks[s->sel_disk].lba28_sectors;
    /* background = unallocated grey */
    gfx_fill_rect_rounded(bx,by,bw,bh,6,0xCBD5E1);
    gfx_draw_rect_rounded(bx,by,bw,bh,6,C_BORDER);
    if(total>0){
        for(int p=0;p<s->nparts[s->sel_disk];p++){
            wz_pi_t *pi=&s->parts[s->sel_disk][p];
            int px=bx+(int)((uint64_t)bw*pi->start_lba/total);
            int pw=(int)((uint64_t)bw*pi->size_lba/total);
            if(pw<3) pw=3;
            if(px+pw>bx+bw) pw=bx+bw-px;
            uint32_t col=wz_part_col(pi->type_byte,pi->is_gpt);
            gfx_fill_rect(px,by,pw,bh,col);
            if(p==s->sel_part)
                gfx_draw_rect(px,by,pw,bh,C_T1);
            /* drive letter label inside bar */
            if(pi->drive_letter&&pw>18){
                char dl[4]; dl[0]=pi->drive_letter; dl[1]=':'; dl[2]=0;
                wz_textc(px+pw/2,by+(bh-wz_glyphh(11))/2,dl,C_BTN_FG,col,11);
            }
        }
    }
    gfx_draw_rect_rounded(bx,by,bw,bh,6,C_BORDER);
}

/* ── Partition list in detail panel ── */
static void part_draw_detail(part_state_t *s){
    int x=s->detail_x,y=s->detail_y,w=s->detail_w;
    gfx_fill_rect_rounded(x,y,w,s->detail_h,R_CARD,C_PANEL);
    gfx_draw_rect_rounded(x,y,w,s->detail_h,R_CARD,C_BORDER);

    if(s->sel_disk<0||s->realdisks==0){
        wz_textc(x+w/2,y+60,"Select a disk",C_T3,C_PANEL,13); return;
    }
    wz_text(x+14,y+10,"Partitions",C_T2,C_PANEL,12);

    /* column headers */
    int hdr_y=y+30;
    gfx_fill_rect(x+8,hdr_y,w-16,18,0xF1F5F9);
    wz_text(x+14,hdr_y+(18-wz_glyphh(11))/2,"Drive",  C_T3,0xF1F5F9,11);
    wz_text(x+70,hdr_y+(18-wz_glyphh(11))/2,"Type",   C_T3,0xF1F5F9,11);
    wz_text(x+180,hdr_y+(18-wz_glyphh(11))/2,"Size",  C_T3,0xF1F5F9,11);
    wz_text(x+240,hdr_y+(18-wz_glyphh(11))/2,"Status",C_T3,0xF1F5F9,11);

    int gy=hdr_y+22, row_h=34, row_gap=3;
    if(s->nparts[s->sel_disk]==0){
        wz_textc(x+w/2,gy+20,"No partitions found",C_T3,C_PANEL,12);
        return;
    }
    for(int p=0;p<s->nparts[s->sel_disk];p++){
        wz_pi_t *pi=&s->parts[s->sel_disk][p];
        int sel=(p==s->sel_part);
        uint32_t rbg=sel?C_CARD_SEL_BG:C_INPUT_BG;
        uint32_t rbdr=sel?C_CARD_SEL_BDR:C_BORDER;
        int rx=x+8, rw=w-16;
        gfx_fill_rect_rounded(rx,gy,rw,row_h,5,rbg);
        gfx_draw_rect_rounded(rx,gy,rw,row_h,5,rbdr);
        /* color swatch */
        uint32_t pcol=wz_part_col(pi->type_byte,pi->is_gpt);
        gfx_fill_rect_rounded(rx+6,gy+(row_h-16)/2,10,16,3,pcol);
        int ty2=gy+(row_h-wz_glyphh(12))/2;
        /* drive letter */
        if(pi->drive_letter){
            char dl[4]; dl[0]=pi->drive_letter; dl[1]=':'; dl[2]=0;
            wz_text(rx+22,ty2,dl,sel?C_ACCENT:C_T1,rbg,12);
        } else {
            wz_text(rx+22,ty2,"—",C_T3,rbg,12);
        }
        wz_text(rx+62,ty2,pi->type_name,sel?C_T1:C_T2,rbg,12);
        char szs[24]=""; wz_secs_to_str(pi->size_lba,szs);
        wz_text(rx+172,ty2,szs,C_T2,rbg,12);
        /* status */
        if(g_wz_config.disk_idx==s->sel_disk&&g_wz_config.part_idx==p){
            gfx_fill_rect_rounded(rx+232,gy+(row_h-18)/2,52,18,R_BADGE,0xD1FAE5);
            wz_textc(rx+258,gy+(row_h-18)/2+(18-wz_glyphh(11))/2,"Target",C_OK,0xD1FAE5,11);
        }
        gy+=row_h+row_gap;
    }
}

/* ── Toolbar: action buttons above the bar ── */
static void part_draw_toolbar(part_state_t *s){
    int tx=s->detail_x, ty=s->ca_y, tw=s->detail_w, th=s->toolbar_h;
    gfx_fill_rect(tx,ty,tw,th,C_PANEL);

    /* disk label */
    if(s->sel_disk>=0&&s->realdisks>0){
        char dlbl[24]="Disk "; dlbl[5]='0'+(char)s->sel_disk; dlbl[6]=':'; dlbl[7]=' ';
        char szs[24]="";
        uint64_t secs=s->disks[s->sel_disk].lba48_sectors?
                      s->disks[s->sel_disk].lba48_sectors:
                      s->disks[s->sel_disk].lba28_sectors;
        wz_secs_to_str(secs,szs);
        wz_strcat(dlbl,szs);
        wz_text(tx,ty+(th-wz_glyphh(13))/2,dlbl,C_T1,C_PANEL,13);
    }

    /* action buttons: Set Target | Format | Set System | New... */
    int bw3=100, bh3=28, bgap=8;
    int bx3=tx+tw-(4*bw3+3*bgap);

    /* Set Target */
    int can_set=(s->sel_disk>=0&&s->sel_part>=0&&s->sel_part<s->nparts[s->sel_disk]);
    uint32_t b1bg=can_set?C_ACCENT:C_BORDER;
    gfx_fill_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,b1bg);
    wz_textc(bx3+bw3/2,ty+(th-bh3)/2+(bh3-wz_glyphh(11))/2,"Set as Target",C_BTN_FG,b1bg,11);
    bx3+=bw3+bgap;

    /* Format */
    uint32_t b2bg=g_wz_config.format_disk?C_ERR:C_BTN_SEC_BG;
    uint32_t b2fg=g_wz_config.format_disk?C_BTN_FG:C_ERR;
    gfx_fill_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,b2bg);
    gfx_draw_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,C_ERR);
    wz_textc(bx3+bw3/2,ty+(th-bh3)/2+(bh3-wz_glyphh(11))/2,
             g_wz_config.format_disk?"Format: ON":"Format Disk",b2fg,b2bg,11);
    bx3+=bw3+bgap;

    /* System disk toggle */
    int is_sys=(s->sel_disk==s->sys_disk&&s->sel_disk>=0);
    uint32_t b3bg=is_sys?0x0EA5E9:C_BTN_SEC_BG;
    uint32_t b3fg=is_sys?C_BTN_FG:C_T2;
    gfx_fill_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,b3bg);
    if(!is_sys) gfx_draw_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,0x0EA5E9);
    wz_textc(bx3+bw3/2,ty+(th-bh3)/2+(bh3-wz_glyphh(11))/2,
             is_sys?"System":"Set System",b3fg,b3bg,11);
    bx3+=bw3+bgap;

    /* New Partition */
    int can_new=(s->sel_disk>=0&&s->nparts[s->sel_disk]<4);
    uint32_t b4bg=can_new?0x10B981:C_BTN_SEC_BG;
    uint32_t b4fg=can_new?C_BTN_FG:C_T3;
    gfx_fill_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,b4bg);
    if(!can_new) gfx_draw_rect_rounded(bx3,ty+(th-bh3)/2,bw3,bh3,6,C_BORDER);
    wz_textc(bx3+bw3/2,ty+(th-bh3)/2+(bh3-wz_glyphh(11))/2,"+ New Part.",b4fg,b4bg,11);
}

/* ── Modal overlays ── */
static void part_draw_modal(part_state_t *s){
    int mw=400, mh=180;
    int mx2=(g_cont_x+g_cont_w-mw)/2, my2=(g_cont_y+g_cont_h-mh)/2;
    (void)s;
    /* shadow */
    gfx_fill_rect_rounded(mx2+4,my2+4,mw,mh,12,0x00000030);
    gfx_fill_rect_rounded(mx2,my2,mw,mh,12,C_PANEL);
    gfx_draw_rect_rounded(mx2,my2,mw,mh,12,C_ERR);
    int ty2=my2+20;
    if(s->modal==1){
        wz_textc(mx2+mw/2,ty2,"Format Disk?",C_ERR,C_PANEL,16);
        ty2+=wz_glyphh(16)+10;
        wz_textc(mx2+mw/2,ty2,"All data on this disk will be permanently erased.",C_T2,C_PANEL,12);
        ty2+=wz_glyphh(12)+6;
        wz_textc(mx2+mw/2,ty2,"This cannot be undone.",C_T2,C_PANEL,12);
    } else {
        wz_textc(mx2+mw/2,ty2,"Remove Disk?",C_ERR,C_PANEL,16);
        ty2+=wz_glyphh(16)+10;
        wz_textc(mx2+mw/2,ty2,"The disk will be excluded from the installation.",C_T2,C_PANEL,12);
    }
    int bw2=130, bh2=36, bgy=my2+mh-bh2-16;
    int b1x=mx2+mw/2-bw2-10, b2x=mx2+mw/2+10;
    gfx_fill_rect_rounded(b1x,bgy,bw2,bh2,6,C_INPUT_BG);
    gfx_draw_rect_rounded(b1x,bgy,bw2,bh2,6,C_BORDER);
    wz_textc(b1x+bw2/2,bgy+(bh2-wz_glyphh(12))/2,"Cancel",C_T2,C_INPUT_BG,12);
    gfx_fill_rect_rounded(b2x,bgy,bw2,bh2,6,C_ERR);
    wz_textc(b2x+bw2/2,bgy+(bh2-wz_glyphh(12))/2,
             s->modal==1?"Yes, Format":"Yes, Remove",C_BTN_FG,C_ERR,12);
}

/* ── Create-partition modal (modal==3) ── */
static void part_draw_create_modal(part_state_t *s){
    int mw=500, mh=280;
    int mdx=(g_cont_x+g_cont_w-mw)/2, mdy=(g_cont_y+g_cont_h-mh)/2;
    /* shadow */
    gfx_fill_rect_rounded(mdx+4,mdy+4,mw,mh,12,0x00000040);
    gfx_fill_rect_rounded(mdx,mdy,mw,mh,12,C_PANEL);
    gfx_draw_rect_rounded(mdx,mdy,mw,mh,12,C_ACCENT);

    int ty2=mdy+16;
    wz_textc(mdx+mw/2,ty2,"New Partition",C_T1,C_PANEL,16);

    /* free space info */
    if(s->sel_disk>=0){
        uint64_t total=s->disks[s->sel_disk].lba48_sectors?
                       s->disks[s->sel_disk].lba48_sectors:
                       s->disks[s->sel_disk].lba28_sectors;
        uint64_t used=0;
        for(int p=0;p<s->nparts[s->sel_disk];p++)
            used+=s->parts[s->sel_disk][p].size_lba;
        uint64_t free_lba = (total>used+63)?(total-used-63):0;
        char fsbuf[32]="Free: "; char szb[24];
        wz_secs_to_str(free_lba,szb); wz_strcat(fsbuf,szb);
        wz_textc(mdx+mw/2,ty2+wz_glyphh(16)+6,fsbuf,C_T2,C_PANEL,12);
    }

    /* size input */
    ty2=mdy+70;
    wz_text(mdx+20,ty2,"Size (MB):",C_T2,C_PANEL,12);
    ty2+=wz_glyphh(12)+6;
    /* position the inp_t rect */
    s->new_size.r=(rect_t){mdx+20,ty2,mw-40,38};
    inp_draw(&s->new_size);
    ty2+=38+12;

    /* filesystem type buttons */
    wz_text(mdx+20,ty2,"Filesystem:",C_T2,C_PANEL,12);
    ty2+=wz_glyphh(12)+6;
    const char *types[3]={"FAT32","NTFS","ext4"};
    uint32_t tcols[3]={0x8B5CF6,0x6366F1,0x10B981};
    int tbw=(mw-40-16)/3, tbh=30, tgap=8;
    for(int i=0;i<3;i++){
        int tbx=mdx+20+i*(tbw+tgap);
        int sel=(s->new_type==i);
        uint32_t tbg=sel?tcols[i]:C_BTN_SEC_BG;
        uint32_t tfg=sel?C_BTN_FG:C_T2;
        gfx_fill_rect_rounded(tbx,ty2,tbw,tbh,6,tbg);
        if(!sel) gfx_draw_rect_rounded(tbx,ty2,tbw,tbh,6,tcols[i]);
        wz_textc(tbx+tbw/2,ty2+(tbh-wz_glyphh(12))/2,types[i],tfg,tbg,12);
    }
    ty2+=tbh+10;

    /* error message */
    if(s->new_err[0])
        wz_textc(mdx+mw/2,ty2,s->new_err,C_ERR,C_PANEL,11);

    /* bottom buttons */
    int bbw=130, bbh=36, bby=mdy+mh-bbh-14;
    int b1x=mdx+mw/2-bbw-10, b2x=mdx+mw/2+10;
    gfx_fill_rect_rounded(b1x,bby,bbw,bbh,6,C_INPUT_BG);
    gfx_draw_rect_rounded(b1x,bby,bbw,bbh,6,C_BORDER);
    wz_textc(b1x+bbw/2,bby+(bbh-wz_glyphh(12))/2,"Cancel",C_T2,C_INPUT_BG,12);
    gfx_fill_rect_rounded(b2x,bby,bbw,bbh,6,0x10B981);
    wz_textc(b2x+bbw/2,bby+(bbh-wz_glyphh(12))/2,"Create",C_BTN_FG,0x10B981,12);
}

/* ── Parse simple integer from null-terminated string ── */
static int64_t part_parse_int(const char *s){
    int64_t v=0; int i=0;
    while(s[i]==' ')i++;
    while(s[i]>='0'&&s[i]<='9'){v=v*10+(s[i]-'0');i++;}
    return v;
}

/* ── Rescan MBR partitions for sel_disk after a write ── */
static void part_rescan(part_state_t *s){
    s->nparts[s->sel_disk]=0;
    if(ata_read(s->sel_disk,0,1,g_part_mbr)!=0) return;
    if(g_part_mbr[510]!=0x55||g_part_mbr[511]!=0xAA) return;
    wz_mbr_pe_t *mpt=(wz_mbr_pe_t*)(g_part_mbr+446);
    for(int p=0;p<4;p++){
        if(mpt[p].type==0||mpt[p].lba_count==0) continue;
        wz_pi_t *pi=&s->parts[s->sel_disk][s->nparts[s->sel_disk]];
        pi->valid=1; pi->is_gpt=0;
        pi->start_lba=mpt[p].lba_start;
        pi->size_lba=mpt[p].lba_count;
        pi->type_byte=mpt[p].type;
        wz_scopy(pi->type_name,wz_mbr_type(mpt[p].type),28);
        s->nparts[s->sel_disk]++;
    }
    wz_assign_letters(s);
}

/* ── Write a new MBR partition, returns 0 on success ── */
static int part_do_create(part_state_t *s){
    if(s->sel_disk<0) return -1;

    /* Parse size in MB */
    int64_t size_mb=part_parse_int(s->new_size.buf);
    if(size_mb<=0){
        wz_scopy(s->new_err,"Enter a size in MB (e.g. 4096).",48); return -1;
    }
    uint32_t size_lba=(uint32_t)(size_mb*2048);

    /* Disk total */
    uint64_t total=s->disks[s->sel_disk].lba48_sectors?
                   s->disks[s->sel_disk].lba48_sectors:
                   s->disks[s->sel_disk].lba28_sectors;
    if(total==0){ wz_scopy(s->new_err,"Disk size unknown.",48); return -1; }

    /* Read or init MBR */
    if(ata_read(s->sel_disk,0,1,g_part_mbr)!=0){
        for(int i=0;i<512;i++) g_part_mbr[i]=0;
    }
    g_part_mbr[510]=0x55; g_part_mbr[511]=0xAA;

    /* Find free slot */
    wz_mbr_pe_t *parts=(wz_mbr_pe_t*)(g_part_mbr+446);
    int slot=-1;
    for(int i=0;i<4;i++) if(parts[i].type==0&&parts[i].lba_count==0){slot=i;break;}
    if(slot<0){ wz_scopy(s->new_err,"MBR full (max 4 primary partitions).",48); return -1; }

    /* Find start LBA after existing partitions */
    uint32_t start_lba=63;
    for(int p=0;p<4;p++){
        if(parts[p].type==0) continue;
        uint32_t end=parts[p].lba_start+parts[p].lba_count;
        if(end>start_lba) start_lba=end;
    }

    /* Check free space */
    if((uint64_t)start_lba+size_lba>total){
        char avail[24]; wz_secs_to_str(total-start_lba,avail);
        char err[48]="Not enough space. Avail: ";
        wz_strcat(err,avail);
        wz_scopy(s->new_err,err,48); return -1;
    }

    /* Partition type byte */
    static const uint8_t type_map[3]={0x0C,0x07,0x83}; /* FAT32/NTFS/ext4 */
    uint8_t ptype=type_map[s->new_type<3?s->new_type:0];

    /* Write MBR entry (LBA mode — CHS fields set to 0xFEFFFF) */
    parts[slot].status    =0x00;
    parts[slot].chs_s[0]  =0xFE; parts[slot].chs_s[1]=0xFF; parts[slot].chs_s[2]=0xFF;
    parts[slot].type      =ptype;
    parts[slot].chs_e[0]  =0xFE; parts[slot].chs_e[1]=0xFF; parts[slot].chs_e[2]=0xFF;
    parts[slot].lba_start =start_lba;
    parts[slot].lba_count =size_lba;

    int r=ata_write(s->sel_disk,0,1,g_part_mbr);
    if(r!=0){ wz_scopy(s->new_err,"Disk write failed.",48); return -1; }

    serial_puts("[Disk] Partition created OK.\n");
    part_rescan(s);
    return 0;
}

static void part_full_redraw(part_state_t *s){
    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header(loc(S_WZ_DISK_TITLE),loc(S_WZ_DISK_SUB));
    part_draw_disk_list(s);
    part_draw_toolbar(s);
    part_draw_bar(s);
    part_draw_detail(s);
    btn_draw(&s->bnext,s->hn); btn_draw(&s->bback,s->hb);
    if(s->modal==1||s->modal==2) part_draw_modal(s);
    if(s->modal==3) part_draw_create_modal(s);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 6 — Disk Setup
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_partition(void){
    part_state_t s;
    for(int i=0;i<(int)sizeof(s);i++) ((uint8_t*)&s)[i]=0;

    s.bnext=(btn_t){{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    s.bback=(btn_t){{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    s.bnext.label=loc(S_CONTINUE); s.bback.label=loc(S_BACK);

    /* layout: left = disk list, right = toolbar+bar+detail */
    s.ca_x=g_cont_x+PAD; s.ca_y=g_cont_y+96;
    s.ca_w=USE_W;         s.ca_h=g_cont_h-96-12;
    s.list_w=s.ca_w*34/100;
    s.list_x=s.ca_x;
    s.list_y=s.ca_y;
    s.list_h=s.ca_h;

    int right_x=s.ca_x+s.list_w+12;
    int right_w=s.ca_w-s.list_w-12;

    s.toolbar_h=40;
    s.detail_x=right_x; s.detail_y=s.ca_y+s.toolbar_h+12+36+12;
    s.detail_w=right_w;
    s.detail_h=s.ca_h-s.toolbar_h-12-36-12;

    s.bar_x=right_x; s.bar_y=s.ca_y+s.toolbar_h+12;
    s.bar_w=right_w; s.bar_h=36;

    /* Scan disks */
    int ndisks=ata_disk_count();
    s.realdisks=0;
    for(int i=0;i<ndisks&&i<WZ_MAX_DISKS;i++){
        if(ata_get_disk(i,&s.disks[s.realdisks])==0&&s.disks[s.realdisks].present)
            s.realdisks++;
    }

    /* Read partition tables */
    static uint8_t sector_buf[512];
    static uint8_t lba1[512];
    static uint8_t gpbuf[512];
    serial_puts("[Disk] scanning disks\n");
    for(int d=0;d<s.realdisks;d++){
        s.nparts[d]=0;
        if(ata_read(d,0,1,sector_buf)!=0) continue;
        int is_gpt=0;
        if(ata_read(d,1,1,lba1)==0){
            wz_gpt_hdr_t *gh=(wz_gpt_hdr_t*)lba1;
            if(gh->sig==0x5452415020494645ULL) is_gpt=1;
        }
        if(is_gpt){
            if(ata_read(d,2,1,gpbuf)==0){
                wz_gpt_pe_t *pe=(wz_gpt_pe_t*)gpbuf;
                int mx2=(int)(512/sizeof(wz_gpt_pe_t));
                if(mx2>WZ_MAX_PARTS) mx2=WZ_MAX_PARTS;
                for(int p=0;p<mx2;p++){
                    int nz=0; for(int b=0;b<16;b++) if(pe[p].tguid[b]){nz=1;break;}
                    if(!nz) continue;
                    wz_pi_t *pi=&s.parts[d][s.nparts[d]];
                    pi->valid=1; pi->is_gpt=1;
                    pi->start_lba=pe[p].slba;
                    pi->size_lba=pe[p].elba-pe[p].slba+1;
                    pi->type_byte=0xEE;
                    wz_scopy(pi->type_name,"GPT Partition",28);
                    s.nparts[d]++;
                }
            }
        } else {
            wz_mbr_pe_t *mpt=(wz_mbr_pe_t*)(sector_buf+446);
            for(int p=0;p<4;p++){
                if(mpt[p].type==0||mpt[p].lba_count==0) continue;
                wz_pi_t *pi=&s.parts[d][s.nparts[d]];
                pi->valid=1; pi->is_gpt=0;
                pi->start_lba=mpt[p].lba_start;
                pi->size_lba=mpt[p].lba_count;
                pi->type_byte=mpt[p].type;
                wz_scopy(pi->type_name,wz_mbr_type(mpt[p].type),28);
                s.nparts[d]++;
            }
        }
    }

    wz_assign_letters(&s);
    serial_puts("[Disk] disk scan done\n");

    s.sel_disk=(g_wz_config.disk_idx>=0&&g_wz_config.disk_idx<s.realdisks)
               ?g_wz_config.disk_idx:(s.realdisks>0?0:-1);
    s.sys_disk=s.sel_disk;
    s.sel_part=g_wz_config.part_idx;
    s.modal=0; s.hn=0; s.hb=0;

    /* Drain mouse button carry-over from previous page */
    {
        int drain=200;
        while((mouse_get_buttons()&1)&&drain-->0){
            taskbar_tick();
            wz_pause();
        }
    }
    int prev_btn=0;

    serial_puts("[Disk] calling part_full_redraw\n");
    part_full_redraw(&s);
    serial_puts("[Disk] redraw done, entering event loop\n");

    /* init create-partition modal input */
    s.new_size=(inp_t){{0,0,0,0},"",0,1,0,"Size in MB (e.g. 4096)",0};
    s.new_type=0;

    /* precompute toolbar button positions (same formula as draw) */
    #define TB_BW 100
    #define TB_BH 28
    #define TB_GAP 8
    #define TB_BTN1_X (s.detail_x+s.detail_w-(4*TB_BW+3*TB_GAP))
    #define TB_BTN2_X (TB_BTN1_X+TB_BW+TB_GAP)
    #define TB_BTN3_X (TB_BTN2_X+TB_BW+TB_GAP)
    #define TB_BTN4_X (TB_BTN3_X+TB_BW+TB_GAP)
    #define TB_BTN_Y  (s.ca_y+(s.toolbar_h-TB_BH)/2)

    for(;;){
        int mx=mouse_get_x(), my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;

        if(s.modal==1||s.modal==2){
            if(clicked){
                int mw=400,mh=180;
                int mdx=(g_cont_x+g_cont_w-mw)/2, mdy=(g_cont_y+g_cont_h-mh)/2;
                int bw2=130,bh2=36,bgy=mdy+mh-bh2-16;
                int b2x=mdx+mw/2+10;
                if(mx>=b2x&&mx<b2x+bw2&&my>=bgy&&my<bgy+bh2){
                    if(s.modal==1){ g_wz_config.format_disk=1; }
                }
                s.modal=0; part_full_redraw(&s);
            }
            taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());
            taskbar_tick(); wz_pause(); continue;
        }

        if(s.modal==3){
            /* create-partition modal */
            int mw=500,mh=280;
            int mdx=(g_cont_x+g_cont_w-mw)/2, mdy=(g_cont_y+g_cont_h-mh)/2;
            int bbw=130,bbh=36,bby=mdy+mh-bbh-14;
            int b1x=mdx+mw/2-bbw-10, b2x=mdx+mw/2+10;

            /* focus input on click inside modal */
            if(clicked&&hit(&s.new_size.r,mx,my)){
                s.new_size.focused=1;
                part_draw_create_modal(&s);
            }

            /* type selector buttons */
            if(clicked){
                int tbw=(mw-40-16)/3, tbh=30, tgap=8;
                int ty_row=mdy+70+wz_glyphh(12)+6+38+12+wz_glyphh(12)+6;
                for(int i=0;i<3;i++){
                    int tbx=mdx+20+i*(tbw+tgap);
                    if(mx>=tbx&&mx<tbx+tbw&&my>=ty_row&&my<ty_row+tbh){
                        s.new_type=i; part_draw_create_modal(&s); break;
                    }
                }
            }

            /* Cancel */
            if(clicked&&mx>=b1x&&mx<b1x+bbw&&my>=bby&&my<bby+bbh){
                s.modal=0; part_full_redraw(&s);
            }
            /* Create */
            if(clicked&&mx>=b2x&&mx<b2x+bbw&&my>=bby&&my<bby+bbh){
                s.new_err[0]=0;
                if(part_do_create(&s)==0){
                    s.modal=0; part_full_redraw(&s);
                } else {
                    part_draw_create_modal(&s);
                }
            }

            /* keyboard in modal */
            {int c=kbd_poll();
            if(c!=-1){
                taskbar_handle_key(c);
                if(c==0x1B){ s.modal=0; part_full_redraw(&s); }
                else if(c=='\r'||c=='\n'){
                    s.new_err[0]=0;
                    if(part_do_create(&s)==0){ s.modal=0; part_full_redraw(&s); }
                    else part_draw_create_modal(&s);
                } else if(s.new_size.focused){
                    inp_feed(&s.new_size,c);
                    part_draw_create_modal(&s);
                }
            }}

            taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());
            taskbar_tick(); wz_pause(); continue;
        }

        if(clicked&&btn_hov(&s.bnext,mx,my)){
            taskbar_close_popup();
            g_wz_config.disk_idx=s.sel_disk;
            g_wz_config.part_idx=s.sel_part;
            if(s.sel_disk>=0&&s.sel_part>=0&&s.sel_part<s.nparts[s.sel_disk])
                g_wz_config.part_lba=s.parts[s.sel_disk][s.sel_part].start_lba;
            return 1;
        }
        if(clicked&&btn_hov(&s.bback,mx,my)){ taskbar_close_popup(); return 0; }
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&s.bnext,mx,my), nhb=btn_hov(&s.bback,mx,my);
        if(nhn!=s.hn||nhb!=s.hb){
            s.hn=nhn; s.hb=nhb;
            btn_draw(&s.bnext,s.hn); btn_draw(&s.bback,s.hb);
        }

        if(clicked){
            /* --- Disk list click --- */
            if(mx>=s.list_x&&mx<s.list_x+s.list_w&&my>=s.list_y&&my<s.list_y+s.list_h){
                int gy=s.list_y+32;
                int rh=60, rg=6;
                for(int d=0;d<s.realdisks;d++){
                    if(my>=gy&&my<gy+rh){
                        if(s.sel_disk!=d){ s.sel_disk=d; s.sel_part=-1; part_full_redraw(&s); }
                        break;
                    }
                    gy+=rh+rg;
                }
            }

            /* --- Toolbar buttons --- */
            if(my>=TB_BTN_Y&&my<TB_BTN_Y+TB_BH){
                /* Set Target */
                if(mx>=TB_BTN1_X&&mx<TB_BTN1_X+TB_BW){
                    int can=(s.sel_disk>=0&&s.sel_part>=0&&s.sel_part<s.nparts[s.sel_disk]);
                    if(can){
                        g_wz_config.disk_idx=s.sel_disk;
                        g_wz_config.part_idx=s.sel_part;
                        g_wz_config.part_lba=s.parts[s.sel_disk][s.sel_part].start_lba;
                        part_full_redraw(&s);
                    }
                }
                /* Format toggle */
                if(mx>=TB_BTN2_X&&mx<TB_BTN2_X+TB_BW){
                    if(g_wz_config.format_disk){ g_wz_config.format_disk=0; part_full_redraw(&s); }
                    else { s.modal=1; part_full_redraw(&s); }
                }
                /* System disk toggle */
                if(mx>=TB_BTN3_X&&mx<TB_BTN3_X+TB_BW){
                    if(s.sel_disk>=0){ s.sys_disk=s.sel_disk; part_full_redraw(&s); }
                }
                /* New partition */
                if(mx>=TB_BTN4_X&&mx<TB_BTN4_X+TB_BW){
                    int can=(s.sel_disk>=0&&s.nparts[s.sel_disk]<4);
                    if(can){
                        s.new_size.buf[0]=0; s.new_size.len=0; s.new_size.cur=0;
                        s.new_size.focused=1;
                        s.new_err[0]=0; s.new_type=0;
                        s.modal=3; part_full_redraw(&s);
                    }
                }
            }

            /* --- GParted bar click --- */
            if(s.sel_disk>=0&&my>=s.bar_y&&my<s.bar_y+s.bar_h){
                uint64_t total=s.disks[s.sel_disk].lba48_sectors?
                               s.disks[s.sel_disk].lba48_sectors:
                               s.disks[s.sel_disk].lba28_sectors;
                if(total>0){
                    for(int p=0;p<s.nparts[s.sel_disk];p++){
                        wz_pi_t *pi=&s.parts[s.sel_disk][p];
                        int px=s.bar_x+(int)((uint64_t)s.bar_w*pi->start_lba/total);
                        int pw=(int)((uint64_t)s.bar_w*pi->size_lba/total);
                        if(pw<3) pw=3;
                        if(mx>=px&&mx<px+pw){ if(s.sel_part!=p){s.sel_part=p;part_full_redraw(&s);} break; }
                    }
                }
            }

            /* --- Partition list click --- */
            if(s.sel_disk>=0&&mx>=s.detail_x&&mx<s.detail_x+s.detail_w
               &&my>=s.detail_y&&my<s.detail_y+s.detail_h){
                /* header is 30+18=48px, then 22px col header */
                int gy=s.detail_y+30+22;
                int rh=34,rg=3;
                for(int p=0;p<s.nparts[s.sel_disk];p++){
                    if(my>=gy&&my<gy+rh){
                        if(s.sel_part!=p){s.sel_part=p;part_full_redraw(&s);}
                        break;
                    }
                    gy+=rh+rg;
                }
            }
        }

        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                g_wz_config.disk_idx=s.sel_disk;
                g_wz_config.part_idx=s.sel_part;
                if(s.sel_disk>=0&&s.sel_part>=0&&s.sel_part<s.nparts[s.sel_disk])
                    g_wz_config.part_lba=s.parts[s.sel_disk][s.sel_part].start_lba;
                return 1;
            }
            if(c==0x1B&&s.modal){ s.modal=0; part_full_redraw(&s); }
        }
        taskbar_tick();
        wz_pause();
    }
    #undef TB_BW
    #undef TB_BH
    #undef TB_GAP
    #undef TB_BTN1_X
    #undef TB_BTN2_X
    #undef TB_BTN3_X
    #undef TB_BTN4_X
    #undef TB_BTN_Y
}
