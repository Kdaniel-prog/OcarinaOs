/* kernel/setup/wz_done.c — Config save + PAGE 7: Done */
#include "wizard_internal.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * Config save
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wz_save_config(void){
    /* Determine write target:
     *   - If user selected a partition, use part_lba + offset on that disk.
     *   - Otherwise fall back to disk 0 LBA 1 (raw config sector). */
    int   target_disk;
    uint32_t target_lba;

    if(g_wz_config.disk_idx >= 0 && g_wz_config.part_lba != 0){
        target_disk = g_wz_config.disk_idx;
        target_lba  = g_wz_config.part_lba + OCARINA_CFG_LBA_OFFSET;
    } else if(ata_disk_count() > 0){
        target_disk = 0;
        target_lba  = 1;   /* reserved raw config sector */
        serial_puts("[CFG] No partition selected — saving to disk 0 LBA 1.\n");
    } else {
        serial_puts("[CFG] No disk available — config not saved.\n");
        return;
    }

    static ocarina_cfg_t cfg;
    for(int i=0;i<(int)sizeof(cfg);i++) ((uint8_t*)&cfg)[i]=0;

    cfg.magic   = OCARINA_CFG_MAGIC;
    cfg.version = OCARINA_CFG_VERSION;

    wz_scopy(cfg.language,   g_wz_config.language,   16);
    wz_scopy(cfg.kbd_layout, g_wz_config.kbd_layout,  8);

    { int ka[4]; int kn=0, kd=0;
      taskbar_get_kbd_layouts(ka, &kn, &kd);
      for(int i=0;i<4;i++) cfg.kb_active[i]=(int32_t)ka[i];
      cfg.kb_nactive=(int32_t)kn; cfg.kb_default=(int32_t)kd; }

    wz_scopy(cfg.username, g_wz_config.username, 64);

    cfg.year   = g_wz_config.year;
    cfg.month  = g_wz_config.month;
    cfg.day    = g_wz_config.day;
    cfg.hour   = g_wz_config.hour;
    cfg.minute = g_wz_config.minute;

    cfg.sound_vol  = g_wz_config.sound_vol;
    cfg.sound_mute = g_wz_config.sound_mute;

    cfg.disk_idx = g_wz_config.disk_idx;
    cfg.part_idx = g_wz_config.part_idx;
    cfg.part_lba = g_wz_config.part_lba;

    cfg.checksum = ocarina_cfg_checksum(&cfg);

    int r = ata_write(target_disk, target_lba, 1, &cfg);
    if(r == 0)
        serial_puts("[CFG] Config saved.\n");
    else
        serial_puts("[CFG] ata_write failed — config NOT saved.\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 7 — Done
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_done(void){
    int sbw=wz_strw(loc(S_START),13)+40;
    btn_t bstart={{BTN_NEXT_X-(sbw-BTN_NEXT_W),BTN_NEXT_Y,sbw,BTN_H},
                   "Start OcarinaOs",1};
    bstart.label=loc(S_START);
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bback.label=loc(S_BACK);
    int hs=0,hb=0;
    while(kbd_poll()!=-1){}
    int prev_btn=(int)(mouse_get_buttons()&1);

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);

    /* success ring */
    int cx=g_cont_x+g_cont_w/2, iy=g_cont_y+28;
    gfx_fill_ellipse(cx,iy+30,32,32,C_OK_BG);
    gfx_draw_ellipse(cx,iy+30,32,32,C_OK);
    for(int t=0;t<2;t++){
        for(int k=0;k<8;k++)  gfx_fill_rect(cx-10+k+t,iy+30+5-k,1,2,C_OK);
        for(int k=0;k<14;k++) gfx_fill_rect(cx-3 +k+t,iy+30+5-k,1,2,C_OK);
    }
    wz_textc(cx,iy+70,loc(S_WZ_DONE_TITLE),C_T1,C_PANEL,20);
    wz_textc(cx,iy+96,loc(S_WZ_DONE_SUB),C_T2,C_PANEL,13);

    /* summary card */
    int scx=g_cont_x+PAD, scy=iy+116, scw=USE_W, row_h=32;
    int nrows=5, sch=nrows*row_h+12;
    gfx_fill_rect_rounded(scx,scy,scw,sch,R_CARD,C_INPUT_BG);
    gfx_draw_rect_rounded(scx,scy,scw,sch,R_CARD,C_BORDER);

    char datebuf[32]="";
    char yb[8],mb2[4],db[4];
    wz_itoa(g_wz_config.year,yb); wz_itoa2(g_wz_config.month,mb2); wz_itoa2(g_wz_config.day,db);
    wz_strcat(datebuf,yb); wz_strcat(datebuf,"-"); wz_strcat(datebuf,mb2);
    wz_strcat(datebuf,"-"); wz_strcat(datebuf,db);

    char timebuf[8]="";
    char hb2[4],minb[4];
    wz_itoa2(g_wz_config.hour,hb2); wz_itoa2(g_wz_config.minute,minb);
    wz_strcat(timebuf,hb2); wz_strcat(timebuf,":"); wz_strcat(timebuf,minb);

    char volbuf[12]="";
    if(g_wz_config.sound_mute) wz_scopy(volbuf,"Muted",12);
    else{ wz_itoa(g_wz_config.sound_vol,volbuf); wz_strcat(volbuf,"%"); }

    const char *keys[5]={"User","Keyboard","Date","Time","Volume"};
    const char *vals[5]={g_wz_config.username,g_wz_config.kbd_layout,datebuf,timebuf,volbuf};

    for(int i=0;i<nrows;i++){
        int ry=scy+6+i*row_h;
        if(i>0) gfx_fill_rect(scx+12,ry-1,scw-24,1,C_BORDER);
        wz_text(scx+16,ry+(row_h-wz_glyphh(11))/2,keys[i],C_T3,C_INPUT_BG,11);
        wz_text(scx+130,ry+(row_h-wz_glyphh(13))/2,vals[i],C_T1,C_INPUT_BG,13);
    }

    btn_draw(&bstart,hs); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        if(clicked&&btn_hov(&bstart,mx,my)){
            taskbar_close_popup();
            g_wz_config.completed=1;
            wz_save_config();
            return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhs=btn_hov(&bstart,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhs!=hs||nhb!=hb){hs=nhs;hb=nhb;btn_draw(&bstart,hs);btn_draw(&bback,hb);}

        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                g_wz_config.completed=1;
                wz_save_config();
                return 1;
            }
        }
        taskbar_tick();
        wz_pause();
    }
}
