/* kernel/setup/wz_welcome.c — PAGE 0: Welcome, PAGE 1: Language */
#include "wizard_internal.h"

/* ── Language data ── */
#define LANG_COUNT_WZ 15
static const struct{const char *code,*native,*english,*kbd;}g_langs[LANG_COUNT_WZ]={
    {"en","English",    "English (US)",    "us"},
    {"hu","Magyar",     "Hungarian",       "hu"},
    {"de","Deutsch",    "German",          "de"},
    {"fr","Francais",   "French",          "fr"},
    {"es","Espanol",    "Spanish",         "us"},
    {"it","Italiano",   "Italian",         "us"},
    {"pt","Portugues",  "Portuguese",      "us"},
    {"pl","Polski",     "Polish",          "de"},
    {"nl","Nederlands", "Dutch",           "us"},
    {"sv","Svenska",    "Swedish",         "us"},
    {"cs","Cestina",    "Czech",           "de"},
    {"ro","Romana",     "Romanian",        "us"},
    {"tr","Turkce",     "Turkish",         "us"},
    {"fi","Suomi",      "Finnish",         "us"},
    {"no","Norsk",      "Norwegian",       "us"},
};

/* ── draw_lang_card — grid_pos = visual slot (0-based), lang_i = data index ── */
static void draw_lang_card(int grid_pos, int lang_i, int s, int grid_y_base){
    int cols=3, gap2=10, ch2=72;
    int cw2=(USE_W-(cols-1)*gap2)/cols;
    int grid_x=g_cont_x+PAD;
    int col=grid_pos%cols, row=grid_pos/cols;
    int cx2=grid_x+col*(cw2+gap2);
    int cy2=grid_y_base+row*(ch2+10);
    uint32_t bg =s?C_CARD_SEL_BG:C_INPUT_BG;
    uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
    gfx_fill_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bg);
    gfx_draw_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bdr);
    if(s){
        grad_h(cx2,cy2+10,4,ch2-20,C_ACCENT,C_ACCENT2);
        gfx_fill_ellipse(cx2+cw2-14,cy2+14,10,10,C_ACCENT);
        for(int k=0;k<3;k++) gfx_fill_rect(cx2+cw2-18+k,cy2+14+k-1,1,2,C_BTN_FG);
        for(int k=0;k<5;k++) gfx_fill_rect(cx2+cw2-15+k,cy2+14+1-k,1,2,C_BTN_FG);
    }
    int bw2=wz_strw(g_langs[lang_i].code,11)+10;
    uint32_t bbg=s?C_ACCENT:C_BORDER;
    uint32_t bfg=s?C_BTN_FG:C_T2;
    gfx_fill_rect_rounded(cx2+10,cy2+10,bw2,18,R_BADGE,bbg);
    wz_textc(cx2+10+bw2/2,cy2+10+(18-wz_glyphh(11))/2,g_langs[lang_i].code,bfg,bbg,11);
    int ny=cy2+34;
    wz_text(cx2+10,ny,g_langs[lang_i].native,C_T1,bg,13);
    wz_text(cx2+10,ny+wz_glyphh(13)+4,g_langs[lang_i].english,s?C_ACCENT:C_T3,bg,11);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 0 — Welcome
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_welcome(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    int hn=0;
    while(kbd_poll()!=-1){}
    int prev_btn=(int)(mouse_get_buttons()&1);

    int lx=g_cont_x+PAD;
    int ly=g_cont_y+32+wz_glyphh(22)+10+4+8+wz_glyphh(13)+20;
    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header("Welcome to OcarinaOs",
                     "Let's set up your system in a few simple steps.");
    int gh14=wz_glyphh(14);

    static const char *items[]={
        "Create a user account",
        "Select keyboard layout",
        "Set date and time",
        "Configure audio",
    };
    for(int i=0;i<4;i++){
        int by2=ly+gh14/2;
        gfx_fill_ellipse(lx+5,by2,5,5,C_ACCENT);
        gfx_fill_ellipse(lx+5,by2,2,2,C_ACCENT2);
        wz_text(lx+16,ly,items[i],C_T2,C_PANEL,14);
        ly+=gh14+12;
    }
    ly+=16;
    int cw=USE_W, line_h=wz_glyphh(12), ch=line_h*3+32;
    gfx_fill_rect_rounded(lx,ly,cw,ch,R_CARD_SM,0xEFF8FE);
    gfx_draw_rect_rounded(lx,ly,cw,ch,R_CARD_SM,0xB3DFF7);
    gfx_fill_rect_rounded(lx,ly,3,ch,R_CARD_SM,C_ACCENT);
    int ity=ly+12;
    wz_icon_at(lx+22, ity+line_h/2, icon_wifi, C_ACCENT, 0xFF000000u);
    wz_text(lx+38,ity,"Wi-Fi  \xb7  Bluetooth  \xb7  LAN  available in the tray",
            C_ACCENT,0xEFF8FE,12);
    wz_text(lx+14,ity+line_h+5,
            "Click the tray icons at the bottom of the screen to change",
            C_T2,0xEFF8FE,12);
    wz_text(lx+14,ity+line_h*2+8,"network and audio settings at any time.",C_T2,0xEFF8FE,12);
    btn_draw(&bnext,0);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        if(clicked&&btn_hov(&bnext,mx,my)){taskbar_close_popup();return 1;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());
        int nhn=btn_hov(&bnext,mx,my);
        if(nhn!=hn){hn=nhn;btn_draw(&bnext,hn);}
        int c=kbd_poll();
        if(c!=-1){taskbar_handle_key(c);if(c=='\r'||c=='\n'){taskbar_close_popup();return 1;}}
        taskbar_tick();
        wz_pause();
    }
}

/* ── build filtered list of visible language indices ── */
static int lang_build_vis(const char *srch, int srch_len, int *vis){
    int n=0;
    for(int i=0;i<LANG_COUNT_WZ;i++){
        if(srch_len==0){vis[n++]=i;continue;}
        /* prefix-match native, english, or code */
        const char *fields[3]={g_langs[i].native,g_langs[i].english,g_langs[i].code};
        int found=0;
        for(int fi=0;fi<3&&!found;fi++){
            const char *hay=fields[fi]; int ok=1;
            for(int k=0;k<srch_len;k++){
                char a=hay[k], b=srch[k];
                if(!a){ok=0;break;}
                if(a>='A'&&a<='Z') a=(char)(a+32);
                if(b>='A'&&b<='Z') b=(char)(b+32);
                if(a!=b){ok=0;break;}
            }
            if(ok) found=1;
        }
        if(found) vis[n++]=i;
    }
    return n;
}

/* ── draw the search bar ── */
static void lang_draw_search(int sx, int sy, int sw, int sh,
                              const char *buf, int len, int foc){
    uint32_t sbg=foc?C_PANEL:C_INPUT_BG;
    uint32_t sbd=foc?C_ACCENT:C_BORDER;
    gfx_fill_rect_rounded(sx,sy,sw,sh,R_INP,sbg);
    gfx_draw_rect_rounded(sx,sy,sw,sh,R_INP,sbd);
    if(foc) gfx_draw_rect_rounded(sx-1,sy-1,sw+2,sh+2,R_INP+1,C_ACCENT_GLOW);
    int ty=sy+(sh-wz_glyphh(13))/2;
    /* search icon */
    gfx_draw_ellipse(sx+20,sy+sh/2,7,7,C_T3);
    gfx_fill_rect(sx+25,sy+sh/2+4,5,2,C_T3);
    if(len==0) wz_text(sx+36,ty,"Search language...",C_T3,sbg,13);
    else        wz_text(sx+36,ty,buf,C_T1,sbg,13);
    if(foc&&len>0){
        int cw2=wz_strw(buf,13);
        gfx_fill_rect(sx+36+cw2,sy+6,2,sh-12,C_ACCENT);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 1 — Language
 * ═══════════════════════════════════════════════════════════════════════════ */
int page_language(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0;
    while(kbd_poll()!=-1){}
    int prev_btn=(int)(mouse_get_buttons()&1);

    int sel=0;
    for(int i=0;i<LANG_COUNT_WZ;i++) if(wz_streq(g_wz_config.language,g_langs[i].code)){sel=i;break;}

    /* search state */
    char srch[32]=""; int srch_len=0;

    /* layout */
    int cols=3, gap2=10, ch2=72;
    int cw2=(USE_W-(cols-1)*gap2)/cols;
    int grid_x=g_cont_x+PAD;
    int srch_lbl_y = g_cont_y+100; /* "Language" label */
    int srch_y     = srch_lbl_y+18; /* search bar */
    int srch_h     = 40;
    int grid_y     = srch_y+srch_h+16;

    /* visible list */
    int vis[LANG_COUNT_WZ], nvis=0;
    nvis=lang_build_vis(srch,srch_len,vis);

    /* find sel position in vis */
    int sel_vis=-1;
    for(int i=0;i<nvis;i++) if(vis[i]==sel){sel_vis=i;break;}

    #define LANG_REDRAW() do{ \
        gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL); \
        draw_page_header("Language","Choose your preferred display language."); \
        wz_text(grid_x,srch_lbl_y,"Language",C_T2,C_PANEL,12); \
        lang_draw_search(grid_x,srch_y,USE_W,srch_h,srch,srch_len,1); \
        for(int _i=0;_i<nvis&&_i<9;_i++) \
            draw_lang_card(_i,vis[_i],_i==sel_vis,grid_y); \
        btn_draw(&bnext,hn); btn_draw(&bback,hb); \
    }while(0)

    LANG_REDRAW();

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            if(sel_vis>=0){
                wz_scopy(g_wz_config.language,g_langs[vis[sel_vis]].code,16);
                wz_scopy(g_wz_config.kbd_layout,g_langs[vis[sel_vis]].kbd,8);
            } else {
                wz_scopy(g_wz_config.language,g_langs[sel].code,16);
                wz_scopy(g_wz_config.kbd_layout,g_langs[sel].kbd,8);
            }
            locale_set_code(g_wz_config.language);
            return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            for(int vi=0;vi<nvis&&vi<9;vi++){
                int ccol=vi%cols, crow=vi/cols;
                int ccx=grid_x+ccol*(cw2+gap2);
                int ccy=grid_y+crow*(ch2+10);
                if(mx>=ccx&&mx<ccx+cw2&&my>=ccy&&my<ccy+ch2){
                    if(sel_vis!=vi){sel_vis=vi; sel=vis[vi]; LANG_REDRAW();}
                    break;
                }
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                if(sel_vis>=0){
                    wz_scopy(g_wz_config.language,g_langs[vis[sel_vis]].code,16);
                    wz_scopy(g_wz_config.kbd_layout,g_langs[vis[sel_vis]].kbd,8);
                } else {
                    wz_scopy(g_wz_config.language,g_langs[sel].code,16);
                    wz_scopy(g_wz_config.kbd_layout,g_langs[sel].kbd,8);
                }
                locale_set_code(g_wz_config.language);
                return 1;
            } else if(c=='\b'){
                if(srch_len>0){
                    srch_len--; srch[srch_len]=0;
                    nvis=lang_build_vis(srch,srch_len,vis);
                    sel_vis=-1;
                    for(int i=0;i<nvis;i++) if(vis[i]==sel){sel_vis=i;break;}
                    LANG_REDRAW();
                }
            } else if(c>=' '&&c<127&&srch_len<31){
                srch[srch_len++]=(char)c; srch[srch_len]=0;
                nvis=lang_build_vis(srch,srch_len,vis);
                sel_vis=-1;
                for(int i=0;i<nvis;i++) if(vis[i]==sel){sel_vis=i;break;}
                if(sel_vis<0&&nvis>0){sel_vis=0; sel=vis[0];}
                LANG_REDRAW();
            }
        }
        taskbar_tick();
        wz_pause();
    }
    #undef LANG_REDRAW
}
