/* kernel/setup/wz_sound.c — PAGE 5: Sound */
#include "wizard_internal.h"

#define SND_ROW_H  44
#define SND_MAX     4

typedef struct {
    int lx, out_y, vol_y, in_y, mic_y, vbar_w;
    sound_dev_t outs[SND_MAX]; int nout, out_sel;
    sound_dev_t ins[SND_MAX];  int nin,  in_sel;
    int vol, muted, mic_vol;
} snd_state_t;

static void snd_draw_out_row(snd_state_t *st, int i, int s){
    int lx=st->lx, out_y=st->out_y;
    int ry=out_y+i*SND_ROW_H;
    uint32_t bg =s?C_CARD_SEL_BG :C_INPUT_BG;
    uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
    gfx_fill_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bg);
    gfx_draw_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bdr);
    if(s) grad_h(lx,ry+2+(SND_ROW_H-4-22)/2,4,22,C_ACCENT,C_ACCENT2);
    uint32_t ic=s?C_ACCENT:C_T3;
    wz_icon_at(lx+20, ry+SND_ROW_H/2, icon_vol_high, ic, 0xFF000000u);
    wz_text(lx+38,ry+(SND_ROW_H-wz_glyphh(13))/2,st->outs[i].name,
            s?C_T1:C_T2,bg,13);
    if(s){
        int bw=wz_strw("Active",12)+14;
        gfx_fill_rect_rounded(lx+USE_W-bw-8,ry+(SND_ROW_H-18)/2,bw,18,R_BADGE,C_ACCENT);
        wz_textc(lx+USE_W-bw/2-8,ry+(SND_ROW_H-wz_glyphh(12))/2,
                 "Active",C_BTN_FG,C_ACCENT,12);
    }
}

static void snd_draw_in_row(snd_state_t *st, int i, int s){
    int lx=st->lx, in_y=st->in_y;
    int ry=in_y+i*SND_ROW_H;
    uint32_t bg =s?C_CARD_SEL_BG :C_INPUT_BG;
    uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
    gfx_fill_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bg);
    gfx_draw_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bdr);
    if(s) grad_h(lx,ry+2+(SND_ROW_H-4-22)/2,4,22,C_ACCENT,C_ACCENT2);
    uint32_t ic=s?C_ACCENT:C_T3;
    wz_icon_at(lx+20, ry+SND_ROW_H/2, icon_mic, ic, 0xFF000000u);
    wz_text(lx+38,ry+(SND_ROW_H-wz_glyphh(13))/2,st->ins[i].name,
            s?C_T1:C_T2,bg,13);
    if(s){
        int bw=wz_strw("Active",12)+14;
        gfx_fill_rect_rounded(lx+USE_W-bw-8,ry+(SND_ROW_H-18)/2,bw,18,R_BADGE,C_ACCENT);
        wz_textc(lx+USE_W-bw/2-8,ry+(SND_ROW_H-wz_glyphh(12))/2,
                 "Active",C_BTN_FG,C_ACCENT,12);
    }
}

static void snd_draw_vol_sec(snd_state_t *st){
    int lx=st->lx, vol_y=st->vol_y, in_y=st->in_y, mic_y=st->mic_y;
    int vbar_w=st->vbar_w, vol=st->vol, muted=st->muted;
    int mic_vol=st->mic_vol, nin=st->nin, in_sel=st->in_sel;
    /* ── Output volume ── */
    gfx_fill_rect(lx,vol_y-20,USE_W,100,C_PANEL);
    wz_text(lx,vol_y-18,"Master Volume",C_T2,C_PANEL,12);
    draw_vol_bar(lx,vol_y,vbar_w,vol,muted);
    char vb[8]; wz_itoa(vol,vb); wz_strcat(vb,"%");
    wz_text(lx+vbar_w+10,vol_y-4,vb,C_T1,C_PANEL,13);
    int mw=wz_strw(muted?"Muted":"On",12)+20;
    uint32_t mc=muted?C_VOL_MUTE:C_BTN_SEC_BG;
    gfx_fill_rect_rounded(lx+USE_W-mw,vol_y-8,mw,24,R_BADGE,mc);
    wz_textc(lx+USE_W-mw/2,vol_y-8+(24-wz_glyphh(12))/2,
             muted?"Muted":"On",muted?C_BTN_FG:C_BTN_SEC_FG,mc,12);
    /* ── Microphone input ── */
    int clear_h=nin*SND_ROW_H+80;
    gfx_fill_rect(lx,in_y-24,USE_W,clear_h,C_PANEL);
    wz_icon_at(lx+10, in_y-12, icon_mic, C_T2, 0xFF000000u);
    wz_text(lx+24,in_y-20,"Microphone Input",C_T2,C_PANEL,12);
    if(nin==0){
        wz_text(lx,in_y+4,"No input devices found.",C_T3,C_PANEL,12);
    } else {
        for(int i=0;i<nin;i++) snd_draw_in_row(st,i,i==in_sel);
    }
    /* ── Input gain slider ── */
    wz_text(lx,mic_y-18,"Input Gain",C_T2,C_PANEL,12);
    draw_vol_bar(lx,mic_y,vbar_w,mic_vol,0);
    char mb[8]; wz_itoa(mic_vol,mb); wz_strcat(mb,"%");
    wz_text(lx+vbar_w+10,mic_y-4,mb,C_T1,C_PANEL,13);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 5 — Sound
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_sound(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0,prev_btn=0;
    while(kbd_poll()!=-1){}

    snd_state_t st;
    st.lx    = g_cont_x+PAD;
    st.out_y = g_cont_y+84;

    st.nout=sound_enum_outputs(st.outs,SND_MAX);
    if(st.nout<0)st.nout=0;
    st.out_sel=0;
    for(int i=0;i<st.nout;i++) if(st.outs[i].is_default){st.out_sel=i;break;}

    st.nin=sound_enum_inputs(st.ins,SND_MAX);
    if(st.nin<0)st.nin=0;
    st.in_sel=0;
    for(int i=0;i<st.nin;i++) if(st.ins[i].is_default){st.in_sel=i;break;}

    st.vol     = sound_get_volume();
    st.muted   = sound_get_mute();
    st.mic_vol = sound_get_mic_volume();

    st.vol_y  = st.out_y+(st.nout>0?st.nout*SND_ROW_H:28)+32;
    st.in_y   = st.vol_y+56;
    st.mic_y  = st.in_y+(st.nin>0?st.nin*SND_ROW_H:28)+10;
    st.vbar_w = USE_W-60;

    int vol_drag=0, mic_drag=0;

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header(loc(S_WZ_SND_TITLE),loc(S_WZ_SND_SUB));
    wz_text(st.lx,st.out_y-18,"Audio Output",C_T2,C_PANEL,12);
    if(st.nout==0){
        wz_text(st.lx,st.out_y+4,"No audio adapter found.",C_T3,C_PANEL,12);
    } else {
        for(int i=0;i<st.nout;i++) snd_draw_out_row(&st,i,i==st.out_sel);
    }
    snd_draw_vol_sec(&st);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();

        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            g_wz_config.sound_vol=st.vol;
            g_wz_config.sound_mute=st.muted;
            return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        /* Volume drag */
        if(vol_drag&&cur_btn){
            int nv=(mx-st.lx)*100/st.vbar_w;
            if(nv<0)nv=0; if(nv>100)nv=100;
            if(nv!=st.vol){st.vol=nv;sound_set_volume(st.vol);snd_draw_vol_sec(&st);}
        }
        /* Mic gain drag */
        if(mic_drag&&cur_btn){
            int nv=(mx-st.lx)*100/st.vbar_w;
            if(nv<0)nv=0; if(nv>100)nv=100;
            if(nv!=st.mic_vol){st.mic_vol=nv;sound_set_mic_volume(st.mic_vol);snd_draw_vol_sec(&st);}
        }
        if(!cur_btn){vol_drag=0;mic_drag=0;}

        if(clicked){
            /* Output device rows */
            for(int i=0;i<st.nout;i++){
                int ry=st.out_y+i*SND_ROW_H;
                if(mx>=st.lx&&mx<st.lx+USE_W&&my>=ry&&my<ry+SND_ROW_H){
                    if(i!=st.out_sel){
                        int old=st.out_sel; st.out_sel=i;
                        snd_draw_out_row(&st,old,0); snd_draw_out_row(&st,i,1);
                        sound_set_output(st.outs[i].id);
                    }
                    break;
                }
            }
            /* Vol bar click */
            if(mx>=st.lx&&mx<st.lx+st.vbar_w&&my>=st.vol_y-8&&my<st.vol_y+20){
                int nv=(mx-st.lx)*100/st.vbar_w;
                if(nv<0)nv=0; if(nv>100)nv=100;
                st.vol=nv; vol_drag=1; sound_set_volume(st.vol); snd_draw_vol_sec(&st);
            }
            /* Mute toggle */
            int mw=wz_strw(st.muted?"Muted":"On",12)+20;
            if(mx>=st.lx+USE_W-mw&&mx<st.lx+USE_W&&my>=st.vol_y-8&&my<st.vol_y+16){
                st.muted=!st.muted; sound_set_mute(st.muted); snd_draw_vol_sec(&st);
            }
            /* Input device rows */
            for(int i=0;i<st.nin;i++){
                int ry=st.in_y+i*SND_ROW_H;
                if(mx>=st.lx&&mx<st.lx+USE_W&&my>=ry&&my<ry+SND_ROW_H){
                    if(i!=st.in_sel){
                        int old=st.in_sel; st.in_sel=i;
                        snd_draw_in_row(&st,old,0); snd_draw_in_row(&st,i,1);
                        sound_set_input(st.ins[i].id);
                    }
                    break;
                }
            }
            /* Mic gain slider click */
            if(mx>=st.lx&&mx<st.lx+st.vbar_w&&my>=st.mic_y-8&&my<st.mic_y+20){
                int nv=(mx-st.lx)*100/st.vbar_w;
                if(nv<0)nv=0; if(nv>100)nv=100;
                st.mic_vol=nv; mic_drag=1; sound_set_mic_volume(st.mic_vol); snd_draw_vol_sec(&st);
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                g_wz_config.sound_vol=st.vol;
                g_wz_config.sound_mute=st.muted;
                return 1;
            }
            else if(c=='+'||c==0x48){if(st.vol<100){st.vol+=5;sound_set_volume(st.vol);snd_draw_vol_sec(&st);}}
            else if(c=='-'||c==0x50){if(st.vol>0) {st.vol-=5;sound_set_volume(st.vol);snd_draw_vol_sec(&st);}}
            else if(c=='m'||c=='M'){st.muted=!st.muted;sound_set_mute(st.muted);snd_draw_vol_sec(&st);}
        }
        taskbar_tick();
        wz_pause();
    }
}
