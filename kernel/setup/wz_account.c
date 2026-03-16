/* kernel/setup/wz_account.c — PAGE 2: Account, PAGE 3: Keyboard */
#include "wizard_internal.h"

/* ── Keyboard layout data ── */
static const struct{const char *id,*name,*sample,*region;}g_kbd_layouts[4]={
    {"us","US QWERTY","@#$%","English (US)"},
    {"hu","HU QWERTZ","ouoo","Hungarian (HU)"},
    {"de","DE QWERTZ","aouz","Deutsch (DE)"},
    {"fr","FR AZERTY","eaee","French (FR)"},
};

/* ── draw_kbd_card — lifted from nested, recomputes layout from globals ── */
static void draw_kbd_card(int i, int s){
    int cw2=(USE_W-10)/2, ch2=90;
    int grid_x=g_cont_x+PAD, grid_y=g_cont_y+90, gap2=10;
    int cx2=grid_x+(i&1)*(cw2+gap2);
    int cy2=grid_y+(i>>1)*(ch2+12);
    uint32_t bg =s?C_CARD_SEL_BG:C_INPUT_BG;
    uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
    gfx_fill_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bg);
    gfx_draw_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bdr);
    if(s){
        grad_h(cx2,cy2+12,4,ch2-24,C_ACCENT,C_ACCENT2);
        gfx_fill_ellipse(cx2+cw2-16,cy2+16,11,11,C_ACCENT);
        for(int k=0;k<3;k++) gfx_fill_rect(cx2+cw2-20+k,cy2+16+k-1,1,2,C_BTN_FG);
        for(int k=0;k<5;k++) gfx_fill_rect(cx2+cw2-17+k,cy2+16+1-k,1,2,C_BTN_FG);
    }
    uint32_t ic=s?C_ACCENT:C_T3;
    wz_icon_at(cx2+16, cy2+18, icon_kbd, ic, 0xFF000000u);
    int nx=cx2+34, ny=cy2+8;
    wz_text(nx,ny,g_kbd_layouts[i].name,C_T1,bg,13);
    wz_text(nx,ny+wz_glyphh(13)+5,g_kbd_layouts[i].sample,s?C_ACCENT:C_T2,bg,12);
    wz_text(nx,ny+wz_glyphh(13)+5+wz_glyphh(12)+4,g_kbd_layouts[i].region,C_T3,bg,11);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 2 — Account
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_account(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0;
    while(kbd_poll()!=-1){}
    int prev_btn=(int)(mouse_get_buttons()&1);

    int field_x=g_cont_x+PAD, field_w=USE_W, field_h=44;
    int uy=g_cont_y+130, py2=uy+field_h+36;

    inp_t uname={{field_x,uy,field_w,field_h},"",0,1,0,"pl. alice",0};
    inp_t passw={{field_x,py2,field_w,field_h},"",0,0,1,"Leave empty to skip",0};
    wz_scopy(uname.buf,g_wz_config.username,64);
    uname.len=wz_slen(uname.buf);
    uname.cur=uname.len;

    int last_blink=-1;
    char errmsg[64]="";

    #define REDRAW_ACCOUNT() do{ \
        gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL); \
        draw_page_header(loc(S_WZ_ACCT_TITLE),loc(S_WZ_ACCT_SUB)); \
        wz_text(field_x,uy-18,loc(S_WZ_ACCT_USER),C_T2,C_PANEL,12); \
        inp_draw(&uname); \
        if(errmsg[0]) wz_text(field_x,uy+field_h+6,errmsg,C_ERR,C_PANEL,12); \
        wz_text(field_x,py2-18,loc(S_WZ_ACCT_PASS),C_T2,C_PANEL,12); \
        inp_draw(&passw); \
        btn_draw(&bnext,hn); btn_draw(&bback,hb); \
    }while(0)

    REDRAW_ACCOUNT();

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        if(clicked&&btn_hov(&bnext,mx,my)){
            if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
            else{taskbar_close_popup();wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        /* cursor shape */
        gfx_cursor_set_shape((hit(&uname.r,mx,my)||hit(&passw.r,mx,my))
                             ?GFX_CURSOR_TEXT:GFX_CURSOR_ARROW);

        /* blink redraw */
        {int b=wz_blink_on();
        if(b!=last_blink){last_blink=b;
            if(uname.focused) inp_draw(&uname);
            if(passw.focused) inp_draw(&passw);
        }}

        if(clicked){
            if(hit(&uname.r,mx,my)){
                uname.focused=1;passw.focused=0;
                /* click-to-position cursor */
                {int tx=uname.r.x+14,best=0,bestd=99999;
                for(int k=0;k<=uname.len;k++){
                    char tmp[128];int j=0;
                    while(j<k){tmp[j]=uname.buf[j];j++;}tmp[j]=0;
                    int px=tx+wz_strw(tmp,14);
                    int d=px-mx; if(d<0)d=-d;
                    if(d<bestd){bestd=d;best=k;}
                }uname.cur=best;}
                inp_draw(&uname);inp_draw(&passw);
            }
            if(hit(&passw.r,mx,my)){
                passw.focused=1;uname.focused=0;
                passw.cur=passw.len;
                inp_draw(&uname);inp_draw(&passw);
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                if(uname.focused){
                    if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
                    else{passw.focused=1;uname.focused=0;inp_draw(&uname);inp_draw(&passw);}
                } else {
                    if(uname.len>0){taskbar_close_popup();wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
                }
            } else if(c=='\t'){
                uname.focused=!uname.focused;passw.focused=!passw.focused;
                inp_draw(&uname);inp_draw(&passw);
            } else {
                if(uname.focused){errmsg[0]=0;inp_feed(&uname,c);inp_draw(&uname);}
                else              {inp_feed(&passw,c);inp_draw(&passw);}
            }
        }
        taskbar_tick();
        wz_pause();
    }
    #undef REDRAW_ACCOUNT
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 3 — Keyboard layout
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_keyboard(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0;
    while(kbd_poll()!=-1){}
    int prev_btn=(int)(mouse_get_buttons()&1);

    int sel=0;
    for(int i=0;i<4;i++) if(wz_streq(g_wz_config.kbd_layout,g_kbd_layouts[i].id)){sel=i;break;}

    int cw2=(USE_W-10)/2, ch2=90;
    int grid_x=g_cont_x+PAD, grid_y=g_cont_y+90, gap2=10;

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header(loc(S_WZ_KBD_TITLE),loc(S_WZ_KBD_SUB));
    for(int i=0;i<4;i++) draw_kbd_card(i,i==sel);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);
            kbd_set_layout(g_kbd_layouts[sel].id); return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            for(int i=0;i<4;i++){
                int ccx=grid_x+(i&1)*(cw2+gap2);
                int ccy=grid_y+(i>>1)*(ch2+12);
                if(mx>=ccx&&mx<ccx+cw2&&my>=ccy&&my<ccy+ch2){
                    if(sel!=i){int old=sel;sel=i;draw_kbd_card(old,0);draw_kbd_card(sel,1);}
                    break;
                }
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);
                kbd_set_layout(g_kbd_layouts[sel].id); return 1;
            }
        }
        taskbar_tick();
        wz_pause();
    }
}
