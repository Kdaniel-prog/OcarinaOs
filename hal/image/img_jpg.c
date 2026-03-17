/*
 * hal/image/img_jpg.c — Baseline JPEG decoder (SOF0)
 * Supports: YCbCr 4:4:4 / 4:2:0 / 4:2:2, grayscale, progressive NOT supported.
 * Pure integer — no floating point (kernel constraint: -mno-sse/-mno-mmx).
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

static void *jpg_memset(void *p, int v, size_t n) {
    uint8_t *b=(uint8_t*)p; while(n--)*b++=(uint8_t)v; return p;
}

/* ── Zig-zag → natural order ─────────────────────────────────────────────── */
static const uint8_t zigzag[64] = {
     0, 1, 8,16, 9, 2, 3,10, 17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34, 27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36, 29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46, 53,60,61,54,47,55,62,63
};

/* ── Integer 1-D IDCT (Arai-Agui-Nakajima, scaled) ──────────────────────── */
/* All constants scaled by 2^12 */
#define W1  2841   /* 2048*sqrt(2)*cos(1*pi/16) */
#define W2  2676   /* 2048*sqrt(2)*cos(2*pi/16) */
#define W3  2408   /* 2048*sqrt(2)*cos(3*pi/16) */
#define W5  1609   /* 2048*sqrt(2)*cos(5*pi/16) */
#define W6  1108   /* 2048*sqrt(2)*cos(6*pi/16) */
#define W7   565   /* 2048*sqrt(2)*cos(7*pi/16) */

static void idct_1d(int32_t *v) {
    int32_t t[8];

    /* Direct integer IDCT */
    int32_t a0=(v[0]+v[4])*2048, a1=(v[0]-v[4])*2048;
    int32_t a2=v[2]*W6-v[6]*W2, a3=v[2]*W2+v[6]*W6;
    t[0]=(a0+a3)>>11; t[7]=(a0-a3)>>11;
    t[1]=(a1+a2)>>11; t[6]=(a1-a2)>>11;

    int32_t b0=v[7]*W7-v[1]*W1, b1=v[5]*W3-v[3]*W5;
    int32_t b2=v[5]*W5+v[3]*W3, b3=v[7]*W1+v[1]*W7;
    int32_t c0=(b0-b1)>>11, c1=(b2+b3)>>11;
    int32_t c2=(b0+b1)>>11, c3=(b2-b3)>>11;
    int32_t d0=(c2-c3)*181>>8, d1=(c0+c1)*181>>8;
    t[2]=c0+d0; t[5]=c0-d0; t[3]=c1+d1; t[4]=c1-d1;

    /* Combine even + odd */
    v[0]=t[0]+t[7]; v[7]=t[0]-t[7];
    v[1]=t[1]+t[6]; v[6]=t[1]-t[6];
    v[2]=t[2]+t[5]; v[5]=t[2]-t[5];
    v[3]=t[3]+t[4]; v[4]=t[3]-t[4];
}

static void idct_block(int16_t *coeff, const uint16_t *qt, uint8_t *dst, int dst_stride) {
    int32_t tmp[64];
    /* Dequantize in zigzag order → natural order */
    for (int i = 0; i < 64; i++) tmp[zigzag[i]] = (int32_t)coeff[i] * (int32_t)qt[i];
    /* Row IDCTs */
    for (int r = 0; r < 8; r++) idct_1d(tmp + r*8);
    /* Column IDCTs */
    for (int c = 0; c < 8; c++) {
        int32_t col[8];
        for (int r=0;r<8;r++) col[r]=tmp[r*8+c];
        idct_1d(col);
        for (int r=0;r<8;r++) tmp[r*8+c]=col[r];
    }
    for (int r=0;r<8;r++)
        for (int c=0;c<8;c++) {
            int v = ((tmp[r*8+c]+16)>>5)+128;
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            dst[r*dst_stride+c]=(uint8_t)v;
        }
}

/* ── Types ─────────────────────────────────────────────────────────────── */
#define MAX_COMP 4
typedef struct {
    uint16_t code[256]; uint8_t len[256]; uint8_t sym[256]; int n;
} htable_t;
typedef struct { uint16_t qt[64]; } qtable_t;
typedef struct {
    uint8_t id, h, v, qtid, dc_id, ac_id;
    int dc_pred;
} comp_t;
typedef struct {
    const uint8_t *d; size_t sz, pos;
    uint32_t bits; int bits_left;
    htable_t dc[4], ac[4];
    qtable_t qt[4];
    comp_t comp[MAX_COMP];
    int ncomp;
    uint32_t width, height;
} jpg_t;

/* ── Huffman ────────────────────────────────────────────────────────────── */
static void build_htable(htable_t *h, const uint8_t *lengths, const uint8_t *vals) {
    int code=0, n=0;
    for (int len=1; len<=16; len++) {
        for (int i=0; i<lengths[len-1]; i++) {
            h->code[n]=(uint16_t)code;
            h->len[n]=(uint8_t)len;
            h->sym[n]=vals[n];
            n++; code++;
        }
        code<<=1;
    }
    h->n=n;
}

static int refill(jpg_t *j) {
    while (j->bits_left <= 24) {
        if (j->pos >= j->sz) return -1;
        uint8_t b = j->d[j->pos++];
        if (b == 0xFF) {
            uint8_t b2 = (j->pos < j->sz) ? j->d[j->pos] : 0;
            if (b2 == 0x00) j->pos++;
            else if (b2 >= 0xD0 && b2 <= 0xD7) j->pos++;
            else return -1;
        }
        j->bits = (j->bits<<8)|b;
        j->bits_left += 8;
    }
    return 0;
}
static int get_bits(jpg_t *j, int n) {
    if (!n) return 0;
    if (j->bits_left < n) refill(j);
    int v=(int)(j->bits>>(j->bits_left-n))&((1<<n)-1);
    j->bits_left-=n; return v;
}
static int huff_decode(jpg_t *j, const htable_t *h) {
    int code=0;
    for (int len=1; len<=16; len++) {
        if (j->bits_left < 1) refill(j);
        code=(code<<1)|((int)(j->bits>>(--j->bits_left))&1);
        for (int i=0;i<h->n;i++)
            if (h->len[i]==len && h->code[i]==(uint16_t)code) return h->sym[i];
    }
    return -1;
}
static int extend_sign(int v, int n) {
    if (!n) return 0;
    return (v < (1<<(n-1))) ? v-(1<<n)+1 : v;
}
static int decode_block(jpg_t *j, int16_t *blk, int ci) {
    jpg_memset(blk, 0, 64*sizeof(int16_t));
    int s = huff_decode(j, &j->dc[j->comp[ci].dc_id]);
    if (s < 0) return -1;
    j->comp[ci].dc_pred += extend_sign(get_bits(j, s), s);
    blk[0] = (int16_t)j->comp[ci].dc_pred;
    int k = 1;
    while (k < 64) {
        int rs = huff_decode(j, &j->ac[j->comp[ci].ac_id]);
        if (rs < 0) return -1;
        int run=rs>>4, sz=rs&0xF;
        if (!sz) { if (!run) break; k+=16; continue; }
        k += run;
        if (k < 64) blk[k++] = (int16_t)extend_sign(get_bits(j, sz), sz);
    }
    return 0;
}

/* ── YCbCr → ARGB (integer, no floats) ─────────────────────────────────── */
static uint8_t clamp8(int v) { if(v<0)return 0; if(v>255)return 255; return(uint8_t)v; }
static uint32_t ycbcr_argb(int Y, int Cb, int Cr) {
    /* Fixed-point: scale 1024 */
    int r = Y + ((1436*(Cr-128))>>10);
    int g = Y - ((352*(Cb-128))>>10) - ((731*(Cr-128))>>10);
    int b = Y + ((1815*(Cb-128))>>10);
    return 0xFF000000u|((uint32_t)clamp8(r)<<16)|((uint32_t)clamp8(g)<<8)|clamp8(b);
}

/* ── Marker helpers ─────────────────────────────────────────────────────── */
static uint16_t rd16(jpg_t *j) {
    if (j->pos+1>=j->sz) return 0;
    uint16_t v=(uint16_t)((j->d[j->pos]<<8)|j->d[j->pos+1]); j->pos+=2; return v;
}
static uint8_t rd8(jpg_t *j) { return j->pos<j->sz ? j->d[j->pos++] : 0; }

static void parse_dqt(jpg_t *j, int len) {
    int rem=len-2;
    while (rem >= 65) {
        int id=rd8(j)&0xF; rem--;
        for (int i=0;i<64;i++) j->qt[id&3].qt[i]=rd8(j);
        rem-=64;
    }
}
static void parse_dht(jpg_t *j, int len) {
    int rem=len-2;
    while (rem > 17) {
        uint8_t tc_th=rd8(j); rem--;
        int cls=(tc_th>>4)&1, id=tc_th&0xF;
        uint8_t lengths[16]; int total=0;
        for (int i=0;i<16;i++){lengths[i]=rd8(j);total+=lengths[i];rem--;}
        uint8_t vals[256]; int vi=0;
        for (int i=0;i<16;i++) for (int k=0;k<lengths[i];k++){vals[vi++]=rd8(j);rem--;}
        if (id < 4) build_htable(cls ? &j->ac[id] : &j->dc[id], lengths, vals);
    }
}
static void parse_sof0(jpg_t *j) {
    rd8(j); /* precision */
    j->height=(uint32_t)rd16(j); j->width=(uint32_t)rd16(j);
    j->ncomp=rd8(j); if(j->ncomp>MAX_COMP)j->ncomp=MAX_COMP;
    for(int i=0;i<j->ncomp;i++){
        j->comp[i].id=rd8(j);
        uint8_t sv=rd8(j); j->comp[i].h=(sv>>4)&0xF; j->comp[i].v=sv&0xF;
        j->comp[i].qtid=rd8(j);
    }
}
static void parse_sos(jpg_t *j) {
    int ns=rd8(j);
    for (int i=0;i<ns;i++){
        uint8_t cs=rd8(j), td=rd8(j);
        for(int k=0;k<j->ncomp;k++) if(j->comp[k].id==cs){j->comp[k].dc_id=(td>>4)&0xF;j->comp[k].ac_id=td&0xF;}
    }
    rd8(j); rd8(j); rd8(j);
}

/* ── Main ─────────────────────────────────────────────────────────────────── */
int img_jpg_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 4 || d[0]!=0xFF || d[1]!=0xD8) return -1;

    jpg_t *j = (jpg_t*)kmalloc(sizeof(jpg_t));
    if (!j) return -1;
    jpg_memset(j, 0, sizeof(jpg_t));
    j->d=d; j->sz=sz; j->pos=2;

    int sos=0;
    while (j->pos+1 < sz && !sos) {
        if (d[j->pos]!=0xFF){j->pos++;continue;}
        uint8_t m=d[j->pos+1]; j->pos+=2;
        if (m==0xD8||m==0x01||(m>=0xD0&&m<=0xD7)) continue;
        if (m==0xD9) break;
        uint16_t mlen=rd16(j);
        size_t end=j->pos+(uint32_t)(mlen-2);
        if      (m==0xDB) parse_dqt(j, mlen);
        else if (m==0xC0) parse_sof0(j);
        else if (m==0xC4) parse_dht(j, mlen);
        else if (m==0xDA) { parse_sos(j); sos=1; continue; }
        j->pos=end;
    }
    if (!sos || !j->width || !j->height || !j->ncomp) { kfree(j); return -1; }

    int h_max=1, v_max=1;
    for (int i=0;i<j->ncomp;i++){
        if(j->comp[i].h>h_max) h_max=j->comp[i].h;
        if(j->comp[i].v>v_max) v_max=j->comp[i].v;
    }

    int mcu_w=h_max*8, mcu_h=v_max*8;
    uint32_t mcu_cols=((uint32_t)j->width +(uint32_t)mcu_w-1)/(uint32_t)mcu_w;
    uint32_t mcu_rows=((uint32_t)j->height+(uint32_t)mcu_h-1)/(uint32_t)mcu_h;

    uint32_t W=j->width, H=j->height;
    uint32_t *px=(uint32_t*)kmalloc(W*H*4);
    if (!px) { kfree(j); return -1; }

    uint8_t *cbuf[MAX_COMP];
    for (int ci=0;ci<j->ncomp;ci++){
        cbuf[ci]=(uint8_t*)kmalloc((size_t)j->comp[ci].h*8*(size_t)j->comp[ci].v*8);
        if(!cbuf[ci]){for(int k=0;k<ci;k++)kfree(cbuf[k]);kfree(px);kfree(j);return -1;}
    }

    int16_t blk[64];
    int err=0;
    for (uint32_t mrow=0; mrow<mcu_rows && !err; mrow++) {
        for (uint32_t mcol=0; mcol<mcu_cols && !err; mcol++) {
            for (int ci=0;ci<j->ncomp;ci++){
                int bw=j->comp[ci].h*8;
                for (int by=0;by<j->comp[ci].v;by++) {
                    for (int bx=0;bx<j->comp[ci].h;bx++) {
                        if (decode_block(j,blk,ci)) { err=1; break; }
                        uint8_t tmp[64];
                        idct_block(blk, j->qt[j->comp[ci].qtid&3].qt, tmp, 8);
                        for (int r=0;r<8;r++)
                            for (int c=0;c<8;c++)
                                cbuf[ci][(by*8+r)*bw+bx*8+c]=tmp[r*8+c];
                    }
                    if(err) break;
                }
            }
            for (int py=0;py<mcu_h;py++){
                uint32_t iy=mrow*(uint32_t)mcu_h+(uint32_t)py;
                if(iy>=H) break;
                for (int ppx=0;ppx<mcu_w;ppx++){
                    uint32_t ix=mcol*(uint32_t)mcu_w+(uint32_t)ppx;
                    if(ix>=W) break;
                    uint32_t argb;
                    if (j->ncomp==1) {
                        int bw0=j->comp[0].h*8;
                        uint8_t v=(uint8_t)cbuf[0][(py*j->comp[0].v/v_max)*bw0+(ppx*j->comp[0].h/h_max)];
                        argb=0xFF000000u|((uint32_t)v<<16)|((uint32_t)v<<8)|v;
                    } else {
                        int bw0=j->comp[0].h*8,bw1=j->comp[1].h*8,bw2=j->comp[2].h*8;
                        int Y =cbuf[0][(py*j->comp[0].v/v_max)*bw0+(ppx*j->comp[0].h/h_max)];
                        int Cb=cbuf[1][(py*j->comp[1].v/v_max)*bw1+(ppx*j->comp[1].h/h_max)];
                        int Cr=cbuf[2][(py*j->comp[2].v/v_max)*bw2+(ppx*j->comp[2].h/h_max)];
                        argb=ycbcr_argb(Y,Cb,Cr);
                    }
                    px[iy*W+ix]=argb;
                }
            }
        }
    }

    for (int ci=0;ci<j->ncomp;ci++) kfree(cbuf[ci]);
    uint32_t rw=W, rh=H;
    kfree(j);
    out->pixels=px; out->width=rw; out->height=rh;
    return 0;
}
