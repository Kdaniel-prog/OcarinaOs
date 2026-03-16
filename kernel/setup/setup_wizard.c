/*
 * kernel/setup/setup_wizard.c — Shared utilities and entry point.
 *
 * Contains all shared helper functions plus setup_wizard_run().
 * Individual pages live in wz_welcome.c, wz_account.c, wz_datetime.c,
 * wz_sound.c, wz_partition.c, wz_done.c.
 */
#include "wizard_internal.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * Wizard config (output)
 * ═══════════════════════════════════════════════════════════════════════════ */
wz_config_t g_wz_config = {
    .username   = "",
    .language   = "en",
    .kbd_layout = "us",
    .year=2026,.month=3,.day=14,
    .hour=12,  .minute=0,
    .sound_vol=75,.sound_mute=0,.sound_skip=0,
    .disk_idx=-1,.part_idx=-1,.format_disk=0,
    .completed=0,
};

/* ═══════════════════════════════════════════════════════════════════════════
 * Shared globals
 * ═══════════════════════════════════════════════════════════════════════════ */
int g_sw, g_sh;
int g_cont_x, g_cont_y, g_cont_w, g_cont_h, g_foot_y, g_tb_y;
int g_current_page = 0;

static surface_t *g_wz_surface = NULL;

static inline void wz_push(void) {
    if (g_wz_surface)
        gfx_push_target(g_wz_surface->pixels,
                        g_wz_surface->x, g_wz_surface->y,
                        g_wz_surface->w, g_wz_surface->h);
}
static inline void wz_pop(void) {
    if (g_wz_surface) { gfx_pop_target(); surface_mark_dirty(g_wz_surface); }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * String helpers
 * ═══════════════════════════════════════════════════════════════════════════ */
int  wz_slen(const char *s){int n=0;while(s[n])n++;return n;}
void wz_scopy(char *d,const char *s,int max){int i=0;while(i<max-1&&s[i]){d[i]=s[i];i++;}d[i]=0;}
int  wz_streq(const char *a,const char *b){while(*a&&*b){if(*a!=*b)return 0;a++;b++;}return *a==*b;}
void wz_itoa(int v,char *buf){if(!v){buf[0]='0';buf[1]=0;return;}int i=0;char t[12];while(v){t[i++]='0'+v%10;v/=10;}for(int k=i-1;k>=0;k--)buf[i-1-k]=t[k];buf[i]=0;}
void wz_itoa2(int v,char *buf){buf[0]='0'+(v/10)%10;buf[1]='0'+v%10;buf[2]=0;}
void wz_strcat(char *d,const char *s){int n=wz_slen(d);wz_scopy(d+n,s,128-n);}

/* ═══════════════════════════════════════════════════════════════════════════
 * Font atlas wrappers
 * ═══════════════════════════════════════════════════════════════════════════ */
int  wz_text (int x,int y,const char *s,uint32_t fg,uint32_t bg,int sz){return font_atlas_draw_str(x,y,s,fg,bg,sz);}
void wz_textc(int cx,int y,const char *s,uint32_t fg,uint32_t bg,int sz){int w=font_atlas_str_w(s,sz);font_atlas_draw_str(cx-w/2,y,s,fg,bg,sz);}
int  wz_strw (const char *s,int sz){return font_atlas_str_w(s,sz);}
int  wz_glyphh(int sz){return font_atlas_glyph_h(sz);}

/* ═══════════════════════════════════════════════════════════════════════════
 * Icon draw helper
 * ═══════════════════════════════════════════════════════════════════════════ */
void wz_icon_draw(int x, int y, const uint8_t *mask, uint32_t fg, uint32_t bg)
{
    if(!mask) return;
    uint32_t *buf    = gfx_rt_pixels();
    int        stride = gfx_rt_stride();
    int        ox     = gfx_rt_ox();
    int        oy     = gfx_rt_oy();
    int        bw     = gfx_rt_w();
    int        bh     = gfx_rt_h();
    int transp=(bg==0xFF000000u);
    int fg_r=(int)((fg>>16)&0xFF), fg_g=(int)((fg>>8)&0xFF), fg_b=(int)(fg&0xFF);
    int bg_r=(int)((bg>>16)&0xFF), bg_g=(int)((bg>>8)&0xFF), bg_b=(int)(bg&0xFF);
    for(int row=0;row<TRAY_ICON_SIZE;row++){
        int py=y+row; int ly=py-oy;
        if(ly<0||ly>=bh) continue;
        for(int col=0;col<TRAY_ICON_SIZE;col++){
            int px=x+col; int lx=px-ox;
            if(lx<0||lx>=bw) continue;
            uint32_t a=mask[row*TRAY_ICON_SIZE+col];
            if(a==0){if(!transp)buf[ly*stride+lx]=0xFF000000u|bg;continue;}
            if(a>=254){buf[ly*stride+lx]=0xFF000000u|fg;continue;}
            int dr,dg2,db2;
            if(transp){uint32_t d=buf[ly*stride+lx];dr=(d>>16)&0xFF;dg2=(d>>8)&0xFF;db2=d&0xFF;}
            else{dr=bg_r;dg2=bg_g;db2=bg_b;}
            buf[ly*stride+lx]=0xFF000000u|(uint32_t)(
                ((fg_r*(int)a+dr *(255-(int)a))>>8)<<16|
                ((fg_g*(int)a+dg2*(255-(int)a))>>8)<<8 |
                ((fg_b*(int)a+db2*(255-(int)a))>>8));
        }
    }
}
void wz_icon_at(int cx,int cy,const uint8_t *mask,uint32_t fg,uint32_t bg){
    wz_icon_draw(cx-TRAY_ICON_SIZE/2, cy-TRAY_ICON_SIZE/2, mask, fg, bg);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Hit-test / gradient / button / input
 * ═══════════════════════════════════════════════════════════════════════════ */
int hit(const rect_t *r,int mx,int my){return mx>=r->x&&mx<r->x+r->w&&my>=r->y&&my<r->y+r->h;}

void grad_h(int x,int y,int w,int h,uint32_t c0,uint32_t c1){
    int r0=(c0>>16)&0xFF,g0=(c0>>8)&0xFF,b0=c0&0xFF;
    int r1=(c1>>16)&0xFF,g1=(c1>>8)&0xFF,b1=c1&0xFF;
    for(int i=0;i<w;i++){
        uint32_t c=(uint32_t)(((r0+(r1-r0)*i/(w-1))<<16)|
                              ((g0+(g1-g0)*i/(w-1))<<8)|
                               (b0+(b1-b0)*i/(w-1)));
        gfx_fill_rect(x+i,y,1,h,c);
    }
}

void btn_draw(const btn_t *b,int hov){
    if(b->primary){
        uint32_t c0=hov?0x0284C7:C_ACCENT;
        uint32_t c1=hov?0x4F46E5:C_ACCENT2;
        grad_h(b->r.x,b->r.y,b->r.w,b->r.h,c0,c1);
        int rr=R_BTN;
        gfx_fill_rect(b->r.x,b->r.y,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x,b->r.y+b->r.h-rr,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y+b->r.h-rr,rr,rr,C_PANEL);
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,0);
        grad_h(b->r.x+rr,b->r.y,b->r.w-rr*2,b->r.h,c0,c1);
        gfx_fill_rect(b->r.x,b->r.y+rr,rr,b->r.h-rr*2,c0);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y+rr,rr,b->r.h-rr*2,c1);
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,c0);
        grad_h(b->r.x,b->r.y,b->r.w,b->r.h,c0,c1);
    } else {
        uint32_t bg=hov?C_BTN_SEC_HOV:C_BTN_SEC_BG;
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,bg);
        gfx_draw_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,C_BTN_SEC_BDR);
    }
    uint32_t fg=b->primary?C_BTN_FG:C_BTN_SEC_FG;
    int gh=wz_glyphh(13);
    wz_textc(b->r.x+b->r.w/2,b->r.y+(b->r.h-gh)/2,b->label,fg,
             b->primary?0xFF000000u:C_BTN_SEC_BG,13);
}
int btn_hov(const btn_t *b,int mx,int my){return hit(&b->r,mx,my);}

void inp_draw(const inp_t *f){
    uint32_t bdr=f->focused?C_BORDER_FOCUS:C_BORDER;
    uint32_t bg =f->focused?C_PANEL:C_INPUT_BG;
    gfx_fill_rect_rounded(f->r.x,f->r.y,f->r.w,f->r.h,R_INP,bg);
    gfx_draw_rect_rounded(f->r.x,f->r.y,f->r.w,f->r.h,R_INP,bdr);
    if(f->focused)
        gfx_draw_rect_rounded(f->r.x-1,f->r.y-1,f->r.w+2,f->r.h+2,R_INP+1,C_ACCENT_GLOW);
    int tx=f->r.x+14, ty=f->r.y+(f->r.h-wz_glyphh(14))/2;
    int gh=wz_glyphh(14);
    if(f->len==0&&!f->focused){
        wz_text(tx,ty,f->placeholder,C_T3,bg,14);
    } else if(f->password){
        int gap=10;
        for(int i=0;i<f->len;i++)
            gfx_fill_ellipse(tx+i*gap+4,ty+gh/2,3,3,C_T1);
        if(f->focused){
            int cp=f->cur; if(cp>f->len) cp=f->len;
            uint32_t cc=wz_blink_on()?C_ACCENT:bg;
            gfx_fill_rect(tx+cp*gap, ty-1, 2, gh+2, cc);
        }
    } else {
        wz_text(tx,ty,f->buf,C_T1,bg,14);
        if(f->focused){
            int cp=f->cur; if(cp>f->len) cp=f->len;
            /* measure text up to cursor */
            char tmp[128]; int k=0;
            while(k<cp){tmp[k]=f->buf[k];k++;} tmp[k]=0;
            int cw2=wz_strw(tmp,14);
            uint32_t cc=wz_blink_on()?C_ACCENT:bg;
            gfx_fill_rect(tx+cw2, ty-1, 2, gh+2, cc);
        }
    }
}
void inp_feed(inp_t *f, int c){
    if(c==0x4B){ /* left arrow */
        if(f->cur>0) f->cur--;
    } else if(c==0x4D){ /* right arrow */
        if(f->cur<f->len) f->cur++;
    } else if(c==0x08||c==0x7F){ /* backspace at cursor */
        if(f->cur>0){
            for(int i=f->cur-1;i<f->len-1;i++) f->buf[i]=f->buf[i+1];
            f->len--; f->buf[f->len]=0; f->cur--;
        }
    } else if(c>=0x20&&c<0x7F&&f->len<127){
        /* insert at cursor */
        for(int i=f->len;i>f->cur;i--) f->buf[i]=f->buf[i-1];
        f->buf[f->cur++]=(char)c; f->len++; f->buf[f->len]=0;
    }
}

void draw_vol_bar(int x,int y,int w,int vol,int muted){
    int h=4;
    uint32_t fill=muted?C_VOL_MUTE:C_VOL_FILL;
    gfx_fill_rect_rounded(x,y,w,h,2,C_VOL_TRACK);
    int fw=vol*w/100;
    if(fw>0) gfx_fill_rect_rounded(x,y,fw,h,2,fill);
    int tx2=x+fw; if(tx2>x+w-4)tx2=x+w-4;
    gfx_fill_ellipse(tx2,y+h/2,8,8,C_PANEL);
    gfx_draw_ellipse(tx2,y+h/2,8,8,fill);
    gfx_fill_ellipse(tx2,y+h/2,4,4,fill);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Page header
 * ═══════════════════════════════════════════════════════════════════════════ */
void draw_page_header(const char *title,const char *sub){
    int ty=g_cont_y+32;
    wz_text(g_cont_x+PAD,ty,title,C_T1,C_PANEL,22);
    int bx=g_cont_x+PAD, by=ty+wz_glyphh(22)+10;
    for(int i=0;i<36;i++){
        int r2=(int)((0x0E*(36-i)+0x63*i)/36);
        int g2=(int)((0xA5*(36-i)+0x66*i)/36);
        int b2=(int)((0xE9*(36-i)+0xF1*i)/36);
        gfx_fill_rect(bx+i,by,1,4,(uint32_t)(r2<<16|g2<<8|b2));
    }
    if(sub) wz_text(g_cont_x+PAD,by+4+8,sub,C_T2,C_PANEL,13);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Sidebar / footer / taskbar / chrome  (setup_wizard.c-internal)
 * ═══════════════════════════════════════════════════════════════════════════ */
static const char *g_step_labels[NUM_PAGES]={
    "Welcome","Language","Account","Keyboard","Date & Time","Disk","Done"
};

static void draw_sidebar(int page){
    gfx_fill_rect(0,0,SIDEBAR_W,g_sh-TB_H,C_SB_BG);
    int lh=70;
    gfx_fill_rect(0,0,SIDEBAR_W,lh,0x080E1A);
    int ico_x=14,ico_y=13,ico_s=30,ico_r=7;
    {
        int ra=(C_ACCENT>>16)&0xFF, ga=(C_ACCENT>>8)&0xFF, ba=C_ACCENT&0xFF;
        int rb=(C_ACCENT2>>16)&0xFF, gb=(C_ACCENT2>>8)&0xFF, bb=C_ACCENT2&0xFF;
        for(int col=0;col<ico_s;col++){
            int t=col*255/(ico_s-1);
            uint32_t cc=(uint32_t)(((ra*(255-t)+rb*t)/255)<<16|
                                   ((ga*(255-t)+gb*t)/255)<<8 |
                                    (ba*(255-t)+bb*t)/255);
            int y0=0, y1=ico_s-1;
            if(col<ico_r){
                int dx=ico_r-col-1;
                int dy=(int)(ico_r-1);
                while(dy>=0&&dx*dx+(dy-ico_r+1)*(dy-ico_r+1)>ico_r*ico_r) dy--;
                y0=ico_r-1-dy;
            } else if(col>=ico_s-ico_r){
                int dx=col-(ico_s-ico_r);
                int dy=ico_r-1;
                while(dy>=0&&dx*dx+(dy-ico_r+1)*(dy-ico_r+1)>ico_r*ico_r) dy--;
                y0=ico_r-1-dy;
            }
            y1=ico_s-1-y0;
            for(int row=y0;row<=y1;row++)
                gfx_put_pixel(ico_x+col,ico_y+row,cc);
        }
    }
    wz_textc(ico_x+ico_s/2,ico_y+(ico_s-wz_glyphh(13))/2,"O",0xFFFFFF,C_ACCENT,13);
    wz_text(ico_x+ico_s+9,ico_y+4,"OcarinaOs",C_SB_BRAND,0x080E1A,13);
    wz_text(ico_x+ico_s+9,ico_y+21,"Setup Wizard",0x334155,0x080E1A,10);
    gfx_fill_rect(0,lh,SIDEBAR_W,1,C_SB_DIVIDER);
    int sy=SB_STEP_FIRST_Y;
    for(int i=0;i<NUM_PAGES;i++){
        int act=(i==page), done=(i<page);
        if(act){
            gfx_fill_rect(0,sy,SIDEBAR_W,SB_STEP_H,C_SB_ACTIVE_BG);
            for(int row=0;row<SB_STEP_H;row++){
                int t=row*255/(SB_STEP_H-1);
                uint32_t c=(uint32_t)(
                    ((C_ACCENT>>16&0xFF)*(255-t)/255+(C_ACCENT2>>16&0xFF)*t/255)<<16|
                    ((C_ACCENT>>8 &0xFF)*(255-t)/255+(C_ACCENT2>>8 &0xFF)*t/255)<<8 |
                    ((C_ACCENT    &0xFF)*(255-t)/255+(C_ACCENT2    &0xFF)*t/255));
                gfx_fill_rect(0,sy+row,3,1,c);
            }
        }
        int cx2=22, cy2=sy+SB_STEP_H/2;
        uint32_t nbg=act?C_ACCENT:done?0x052E16:C_SB_NUM_PEND;
        uint32_t nfg=(act||done)?C_BTN_FG:C_SB_LBL_PEND;
        gfx_fill_ellipse(cx2,cy2,12,12,nbg);
        if(done){
            for(int k=0;k<4;k++) gfx_fill_rect(cx2-5+k,cy2+k-2,1,2,nfg);
            for(int k=0;k<6;k++) gfx_fill_rect(cx2-2+k,cy2  -k,1,2,nfg);
        } else {
            char nb[3]; nb[0]='0'+i+1; nb[1]=0;
            wz_textc(cx2,cy2-wz_glyphh(11)/2,nb,nfg,nbg,11);
        }
        uint32_t lc =act?C_SB_LBL_ACT:done?C_SB_LBL_DONE:C_SB_LBL_PEND;
        uint32_t lbg=act?C_SB_ACTIVE_BG:C_SB_BG;
        wz_text(42,sy+(SB_STEP_H-wz_glyphh(13))/2,g_step_labels[i],lc,lbg,13);
        sy+=SB_STEP_H;
    }
    for(int row=0;row<80;row++){
        int alpha=row*10/80;
        uint32_t blend=(uint32_t)(((0x0E*alpha)/10)<<16|((0xA5*alpha)/10)<<8|((0xE9*alpha)/10));
        gfx_fill_rect(0,g_sh-TB_H-80+row,SIDEBAR_W,1,(uint32_t)(0x0F172A)|((blend)&0x0F0F0F));
    }
    wz_text(14,g_sh-TB_H-18,"OcarinaOs v0.15",C_SB_VER,C_SB_BG,11);
}

static void draw_footer_dots(int page){
    int active_w=20, dot_w=5, gap=5;
    int total=active_w+(NUM_PAGES-1)*dot_w+NUM_PAGES*gap;
    int dx=g_cont_x+(g_cont_w-total)/2;
    int dy=g_foot_y+FOOTER_H/2-2;
    for(int i=0;i<NUM_PAGES;i++){
        if(i==page){
            for(int px=0;px<active_w;px++){
                int r=(int)((0x0E*(active_w-px)+0x63*px)/active_w);
                int g2=(int)((0xA5*(active_w-px)+0x66*px)/active_w);
                int b=(int)((0xE9*(active_w-px)+0xF1*px)/active_w);
                gfx_fill_rect(dx+px,dy,1,5,(uint32_t)(r<<16|g2<<8|b));
            }
            dx+=active_w+gap;
        } else if(i<page){
            gfx_fill_rect_rounded(dx,dy,dot_w,5,2,C_OK); dx+=dot_w+gap;
        } else {
            gfx_fill_rect_rounded(dx,dy,dot_w,5,2,C_BORDER); dx+=dot_w+gap;
        }
    }
}

void draw_footer(int page,const btn_t *back,const btn_t *next,int hb,int hn){
    gfx_fill_rect(g_cont_x,g_foot_y,g_cont_w,FOOTER_H,C_PANEL);
    gfx_fill_rect(g_cont_x,g_foot_y,g_cont_w,1,C_BORDER);
    draw_footer_dots(page);
    if(page>0) btn_draw(back,hb);
    btn_draw(next,hn);
}

static void draw_taskbar_wz(void){
    gfx_fill_rect(0,g_tb_y,g_sw,TB_H,C_TB_BG);
    gfx_fill_rect(0,g_tb_y,g_sw,1,C_TB_DIV);
    taskbar_draw();
}

static void draw_chrome(int page,const btn_t *back,const btn_t *next,int hb,int hn){
    gfx_fill_rect(g_cont_x,0,g_cont_w,g_sh-TB_H,C_PANEL);
    gfx_fill_rect(SIDEBAR_W,0,1,g_sh-TB_H,C_BORDER);
    draw_sidebar(page);
    draw_footer(page,back,next,hb,hn);
    draw_taskbar_wz();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Pause + blink helpers
 * ═══════════════════════════════════════════════════════════════════════════ */
void wz_pause(void){
    if (g_wz_surface && gfx_rt_take_dirty())
        surface_mark_dirty(g_wz_surface);
    compositor_flush();
    __asm__ volatile("sti; hlt");
}

extern volatile unsigned long long tick_count;
int wz_blink_on(void){ return (int)((tick_count / 50) & 1); }

/* ═══════════════════════════════════════════════════════════════════════════
 * Repaint callback (called by taskbar when popup closes)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wz_repaint_region(int x, int y, int w, int h){
    (void)x;(void)y;(void)w;(void)h;
    btn_t bback = {{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    btn_t bnext  = {{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    if(g_current_page == NUM_PAGES-1){
        int sw2=wz_strw("Start OcarinaOs",13)+40;
        bnext=(btn_t){{BTN_NEXT_X-(sw2-BTN_NEXT_W),BTN_NEXT_Y,sw2,BTN_H},
                      "Start OcarinaOs",1};
    }
    draw_footer(g_current_page, &bback, &bnext, 0, 0);
    taskbar_draw();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Entry point
 * ═══════════════════════════════════════════════════════════════════════════ */
void setup_wizard_run(void){
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();

    g_cont_x = SIDEBAR_W;
    g_cont_y = 0;
    g_cont_w = g_sw - SIDEBAR_W;
    g_tb_y   = g_sh - TB_H;
    g_foot_y = g_tb_y - FOOTER_H;
    g_cont_h = g_foot_y;

    font_atlas_init(10); font_atlas_init(11); font_atlas_init(12);
    font_atlas_init(13); font_atlas_init(14); font_atlas_init(16);
    font_atlas_init(20); font_atlas_init(22);

    taskbar_init();
    taskbar_set_repaint_cb(wz_repaint_region);

    g_wz_surface = surface_create(0, 0, g_sw, g_sh, 50, BLEND_OPAQUE);
    if (!g_wz_surface)
        serial_puts("[Wizard] Warning: surface alloc failed.\n");

    wz_push();
    serial_puts("[Wizard] Starting full-screen wizard.\n");
    gfx_fill_rect(0,0,g_sw,g_sh,C_BG);

    int page=0;
    while(page<NUM_PAGES){
        { int s=256; while(kbd_poll()!=-1&&--s>0); }
        { int s=200000; while((mouse_get_buttons()&1)&&--s>0); }

        btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
        btn_t bnext;
        if(page==NUM_PAGES-1){
            int sw2=wz_strw("Start OcarinaOs",13)+40;
            bnext=(btn_t){{BTN_NEXT_X-(sw2-BTN_NEXT_W),BTN_NEXT_Y,sw2,BTN_H},
                           "Start OcarinaOs",1};
        } else {
            bnext=(btn_t){{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
        }

        draw_chrome(page,&bback,&bnext,0,0);
        g_current_page = page;

        int dir=0;
        switch(page){
            case 0: dir=page_welcome();    break;
            case 1: dir=page_language();   break;
            case 2: dir=page_account();    break;
            case 3: dir=page_keyboard();   break;
            case 4: dir=page_datetime();   break;
            case 5: dir=page_partition();  break;
            case 6: dir=page_done();       break;
            default: dir=1; break;
        }

        if(dir>0) page++;
        else if(page>0) page--;
    }

    wz_pop();
    surface_destroy(g_wz_surface);
    g_wz_surface = NULL;

    serial_puts("[Wizard] Done. User=");
    serial_puts(g_wz_config.username);
    serial_puts("  Layout=");
    serial_puts(g_wz_config.kbd_layout);
    serial_puts("\n");
}
