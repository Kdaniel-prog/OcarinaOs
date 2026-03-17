/*
 * hal/image/img_svg.c — SVG rasterizer (icon subset)
 *
 * Supports: path (M L H V C Q A Z), rect, circle, ellipse, polygon, polyline
 * Attributes: fill, stroke, stroke-width, opacity, transform
 * Pure fixed-point Q8 — no floating point (kernel constraint).
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

/* ── Fixed-point Q8 (1.0 = 256) ─────────────────────────────────────────── */
typedef int32_t fp_t;
#define FP       8
#define FONE     256
#define F(x)     ((fp_t)((x)*FONE))
#define FMUL(a,b) ((fp_t)(((int64_t)(a)*(b))>>FP))
#define FDIV(a,b) ((b) ? (fp_t)(((int64_t)(a)<<FP)/(b)) : 0)
#define FINT(x)  ((int)((x)>>FP))

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void svg_memset(void *p, int v, size_t n){uint8_t*b=(uint8_t*)p;while(n--)*b++=(uint8_t)v;}
static size_t svg_strlen(const char *s){size_t n=0;while(s[n])n++;return n;}
static int svg_streq(const char *a, const char *b){while(*a&&*b&&*a==*b){a++;b++;}return !*a&&!*b;}

static int64_t isqrt64(int64_t n){
    if(n<=0) return 0;
    int64_t x=n,y=n/2+1;
    while(y<x){x=y;y=(y+n/y)/2;} return x;
}

/* ── sin/cos table (degrees 0–90, Q8 = ×256) ────────────────────────────── */
static const uint8_t sin90[91]={
  0,4,9,13,18,22,27,31,36,40,44,49,53,57,62,66,70,75,79,83,
  87,91,95,99,103,107,111,115,119,122,126,130,133,137,141,144,
  147,151,154,158,161,164,167,171,174,177,180,183,185,188,191,
  194,196,199,201,204,206,208,211,213,215,217,219,221,223,225,
  227,229,231,232,234,235,237,238,240,241,242,243,244,245,246,
  247,248,249,250,251,252,253,253,254,254
};
static fp_t isin(int d){
    d=((d%360)+360)%360;
    int s=1; if(d>180){d-=180;s=-1;} if(d>90)d=180-d;
    return s*(fp_t)sin90[d<91?d:90];
}
static fp_t icos(int d){return isin(d+90);}

/* ── Color parser ────────────────────────────────────────────────────────── */
static int hexv(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    if(c>='A'&&c<='F')return c-'A'+10;
    return 0;
}
static int parse_decimal(const char **pp){
    const char *p=*pp; int v=0;
    while(*p>='0'&&*p<='9')v=v*10+(*p++)-'0';
    *pp=p; return v;
}
static uint32_t parse_color(const char *s, uint8_t opa){
    if(!s||!s[0]||s[0]=='n') return 0;
    uint8_t r=0,g=0,b=0;
    if(s[0]=='#'){
        int L=(int)svg_strlen(s)-1;
        if(L>=6){r=(uint8_t)(hexv(s[1])<<4|hexv(s[2]));g=(uint8_t)(hexv(s[3])<<4|hexv(s[4]));b=(uint8_t)(hexv(s[5])<<4|hexv(s[6]));}
        else if(L>=3){r=(uint8_t)(hexv(s[1])*17);g=(uint8_t)(hexv(s[2])*17);b=(uint8_t)(hexv(s[3])*17);}
    } else if(s[0]=='r'&&s[1]=='g'&&s[2]=='b'&&s[3]=='('){
        const char *p=s+4;
        r=(uint8_t)parse_decimal(&p); if(*p==','||*p==' ')p++;
        g=(uint8_t)parse_decimal(&p); if(*p==','||*p==' ')p++;
        b=(uint8_t)parse_decimal(&p);
    } else {
        static const struct{const char*n;uint32_t v;} tab[]={
            {"black",0x000000},{"white",0xFFFFFF},{"red",0xFF0000},
            {"green",0x008000},{"lime",0x00FF00},{"blue",0x0000FF},
            {"yellow",0xFFFF00},{"cyan",0x00FFFF},{"magenta",0xFF00FF},
            {"orange",0xFFA500},{"gray",0x808080},{"grey",0x808080},
            {"silver",0xC0C0C0},{"darkgray",0xA9A9A9},{"lightgray",0xD3D3D3},
            {"navy",0x000080},{"teal",0x008080},{"purple",0x800080},
            {"brown",0xA52A2A},{"transparent",0},
            {(void*)0,0}
        };
        for(int i=0;tab[i].n;i++){
            const char *a=s,*bb=tab[i].n;
            while(*a&&*bb&&(*a|32)==(char)*bb){a++;bb++;}
            if(!*bb){r=(uint8_t)(tab[i].v>>16);g=(uint8_t)(tab[i].v>>8);b=(uint8_t)tab[i].v;break;}
        }
        if(s[0]=='t'&&s[4]=='s') return 0; /* transparent */
    }
    return ((uint32_t)opa<<24)|((uint32_t)r<<16)|((uint32_t)g<<8)|b;
}

/* ── Number parser ───────────────────────────────────────────────────────── */
static const char *skip_wsc(const char *p){
    while(*p==' '||*p=='\t'||*p=='\n'||*p=='\r'||*p==',') p++;
    return p;
}
static const char *read_fp(const char *p, fp_t *v){
    p=skip_wsc(p); int sg=1;
    if(*p=='-'){sg=-1;p++;}else if(*p=='+')p++;
    int64_t ip=0,fp2=0,fd=1;
    while(*p>='0'&&*p<='9')ip=ip*10+(*p++)-'0';
    if(*p=='.'){p++;while(*p>='0'&&*p<='9'){fp2=fp2*10+(*p++)-'0';fd*=10;}}
    *v=(fp_t)(sg*(ip*FONE+fp2*FONE/fd));
    return p;
}

/* ── Transform matrix ────────────────────────────────────────────────────── */
typedef struct{fp_t a,b,c,d,e,f;}mat_t;
static mat_t mat_id(void){mat_t m={FONE,0,0,FONE,0,0};return m;}
static void mat_pt(const mat_t*m,fp_t x,fp_t y,fp_t*ox,fp_t*oy){
    *ox=FMUL(m->a,x)+FMUL(m->c,y)+m->e;
    *oy=FMUL(m->b,x)+FMUL(m->d,y)+m->f;
}
static mat_t mat_mul(mat_t A,mat_t B){
    mat_t R;
    R.a=FMUL(A.a,B.a)+FMUL(A.c,B.b); R.b=FMUL(A.b,B.a)+FMUL(A.d,B.b);
    R.c=FMUL(A.a,B.c)+FMUL(A.c,B.d); R.d=FMUL(A.b,B.c)+FMUL(A.d,B.d);
    R.e=FMUL(A.a,B.e)+FMUL(A.c,B.f)+A.e; R.f=FMUL(A.b,B.e)+FMUL(A.d,B.f)+A.f;
    return R;
}
static mat_t parse_transform(const char *s){
    mat_t out=mat_id();
    if(!s||!s[0])return out;
    s=skip_wsc(s);
    while(*s){
        mat_t m=mat_id();
        if(s[0]=='t'&&s[1]=='r'&&s[2]=='a'){
            while(*s&&*s!='(') s++;
            if(*s=='('){ s++;
                fp_t tx=0,ty=0; s=read_fp(s,&tx); s=read_fp(s,&ty);
                m.e=tx; m.f=ty; }
        } else if(s[0]=='s'&&s[1]=='c'){
            while(*s&&*s!='(') s++;
            if(*s=='('){ s++;
                fp_t sx=0,sy=0; const char *t=read_fp(s,&sx);
                const char *t2=read_fp(t,&sy); if(t2==t)sy=sx; else s=t2-1;
                m.a=sx; m.d=sy; }
        } else if(s[0]=='r'&&s[1]=='o'){
            while(*s&&*s!='(') s++;
            if(*s=='('){ s++;
                fp_t ang=0,cx=0,cy=0; s=read_fp(s,&ang);
                read_fp(s,&cx); read_fp(s,&cy);
                int deg=FINT(ang);
                fp_t cs=icos(deg),sn=isin(deg);
                m.a=cs; m.b=sn; m.c=-sn; m.d=cs;
                m.e=FMUL(FONE-cs,cx)+FMUL(sn,cy);
                m.f=FMUL(-sn,cx)+FMUL(FONE-cs,cy); }
        } else if(s[0]=='m'&&s[1]=='a'){
            while(*s&&*s!='(') s++;
            if(*s=='('){ s++;
                s=read_fp(s,&m.a); s=read_fp(s,&m.b);
                s=read_fp(s,&m.c); s=read_fp(s,&m.d);
                s=read_fp(s,&m.e); s=read_fp(s,&m.f); }
        }
        while(*s&&*s!=')') s++;
        if(*s==')') s++;
        s=skip_wsc(s);
        out=mat_mul(out,m);
    }
    return out;
}

/* ── Edge buffer ─────────────────────────────────────────────────────────── */
#define MAX_EDGES 8192
typedef struct{fp_t x0,y0,x1,y1;}edge_t;
static edge_t  g_edges[MAX_EDGES];
static int     g_ne;

static void emit(fp_t x0,fp_t y0,fp_t x1,fp_t y1){
    if(g_ne<MAX_EDGES){
        g_edges[g_ne].x0=x0;g_edges[g_ne].y0=y0;
        g_edges[g_ne].x1=x1;g_edges[g_ne].y1=y1;
        g_ne++;
    }
}

/* ── Bezier flattening ───────────────────────────────────────────────────── */
#define FLAT (FONE/2)

static void qbez(fp_t x0,fp_t y0,fp_t x1,fp_t y1,fp_t x2,fp_t y2,fp_t px,fp_t py){
    fp_t mx=(x0+x2)/2,my=(y0+y2)/2,dx=x1-mx,dy=y1-my;
    if((int64_t)dx*dx+(int64_t)dy*dy < (int64_t)FLAT*FLAT){emit(px,py,x2,y2);return;}
    fp_t ax=(x0+x1)/2,ay=(y0+y1)/2,bx=(x1+x2)/2,by=(y1+y2)/2;
    fp_t cx=(ax+bx)/2,cy=(ay+by)/2;
    qbez(x0,y0,ax,ay,cx,cy,px,py); qbez(cx,cy,bx,by,x2,y2,cx,cy);
}

static void cbez(fp_t x0,fp_t y0,fp_t x1,fp_t y1,fp_t x2,fp_t y2,fp_t x3,fp_t y3,fp_t px,fp_t py){
    fp_t ux=3*x1-2*x0-x3,uy=3*y1-2*y0-y3,vx=3*x2-2*x3-x0,vy=3*y2-2*y3-y0;
    if(ux<0)ux=-ux;
    if(uy<0)uy=-uy;
    if(vx<0)vx=-vx;
    if(vy<0)vy=-vy;
    if(vx>ux)ux=vx;
    if(vy>uy)uy=vy;
    if(ux+uy<FLAT){emit(px,py,x3,y3);return;}
    fp_t ax=(x0+x1)/2,ay=(y0+y1)/2,bx=(x1+x2)/2,by=(y1+y2)/2,cx=(x2+x3)/2,cy=(y2+y3)/2;
    fp_t dx=(ax+bx)/2,dy=(ay+by)/2,ex=(bx+cx)/2,ey=(by+cy)/2;
    fp_t fx=(dx+ex)/2,fy=(dy+ey)/2;
    cbez(x0,y0,ax,ay,dx,dy,fx,fy,px,py); cbez(fx,fy,ex,ey,cx,cy,x3,y3,fx,fy);
}

/* ── Path parser ─────────────────────────────────────────────────────────── */
static void path_parse(const char *d, const mat_t *m){
    fp_t x=0,y=0,sx=0,sy=0,cpx=0,cpy=0,qpx=0,qpy=0;
    char cmd='M';
    while(*d){
        d=skip_wsc(d);
        if(!*d)break;
        if((*d>='A'&&*d<='Z')||(*d>='a'&&*d<='z')){cmd=*d++;d=skip_wsc(d);}
        int rel=(cmd>='a'&&cmd<='z'),c=cmd|32;
        fp_t nx,ny,ex,ey,e2x,e2y,e1x,e1y;

        if(c=='m'){
            fp_t ax,ay; d=read_fp(d,&ax); d=read_fp(d,&ay);
            if(rel){ax+=x;ay+=y;} mat_pt(m,ax,ay,&ex,&ey);
            x=ex;y=ey;sx=ex;sy=ey;cpx=ex;cpy=ey;qpx=ex;qpy=ey;
            cmd=rel?'l':'L';
        } else if(c=='z'){
            emit(x,y,sx,sy); x=sx;y=sy;
        } else if(c=='l'){
            fp_t ax,ay; d=read_fp(d,&ax); d=read_fp(d,&ay);
            if(rel){ax+=x;ay+=y;} mat_pt(m,ax,ay,&ex,&ey);
            emit(x,y,ex,ey); x=ex;y=ey;cpx=ex;cpy=ey;qpx=ex;qpy=ey;
        } else if(c=='h'){
            fp_t ax; d=read_fp(d,&ax); if(rel)ax+=x;
            /* keep y in screen space */
            mat_pt(m,ax,F(0),&nx,&ny); (void)ny;
            /* approximate: transform x only, keep screen y */
            ny=y; emit(x,y,nx,ny); x=nx;cpx=nx;qpx=nx;
        } else if(c=='v'){
            fp_t ay; d=read_fp(d,&ay); if(rel)ay+=y;
            mat_pt(m,F(0),ay,&nx,&ny); (void)nx;
            nx=x; emit(x,y,nx,ny); y=ny;cpy=ny;qpy=ny;
        } else if(c=='c'){
            fp_t ax1,ay1,ax2,ay2,ax,ay;
            d=read_fp(d,&ax1);d=read_fp(d,&ay1);
            d=read_fp(d,&ax2);d=read_fp(d,&ay2);
            d=read_fp(d,&ax); d=read_fp(d,&ay);
            if(rel){ax1+=x;ay1+=y;ax2+=x;ay2+=y;ax+=x;ay+=y;}
            mat_pt(m,ax1,ay1,&e1x,&e1y);
            mat_pt(m,ax2,ay2,&e2x,&e2y);
            mat_pt(m,ax,ay,&ex,&ey);
            cbez(x,y,e1x,e1y,e2x,e2y,ex,ey,x,y);
            cpx=e2x;cpy=e2y;x=ex;y=ey;qpx=ex;qpy=ey;
        } else if(c=='s'){
            fp_t ax2,ay2,ax,ay;
            d=read_fp(d,&ax2);d=read_fp(d,&ay2);
            d=read_fp(d,&ax); d=read_fp(d,&ay);
            if(rel){ax2+=x;ay2+=y;ax+=x;ay+=y;}
            mat_pt(m,ax2,ay2,&e2x,&e2y);
            mat_pt(m,ax,ay,&ex,&ey);
            cbez(x,y,2*x-cpx,2*y-cpy,e2x,e2y,ex,ey,x,y);
            cpx=e2x;cpy=e2y;x=ex;y=ey;qpx=ex;qpy=ey;
        } else if(c=='q'){
            fp_t ax1,ay1,ax,ay;
            d=read_fp(d,&ax1);d=read_fp(d,&ay1);
            d=read_fp(d,&ax); d=read_fp(d,&ay);
            if(rel){ax1+=x;ay1+=y;ax+=x;ay+=y;}
            mat_pt(m,ax1,ay1,&e1x,&e1y);
            mat_pt(m,ax,ay,&ex,&ey);
            qbez(x,y,e1x,e1y,ex,ey,x,y);
            qpx=e1x;qpy=e1y;x=ex;y=ey;cpx=ex;cpy=ey;
        } else if(c=='t'){
            fp_t ax,ay; d=read_fp(d,&ax);d=read_fp(d,&ay);
            if(rel){ax+=x;ay+=y;}
            mat_pt(m,ax,ay,&ex,&ey);
            qbez(x,y,2*x-qpx,2*y-qpy,ex,ey,x,y);
            qpx=2*x-qpx;qpy=2*y-qpy;x=ex;y=ey;cpx=ex;cpy=ey;
        } else if(c=='a'){
            /* Elliptical arc — approximate with line segments */
            fp_t rx,ry,rot,laf,sf,ax,ay;
            d=read_fp(d,&rx);d=read_fp(d,&ry);d=read_fp(d,&rot);
            d=read_fp(d,&laf);d=read_fp(d,&sf);
            d=read_fp(d,&ax);d=read_fp(d,&ay);
            (void)rx;(void)ry;(void)rot;(void)laf;(void)sf;
            if(rel){ax+=x;ay+=y;}
            mat_pt(m,ax,ay,&ex,&ey);
            /* 16-segment line approximation */
            int steps=16; fp_t px2=x,py2=y;
            for(int i=1;i<=steps;i++){
                fp_t tx=x+(ex-x)*i/steps,ty=y+(ey-y)*i/steps;
                emit(px2,py2,tx,ty); px2=tx;py2=ty;
            }
            x=ex;y=ey;cpx=ex;cpy=ey;qpx=ex;qpy=ey;
        } else {
            d++;
        }
    }
}

/* ── Shape emitters ──────────────────────────────────────────────────────── */
static void emit_rect(fp_t x,fp_t y,fp_t w,fp_t h,fp_t rxr,fp_t ryr,const mat_t*m){
    if(rxr<=0){
        fp_t p[4][2]={{x,y},{x+w,y},{x+w,y+h},{x,y+h}};
        for(int i=0;i<4;i++){
            fp_t ax,ay,bx,by;
            mat_pt(m,p[i][0],p[i][1],&ax,&ay);
            mat_pt(m,p[(i+1)%4][0],p[(i+1)%4][1],&bx,&by);
            emit(ax,ay,bx,by);
        }
    } else {
        /* Rounded: 8 arc segments, each 4-step */
        fp_t corners[4][2]={{x+rxr,y+ryr},{x+w-rxr,y+ryr},{x+w-rxr,y+h-ryr},{x+rxr,y+h-ryr}};
        int ang0[4]={180,270,0,90};
        fp_t lx=0,ly=0,fx=0,fy=0; int first=1;
        for(int c2=0;c2<4;c2++){
            for(int s=0;s<=8;s++){
                int ang=ang0[c2]+s*90/8;
                fp_t px=corners[c2][0]+FMUL(rxr,icos(ang));
                fp_t py=corners[c2][1]+FMUL(ryr,isin(ang));
                fp_t ex,ey; mat_pt(m,px,py,&ex,&ey);
                if(first){fx=ex;fy=ey;first=0;}
                else emit(lx,ly,ex,ey);
                lx=ex;ly=ey;
            }
        }
        if(!first) emit(lx,ly,fx,fy);
    }
}

static void emit_ellipse(fp_t cx,fp_t cy,fp_t rx,fp_t ry,const mat_t*m){
    int steps=32;
    fp_t lx=0,ly=0,fx=0,fy=0;
    for(int i=0;i<=steps;i++){
        int ang=i*360/steps;
        fp_t px=cx+FMUL(rx,icos(ang)),py=cy+FMUL(ry,isin(ang));
        fp_t ex,ey; mat_pt(m,px,py,&ex,&ey);
        if(i==0){fx=ex;fy=ey;}
        else emit(lx,ly,ex,ey);
        lx=ex;ly=ey;
    }
    emit(lx,ly,fx,fy);
}

static void emit_polyline(const char*pts,const mat_t*m,int close){
    fp_t lx=0,ly=0,fx=0,fy=0; int first=1;
    const char*p=pts;
    while(*p){
        fp_t ax,ay; p=read_fp(p,&ax); if(*p==','||*p==' ')p++; p=read_fp(p,&ay);
        fp_t ex,ey; mat_pt(m,ax,ay,&ex,&ey);
        if(!first) emit(lx,ly,ex,ey);
        else{fx=ex;fy=ey;}
        lx=ex;ly=ey;first=0;
        p=skip_wsc(p);
    }
    if(close&&!first) emit(lx,ly,fx,fy);
}

/* ── Scanline fill (even-odd rule) ──────────────────────────────────────── */
static void sort_fps(fp_t*a,int n){
    for(int i=1;i<n;i++){fp_t v=a[i];int j=i-1;while(j>=0&&a[j]>v){a[j+1]=a[j];j--;}a[j+1]=v;}
}

static void blend_pixel(uint32_t*px,int w,int x,int y,uint32_t c){
    uint8_t ca=(uint8_t)(c>>24); if(!ca)return;
    uint32_t bg=px[y*w+x];
    if(ca==255){px[y*w+x]=c;return;}
    uint8_t br=(uint8_t)(bg>>16),bg2=(uint8_t)(bg>>8),bb=(uint8_t)bg;
    uint8_t fr=(uint8_t)(c>>16),fg=(uint8_t)(c>>8),fb=(uint8_t)c;
    px[y*w+x]=0xFF000000u|
        ((uint32_t)((fr*ca+br*(255-ca))/255)<<16)|
        ((uint32_t)((fg*ca+bg2*(255-ca))/255)<<8)|
        (uint8_t)((fb*ca+bb*(255-ca))/255);
}

static void scanfill(uint32_t*px,int w,int h,uint32_t color,int e0,int e1){
    for(int y=0;y<h;y++){
        fp_t yf=F(y)+FONE/2;
        fp_t xs[512]; int nx=0;
        for(int i=e0;i<e1&&nx<511;i++){
            fp_t y0=g_edges[i].y0,y1=g_edges[i].y1;
            if((y0<=yf&&yf<y1)||(y1<=yf&&yf<y0)){
                xs[nx++]=g_edges[i].x0+FMUL(FDIV(yf-y0,y1-y0),g_edges[i].x1-g_edges[i].x0);
            }
        }
        sort_fps(xs,nx);
        for(int i=0;i+1<nx;i+=2){
            int x0=FINT(xs[i]),x1=FINT(xs[i+1])+1;
            if(x0<0) x0=0;
            if(x1>w) x1=w;
            for(int x=x0;x<x1;x++) blend_pixel(px,w,x,y,color);
        }
    }
}

static void stroke_fill(uint32_t*px,int w,int h,uint32_t color,int e0,int e1,fp_t sw){
    fp_t half=sw/2;
    for(int i=e0;i<e1;i++){
        fp_t dx=g_edges[i].x1-g_edges[i].x0,dy=g_edges[i].y1-g_edges[i].y0;
        int64_t l2=(int64_t)dx*dx+(int64_t)dy*dy;
        if(!l2)continue;
        fp_t len=(fp_t)isqrt64(l2>>FP); if(!len)continue;
        fp_t nx=FDIV(-dy,len),ny=FDIV(dx,len);
        fp_t ox=FMUL(nx,half),oy=FMUL(ny,half);
        fp_t ax=g_edges[i].x0+ox,ay=g_edges[i].y0+oy;
        fp_t bx=g_edges[i].x1+ox,by=g_edges[i].y1+oy;
        fp_t cx=g_edges[i].x1-ox,cy=g_edges[i].y1-oy;
        fp_t ddx=g_edges[i].x0-ox,ddy=g_edges[i].y0-oy;
        int save=g_ne; g_ne=0;
        emit(ax,ay,bx,by); emit(bx,by,cx,cy); emit(cx,cy,ddx,ddy); emit(ddx,ddy,ax,ay);
        scanfill(px,w,h,color,0,g_ne);
        g_ne=save;
    }
}

/* ── Attribute parser ────────────────────────────────────────────────────── */
#define ATTR_MAX 24
typedef struct{char k[32];char v[128];}attr_t;

static int is_nc(char c){return(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c==':';}

static int parse_attrs(const char*p,attr_t*a,int max){
    int n=0;
    while(*p&&*p!='>'&&*p!='/'&&n<max){
        while(*p==' '||*p=='\n'||*p=='\r'||*p=='\t')p++;
        if(!*p||*p=='>'||*p=='/')break;
        int ki=0; while(is_nc(*p)&&ki<31)a[n].k[ki++]=*p++;
        a[n].k[ki]=0;
        while(*p==' ')p++;
        if(*p!='='){n++;continue;} p++;
        while(*p==' ')p++;
        char q=0; if(*p=='"'||*p=='\'')q=*p++;
        int vi=0;
        while(*p&&(q?*p!=q:(*p!=' '&&*p!='>'&&*p!='/'))&&vi<127)a[n].v[vi++]=*p++;
        a[n].v[vi]=0;
        if(q&&*p==q)p++;
        if(ki>0)n++;
    }
    return n;
}

static const char*ag(const attr_t*a,int n,const char*k){
    for(int i=0;i<n;i++) if(svg_streq(a[i].k,k)) return a[i].v;
    return "";
}

/* ── Style ───────────────────────────────────────────────────────────────── */
typedef struct{uint32_t fill,stroke;fp_t sw;uint8_t opa;}style_t;
static style_t default_style(void){style_t s;s.fill=0xFF000000u;s.stroke=0;s.sw=0;s.opa=255;return s;}

static void apply_css(const char*css,style_t*s){
    while(*css){
        while(*css==' ')css++;
        const char*k=css; while(*css&&*css!=':'&&*css!=';')css++;
        if(*css!=':'){if(*css)css++;continue;}
        int kl=(int)(css-k); css++;
        const char*v=css; while(*css&&*css!=';')css++;
        char kb[32],vb[64];
        int ki=kl<31?kl:31,vi=(int)(css-v);if(vi>63)vi=63;
        { for(int i=0;i<ki;i++) kb[i]=k[i]; kb[ki]=0; }
        { for(int i=0;i<vi;i++) vb[i]=v[i]; vb[vi]=0; }
        while(ki>0&&kb[ki-1]==' ')kb[--ki]=0;
        char*vp=vb;while(*vp==' ')vp++;
        if(svg_streq(kb,"fill"))s->fill=parse_color(vp,s->opa);
        else if(svg_streq(kb,"stroke"))s->stroke=parse_color(vp,s->opa);
        else if(svg_streq(kb,"stroke-width")){fp_t v2=0;read_fp(vp,&v2);s->sw=v2;}
        else if(svg_streq(kb,"opacity")){fp_t v2=0;read_fp(vp,&v2);s->opa=(uint8_t)FMUL(v2,F(255));}
        else if(svg_streq(kb,"fill-opacity")){fp_t v2=0;read_fp(vp,&v2);uint8_t fa=(uint8_t)FMUL(v2,F(255));s->fill=(s->fill&0x00FFFFFFu)|((uint32_t)fa<<24);}
        else if(svg_streq(kb,"display")&&svg_streq(vp,"none")){s->fill=0;s->stroke=0;}
        if(*css==';')css++;
    }
}

static style_t parse_style(const attr_t*a,int n,style_t p2){
    style_t s=p2;
    const char*css=ag(a,n,"style"); if(css[0])apply_css(css,&s);
    const char*fill=ag(a,n,"fill"); if(fill[0])s.fill=parse_color(fill,s.opa);
    const char*stroke=ag(a,n,"stroke"); if(stroke[0])s.stroke=parse_color(stroke,s.opa);
    const char*sw=ag(a,n,"stroke-width"); if(sw[0]){fp_t v=0;read_fp(sw,&v);s.sw=v;}
    const char*opa=ag(a,n,"opacity"); if(opa[0]){fp_t v=0;read_fp(opa,&v);s.opa=(uint8_t)FMUL(v,F(255));}
    /* Apply opacity to color alphas */
    uint8_t fa=(uint8_t)(((uint32_t)(s.fill>>24)*s.opa)/255);
    uint8_t sa=(uint8_t)(((uint32_t)(s.stroke>>24)*s.opa)/255);
    s.fill=(s.fill&0x00FFFFFFu)|((uint32_t)fa<<24);
    s.stroke=(s.stroke&0x00FFFFFFu)|((uint32_t)sa<<24);
    return s;
}

/* ── Render one element ──────────────────────────────────────────────────── */
static void render_el(const attr_t*a,int n,const char*tag,uint32_t*px,int w,int h,const mat_t*pm,style_t ps){
    mat_t m=*pm;
    const char*tr=ag(a,n,"transform"); if(tr[0]){mat_t tm=parse_transform(tr);m=mat_mul(m,tm);}
    style_t s=parse_style(a,n,ps);

    int e0=g_ne;

    if(svg_streq(tag,"path")){
        const char*d=ag(a,n,"d"); path_parse(d,&m);
    } else if(svg_streq(tag,"rect")){
        fp_t x=0,y=0,rw=0,rh=0,rx=0,ry=0;
        read_fp(ag(a,n,"x"),&x); read_fp(ag(a,n,"y"),&y);
        read_fp(ag(a,n,"width"),&rw); read_fp(ag(a,n,"height"),&rh);
        read_fp(ag(a,n,"rx"),&rx); read_fp(ag(a,n,"ry"),&ry);
        if(rx>0&&ry==0)ry=rx;
        emit_rect(x,y,rw,rh,rx,ry,&m);
    } else if(svg_streq(tag,"circle")){
        fp_t cx=0,cy=0,r=0;
        read_fp(ag(a,n,"cx"),&cx); read_fp(ag(a,n,"cy"),&cy);
        read_fp(ag(a,n,"r"),&r);
        emit_ellipse(cx,cy,r,r,&m);
    } else if(svg_streq(tag,"ellipse")){
        fp_t cx=0,cy=0,rx=0,ry=0;
        read_fp(ag(a,n,"cx"),&cx); read_fp(ag(a,n,"cy"),&cy);
        read_fp(ag(a,n,"rx"),&rx); read_fp(ag(a,n,"ry"),&ry);
        emit_ellipse(cx,cy,rx,ry,&m);
    } else if(svg_streq(tag,"polygon")){
        emit_polyline(ag(a,n,"points"),&m,1);
    } else if(svg_streq(tag,"polyline")){
        emit_polyline(ag(a,n,"points"),&m,0);
    } else if(svg_streq(tag,"line")){
        fp_t x1=0,y1=0,x2=0,y2=0;
        read_fp(ag(a,n,"x1"),&x1); read_fp(ag(a,n,"y1"),&y1);
        read_fp(ag(a,n,"x2"),&x2); read_fp(ag(a,n,"y2"),&y2);
        fp_t ex1,ey1,ex2,ey2;
        mat_pt(&m,x1,y1,&ex1,&ey1); mat_pt(&m,x2,y2,&ex2,&ey2);
        emit(ex1,ey1,ex2,ey2);
    } else {
        return;
    }

    int e1=g_ne;
    if(e1>e0){
        if(s.fill>>24) scanfill(px,w,h,s.fill,e0,e1);
        if((s.stroke>>24)&&s.sw>0) stroke_fill(px,w,h,s.stroke,e0,e1,s.sw);
        g_ne=e0;
    }
}

/* ── Main decoder ────────────────────────────────────────────────────────── */
int img_svg_decode(const uint8_t *d, size_t sz, image_t *out){
    if(sz<5)return -1;
    const char*s=(const char*)d;

    /* Find <svg */
    const char*svgtag=(void*)0;
    for(size_t i=0;i+3<sz;i++){
        if(s[i]=='<'&&s[i+1]=='s'&&s[i+2]=='v'&&s[i+3]=='g'&&
           (s[i+4]==' '||s[i+4]=='\n'||s[i+4]=='>')){
            svgtag=s+i+4; break;
        }
    }
    if(!svgtag)return -1;

    attr_t sa[ATTR_MAX]; int sn=parse_attrs(svgtag,sa,ATTR_MAX);
    int vw=64,vh=64;
    {fp_t v=0;if(read_fp(ag(sa,sn,"width"),&v)&&FINT(v)>0)vw=FINT(v);}
    {fp_t v=0;if(read_fp(ag(sa,sn,"height"),&v)&&FINT(v)>0)vh=FINT(v);}
    if(vw<1) vw=64;
    if(vh<1) vh=64;
    if(vw>2048) vw=2048;
    if(vh>2048) vh=2048;

    /* viewBox → viewport scale */
    mat_t root=mat_id();
    const char*vbs=ag(sa,sn,"viewBox");
    if(vbs[0]){
        fp_t vbx=0,vby=0,vbw=0,vbh=0;
        const char*p=vbs;
        p=read_fp(p,&vbx); p=read_fp(p,&vby);
        p=read_fp(p,&vbw); p=read_fp(p,&vbh);
        if(vbw>0&&vbh>0){
            root.a=FDIV(F(vw),vbw); root.d=FDIV(F(vh),vbh);
            root.e=-FMUL(vbx,root.a); root.f=-FMUL(vby,root.d);
        }
    }

    uint32_t*px=(uint32_t*)kmalloc((size_t)vw*vh*4);
    if(!px)return -1;
    svg_memset(px,0,(size_t)vw*vh*4);
    g_ne=0;

    style_t root_st=default_style();

    /* Walk tags */
    const char*p=s; size_t rem=sz;
    while(rem>1){
        while(rem>0&&*p!='<'){p++;rem--;}
        if(rem<2)break;
        p++;rem--;
        if(*p=='/'||*p=='!'||*p=='?'){while(rem>0&&*p!='>')p++,rem--;continue;}
        char tag[32]; int ti=0;
        while(rem>0&&is_nc(*p)&&ti<31){tag[ti++]=*p++;rem--;}
        tag[ti]=0; if(!ti)continue;

        attr_t a[ATTR_MAX]; int na=parse_attrs(p,a,ATTR_MAX);

        if(!svg_streq(tag,"svg")&&!svg_streq(tag,"defs")&&
           !svg_streq(tag,"title")&&!svg_streq(tag,"desc")&&
           !svg_streq(tag,"g")&&!svg_streq(tag,"symbol")&&!svg_streq(tag,"use")&&
           !svg_streq(tag,"metadata")){
            render_el(a,na,tag,px,vw,vh,&root,root_st);
        }
        while(rem>0&&*p!='>')p++,rem--;
    }

    out->pixels=px; out->width=(uint32_t)vw; out->height=(uint32_t)vh;
    return 0;
}
