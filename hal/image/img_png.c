/*
 * hal/image/img_png.c — PNG decoder
 * Supports: bit-depths 1/2/4/8/16, color types 0/2/3/4/6, all filter types,
 *           interlacing NOT supported (Adam7 skipped).
 * Includes a self-contained INFLATE (RFC 1951) + zlib (RFC 1950) decompressor.
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

/* ── minimal mem helpers ─────────────────────────────────────────────────── */
static void *img_memset(void *p, int v, size_t n) {
    uint8_t *b = (uint8_t*)p;
    while (n--) *b++ = (uint8_t)v;
    return p;
}
static void *img_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d2=(uint8_t*)dst; const uint8_t *s=(const uint8_t*)src;
    while (n--) *d2++=*s++;
    return dst;
}

/* ══════════════════════════════════════════════════════════════════════════
   INFLATE / DEFLATE decompressor
   ══════════════════════════════════════════════════════════════════════════ */
#define INFLATE_ERR  (-1)
#define MAXBITS      15
#define MAXLCODES   286
#define MAXDCODES    30
#define MAXCODES    (MAXLCODES+MAXDCODES)
#define FIXLCODES   288

typedef struct {
    const uint8_t *in;
    size_t         in_len;
    size_t         in_pos;
    int            bit_buf;
    int            bit_cnt;
    uint8_t       *out;
    size_t         out_len;
    size_t         out_pos;
} inflate_state_t;

typedef struct {
    int count[MAXBITS+1];
    int symbol[MAXCODES];
} huffman_t;

static int inf_bit(inflate_state_t *s) {
    if (s->bit_cnt == 0) {
        if (s->in_pos >= s->in_len) return INFLATE_ERR;
        s->bit_buf = s->in[s->in_pos++];
        s->bit_cnt = 8;
    }
    int bit = s->bit_buf & 1;
    s->bit_buf >>= 1;
    s->bit_cnt--;
    return bit;
}
static int inf_bits(inflate_state_t *s, int n) {
    int val = 0;
    for (int i = 0; i < n; i++) {
        int b = inf_bit(s);
        if (b < 0) return INFLATE_ERR;
        val |= (b << i);
    }
    return val;
}
static int inf_stored(inflate_state_t *s) {
    s->bit_buf = 0; s->bit_cnt = 0;
    if (s->in_pos + 4 > s->in_len) return INFLATE_ERR;
    uint16_t len  = (uint16_t)(s->in[s->in_pos]   | (s->in[s->in_pos+1]<<8));
    uint16_t nlen = (uint16_t)(s->in[s->in_pos+2] | (s->in[s->in_pos+3]<<8));
    s->in_pos += 4;
    if ((uint16_t)(~nlen) != len) return INFLATE_ERR;
    if (s->in_pos + len > s->in_len) return INFLATE_ERR;
    if (s->out_pos + len > s->out_len) return INFLATE_ERR;
    img_memcpy(s->out + s->out_pos, s->in + s->in_pos, len);
    s->in_pos  += len;
    s->out_pos += len;
    return 0;
}
static int build_huffman(huffman_t *h, const int *lens, int n) {
    int offs[MAXBITS+1];
    img_memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n; i++) if (lens[i]) h->count[lens[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (int i = 1; i <= MAXBITS; i++) {
        left = (left << 1) - h->count[i];
        if (left < 0) return INFLATE_ERR;
    }
    offs[1] = 0;
    for (int i = 1; i < MAXBITS; i++) offs[i+1] = offs[i] + h->count[i];
    for (int i = 0; i < n; i++) if (lens[i]) h->symbol[offs[lens[i]]++] = i;
    return 0;
}
static int decode_sym(inflate_state_t *s, const huffman_t *h) {
    int code=0, first=0, idx=0;
    for (int len = 1; len <= MAXBITS; len++) {
        int b = inf_bit(s);
        if (b < 0) return INFLATE_ERR;
        code |= b;
        int count = h->count[len];
        if (code - count < first) return h->symbol[idx + (code - first)];
        idx   += count;
        first  = (first + count) << 1;
        code <<= 1;
    }
    return INFLATE_ERR;
}
static int inf_codes(inflate_state_t *s, const huffman_t *lh, const huffman_t *dh) {
    static const int lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const int lext[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const int dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const int dext[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    for (;;) {
        int sym = decode_sym(s, lh);
        if (sym < 0) return INFLATE_ERR;
        if (sym == 256) return 0;
        if (sym < 256) {
            if (s->out_pos >= s->out_len) return INFLATE_ERR;
            s->out[s->out_pos++] = (uint8_t)sym;
        } else {
            sym -= 257;
            if (sym >= 29) return INFLATE_ERR;
            int ex = inf_bits(s, lext[sym]);
            if (ex < 0) return INFLATE_ERR;
            int len = lbase[sym] + ex;
            int dist_sym = decode_sym(s, dh);
            if (dist_sym < 0 || dist_sym >= 30) return INFLATE_ERR;
            int dex = inf_bits(s, dext[dist_sym]);
            if (dex < 0) return INFLATE_ERR;
            int dist = dbase[dist_sym] + dex;
            if ((int)s->out_pos < dist) return INFLATE_ERR;
            if (s->out_pos + (size_t)len > s->out_len) return INFLATE_ERR;
            for (int k = 0; k < len; k++) {
                s->out[s->out_pos] = s->out[s->out_pos - (size_t)dist];
                s->out_pos++;
            }
        }
    }
}
static int inf_fixed(inflate_state_t *s) {
    int lens[FIXLCODES + MAXDCODES];
    int i;
    for (i=0;i<144;i++) lens[i]=8;
    for (;i<256;i++) lens[i]=9;
    for (;i<280;i++) lens[i]=7;
    for (;i<FIXLCODES;i++) lens[i]=8;
    for (;i<FIXLCODES+MAXDCODES;i++) lens[i]=5;
    huffman_t lh, dh;
    if (build_huffman(&lh, lens, FIXLCODES) || build_huffman(&dh, lens+FIXLCODES, MAXDCODES)) return INFLATE_ERR;
    return inf_codes(s, &lh, &dh);
}
static int inf_dynamic(inflate_state_t *s) {
    static const int order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    int hlit  = inf_bits(s,5); if(hlit <0) return INFLATE_ERR; hlit  += 257;
    int hdist = inf_bits(s,5); if(hdist<0) return INFLATE_ERR; hdist += 1;
    int hclen = inf_bits(s,4); if(hclen<0) return INFLATE_ERR; hclen += 4;
    int clens[19]; img_memset(clens, 0, sizeof(clens));
    for (int i = 0; i < hclen; i++) { int v=inf_bits(s,3); if(v<0) return INFLATE_ERR; clens[order[i]]=v; }
    huffman_t ch;
    if (build_huffman(&ch, clens, 19)) return INFLATE_ERR;
    int lens[MAXLCODES + MAXDCODES], n = hlit + hdist, i = 0;
    img_memset(lens, 0, sizeof(lens));
    while (i < n) {
        int sym = decode_sym(s, &ch);
        if (sym < 0 || sym > 18) return INFLATE_ERR;
        if (sym < 16) { lens[i++] = sym; }
        else if (sym == 16) {
            if (i == 0) return INFLATE_ERR;
            int rep = inf_bits(s,2); if(rep<0) return INFLATE_ERR; rep+=3;
            while (rep-- && i < n) lens[i] = lens[i-1], i++;
        } else if (sym == 17) {
            int rep = inf_bits(s,3); if(rep<0) return INFLATE_ERR; rep+=3;
            while (rep-- && i < n) lens[i++] = 0;
        } else {
            int rep = inf_bits(s,7); if(rep<0) return INFLATE_ERR; rep+=11;
            while (rep-- && i < n) lens[i++] = 0;
        }
    }
    huffman_t lh, dh;
    if (build_huffman(&lh, lens, hlit) || build_huffman(&dh, lens+hlit, hdist)) return INFLATE_ERR;
    return inf_codes(s, &lh, &dh);
}
static int inflate_buf(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len, size_t *out_used) {
    inflate_state_t s = { in, in_len, 0, 0, 0, out, out_len, 0 };
    int final;
    do {
        int f = inf_bit(&s); if(f<0) return INFLATE_ERR; final = f;
        int type = inf_bits(&s, 2); if(type<0) return INFLATE_ERR;
        int r;
        if      (type == 0) r = inf_stored(&s);
        else if (type == 1) r = inf_fixed(&s);
        else if (type == 2) r = inf_dynamic(&s);
        else return INFLATE_ERR;
        if (r) return INFLATE_ERR;
    } while (!final);
    *out_used = s.out_pos;
    return 0;
}
/* zlib wrapper: skip 2-byte header, ignore adler32 trailer */
static int zlib_inflate(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len, size_t *out_used) {
    if (in_len < 2) return INFLATE_ERR;
    return inflate_buf(in+2, in_len-2, out, out_len, out_used);
}

/* ══════════════════════════════════════════════════════════════════════════
   PNG decoder
   ══════════════════════════════════════════════════════════════════════════ */
#define PNG_CT_GRAY   0
#define PNG_CT_RGB    2
#define PNG_CT_INDEX  3
#define PNG_CT_GRAYA  4
#define PNG_CT_RGBA   6

#define RB32(p) ((uint32_t)((p)[0]<<24|(p)[1]<<16|(p)[2]<<8|(p)[3]))

static int paeth(int a, int b, int c) {
    int p=a+b-c, pa=p-a, pb=p-b, pc=p-c;
    if (pa<0) pa=-pa;
    if (pb<0) pb=-pb;
    if (pc<0) pc=-pc;
    if(pa<=pb && pa<=pc) return a;
    if(pb<=pc) return b;
    return c;
}

int img_png_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 8) return -1;
    /* signature */
    static const uint8_t sig[8] = {0x89,'P','N','G','\r','\n',0x1A,'\n'};
    for (int i=0;i<8;i++) if(d[i]!=sig[i]) return -1;

    uint32_t w=0, h=0, bpc=0, ctype=0;
    uint32_t pal[256]; img_memset(pal,0,sizeof(pal));
    uint8_t  pal_a[256]; img_memset(pal_a,0xFF,sizeof(pal_a));

    /* Collect IDAT chunks */
    size_t idat_cap = sz;
    uint8_t *idat = (uint8_t*)kmalloc(idat_cap);
    if (!idat) return -1;
    size_t idat_len = 0;

    size_t p = 8;
    while (p + 12 <= sz) {
        uint32_t clen = RB32(d+p); p+=4;
        uint32_t type = RB32(d+p); p+=4;
        if (p + clen + 4 > sz) break;
        const uint8_t *cd = d+p;

        if (type == 0x49484452UL) { /* IHDR */
            if (clen < 13) { kfree(idat); return -1; }
            w = RB32(cd); h = RB32(cd+4);
            bpc = cd[8]; ctype = cd[9];
            if (cd[10]!=0||cd[11]!=0||cd[12]!=0) { kfree(idat); return -1; } /* unsupported compress/filter/interlace */
        } else if (type == 0x504C5445UL) { /* PLTE */
            uint32_t n = clen/3;
            for (uint32_t i=0;i<n&&i<256;i++) pal[i] = 0xFF000000u|((uint32_t)cd[i*3]<<16)|((uint32_t)cd[i*3+1]<<8)|cd[i*3+2];
        } else if (type == 0x74524E53UL) { /* tRNS */
            if (ctype==3) { for(uint32_t i=0;i<clen&&i<256;i++) { pal_a[i]=cd[i]; pal[i]=(pal[i]&0x00FFFFFFu)|((uint32_t)cd[i]<<24); } }
            else if (ctype==0&&clen>=2) { /* gray key — mark transparent later */ (void)cd; }
            else if (ctype==2&&clen>=6) { /* rgb key — ignore */ }
        } else if (type == 0x49444154UL) { /* IDAT */
            if (idat_len + clen > idat_cap) { kfree(idat); return -1; }
            img_memcpy(idat+idat_len, cd, clen);
            idat_len += clen;
        } else if (type == 0x49454E44UL) { /* IEND */
            break;
        }
        p += clen + 4; /* skip data + CRC */
    }

    if (w==0||h==0||idat_len==0) { kfree(idat); return -1; }

    /* Channels and bits per pixel */
    int chans;
    switch(ctype) {
        case PNG_CT_GRAY:  chans=1; break;
        case PNG_CT_RGB:   chans=3; break;
        case PNG_CT_INDEX: chans=1; break;
        case PNG_CT_GRAYA: chans=2; break;
        case PNG_CT_RGBA:  chans=4; break;
        default: kfree(idat); return -1;
    }
    uint32_t bytes_per_sample = (bpc <= 8) ? 1 : 2;
    uint32_t stride = ((w * (uint32_t)chans * bpc + 7) / 8);
    size_t   raw_size = (size_t)(stride + 1) * h;
    uint8_t *raw = (uint8_t*)kmalloc(raw_size);
    if (!raw) { kfree(idat); return -1; }
    size_t out_used = 0;
    if (zlib_inflate(idat, idat_len, raw, raw_size, &out_used)) { kfree(raw); kfree(idat); return -1; }
    kfree(idat);

    uint32_t *px = (uint32_t*)kmalloc(w * h * 4);
    if (!px) { kfree(raw); return -1; }

    uint32_t bpp_bytes = ((uint32_t)chans * bpc + 7) / 8;
    if (bpp_bytes == 0) bpp_bytes = 1;

    uint8_t *prev_row = (uint8_t*)kmalloc(stride);
    if (!prev_row) { kfree(px); kfree(raw); return -1; }
    img_memset(prev_row, 0, stride);

    size_t rp = 0;
    for (uint32_t y = 0; y < h; y++) {
        if (rp >= out_used) break;
        uint8_t filter = raw[rp++];
        uint8_t *row   = raw + rp;

        /* Apply filter */
        for (uint32_t x = 0; x < stride; x++) {
            uint8_t a = (x >= bpp_bytes) ? row[x - bpp_bytes] : 0;
            uint8_t b = prev_row[x];
            uint8_t c = (x >= bpp_bytes) ? prev_row[x - bpp_bytes] : 0;
            switch (filter) {
                case 0: break;
                case 1: row[x] += a; break;
                case 2: row[x] += b; break;
                case 3: row[x] += (uint8_t)((a+b)/2); break;
                case 4: row[x] += (uint8_t)paeth(a,b,c); break;
            }
        }
        img_memcpy(prev_row, row, stride);

        /* Convert to ARGB */
        for (uint32_t x = 0; x < w; x++) {
            uint32_t argb = 0xFF000000u;
            if (ctype == PNG_CT_INDEX) {
                uint32_t idx;
                if      (bpc == 8) idx = row[x];
                else if (bpc == 4) idx = (x&1) ? (row[x/2]&0xF) : (row[x/2]>>4);
                else if (bpc == 2) idx = (row[x/4] >> (6-2*(x%4))) & 3;
                else               idx = (row[x/8] >> (7-(x%8))) & 1;
                argb = pal[idx & 0xFF];
            } else if (ctype == PNG_CT_GRAY) {
                uint8_t v = (bpc == 16) ? row[x*2] : (bpc == 8) ? row[x] :
                            (bpc == 4)  ? ((x&1)?(row[x/2]&0xF):(row[x/2]>>4))*17 :
                            (bpc == 2)  ? ((row[x/4]>>(6-2*(x%4)))&3)*85 :
                                          ((row[x/8]>>(7-(x%8)))&1)*255;
                argb = 0xFF000000u | (v<<16)|(v<<8)|v;
            } else if (ctype == PNG_CT_GRAYA) {
                uint32_t off = x * (uint32_t)bytes_per_sample * 2;
                uint8_t v = row[off]; uint8_t a = row[off+bytes_per_sample];
                argb = ((uint32_t)a<<24)|(v<<16)|(v<<8)|v;
            } else if (ctype == PNG_CT_RGB) {
                uint32_t off = x * 3 * bytes_per_sample;
                uint8_t r2=row[off], g2=row[off+bytes_per_sample], b2=row[off+2*bytes_per_sample];
                argb = 0xFF000000u|((uint32_t)r2<<16)|((uint32_t)g2<<8)|b2;
            } else { /* RGBA */
                uint32_t off = x * 4 * bytes_per_sample;
                uint8_t r2=row[off], g2=row[off+bytes_per_sample], b2=row[off+2*bytes_per_sample], a2=row[off+3*bytes_per_sample];
                argb = ((uint32_t)a2<<24)|((uint32_t)r2<<16)|((uint32_t)g2<<8)|b2;
            }
            px[y * w + x] = argb;
        }
        rp += stride;
    }

    kfree(prev_row);
    kfree(raw);
    out->pixels = px;
    out->width  = w;
    out->height = h;
    return 0;
}
