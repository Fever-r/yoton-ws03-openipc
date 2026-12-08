/* Tiny baseline JPEG encoder for NV12 frames — see jpeg_enc.h.
 *
 * Forward DCT: the Loeffler/Ligtenberg/Moschytz integer algorithm with
 * 13-bit fixed-point constants (the same maths as the IJG "islow" DCT),
 * output scaled by 8. Quantisation divides by 8*Q with rounding.
 * Tables: ITU-T T.81 Annex K.1 (quantisation) and K.3 (Huffman). */
#include <string.h>
#include "jpeg_enc.h"

/* ---------------------------------------------------------------- tables */
static const uint8_t k_zigzag[64] = {   /* zigzag position -> natural index */
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static const uint8_t k_std_lum_q[64] = {  /* natural order, Annex K.1 */
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99,
};

static const uint8_t k_std_chr_q[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

static const uint8_t k_dc_lum_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_chr_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_vals[12]     = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

static const uint8_t k_ac_lum_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t k_ac_lum_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

static const uint8_t k_ac_chr_bits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t k_ac_chr_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

/* ---------------------------------------------------------------- state */
typedef struct { uint16_t code[256]; uint8_t size[256]; } huff_t;

typedef struct {
    uint8_t *out;
    size_t   cap, pos;
    uint32_t bitbuf;
    int      bitcnt;
    int      overflow;
    int      qdiv[2][64];        /* 8*Q in natural order, per table */
    uint8_t  qtab[2][64];        /* scaled quant tables, natural order */
    huff_t   dc[2], ac[2];
} jenc_t;

static void put_byte(jenc_t *e, uint8_t b)
{
    if (e->pos < e->cap) e->out[e->pos++] = b;
    else e->overflow = 1;
}

static void put_u16(jenc_t *e, unsigned v) { put_byte(e, (uint8_t)(v >> 8)); put_byte(e, (uint8_t)v); }

static void put_bits(jenc_t *e, uint32_t code, int size)
{
    e->bitbuf = (e->bitbuf << size) | (code & ((1u << size) - 1));
    e->bitcnt += size;
    while (e->bitcnt >= 8) {
        uint8_t b = (uint8_t)(e->bitbuf >> (e->bitcnt - 8));
        put_byte(e, b);
        if (b == 0xFF) put_byte(e, 0x00);   /* byte stuffing */
        e->bitcnt -= 8;
    }
}

static void flush_bits(jenc_t *e)
{
    if (e->bitcnt > 0) put_bits(e, 0x7F, 8 - e->bitcnt);  /* pad with 1s */
    e->bitbuf = 0; e->bitcnt = 0;
}

static void build_huff(huff_t *h, const uint8_t bits[16], const uint8_t *vals)
{
    memset(h, 0, sizeof(*h));
    unsigned code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++) {
        for (int i = 0; i < bits[len - 1]; i++) {
            h->code[vals[k]] = (uint16_t)code;
            h->size[vals[k]] = (uint8_t)len;
            code++; k++;
        }
        code <<= 1;
    }
}

static void scale_qtable(uint8_t out[64], const uint8_t in[64], int quality)
{
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (int i = 0; i < 64; i++) {
        int t = (in[i] * scale + 50) / 100;
        if (t < 1) t = 1;
        if (t > 255) t = 255;
        out[i] = (uint8_t)t;
    }
}

/* ---------------------------------------------------------------- DCT */
#define CONST_BITS 13
#define PASS1_BITS 2
#define FIX_0_298631336  2446
#define FIX_0_390180644  3196
#define FIX_0_541196100  4433
#define FIX_0_765366865  6270
#define FIX_0_899976223  7373
#define FIX_1_175875602  9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172
#define DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))

/* In-place forward DCT on level-shifted samples; result = 8 * true DCT. */
static void fdct_islow(int32_t *d)
{
    int32_t tmp0, tmp1, tmp2, tmp3, tmp4, tmp5, tmp6, tmp7;
    int32_t tmp10, tmp11, tmp12, tmp13, z1, z2, z3, z4, z5;
    int32_t *p;
    int i;

    for (p = d, i = 0; i < 8; i++, p += 8) {          /* rows */
        tmp0 = p[0] + p[7]; tmp7 = p[0] - p[7];
        tmp1 = p[1] + p[6]; tmp6 = p[1] - p[6];
        tmp2 = p[2] + p[5]; tmp5 = p[2] - p[5];
        tmp3 = p[3] + p[4]; tmp4 = p[3] - p[4];
        tmp10 = tmp0 + tmp3; tmp13 = tmp0 - tmp3;
        tmp11 = tmp1 + tmp2; tmp12 = tmp1 - tmp2;
        p[0] = (tmp10 + tmp11) << PASS1_BITS;
        p[4] = (tmp10 - tmp11) << PASS1_BITS;
        z1 = (tmp12 + tmp13) * FIX_0_541196100;
        p[2] = DESCALE(z1 + tmp13 * FIX_0_765366865, CONST_BITS - PASS1_BITS);
        p[6] = DESCALE(z1 - tmp12 * FIX_1_847759065, CONST_BITS - PASS1_BITS);
        z1 = tmp4 + tmp7; z2 = tmp5 + tmp6; z3 = tmp4 + tmp6; z4 = tmp5 + tmp7;
        z5 = (z3 + z4) * FIX_1_175875602;
        tmp4 *= FIX_0_298631336; tmp5 *= FIX_2_053119869;
        tmp6 *= FIX_3_072711026; tmp7 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223; z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560; z4 *= -FIX_0_390180644;
        z3 += z5; z4 += z5;
        p[7] = DESCALE(tmp4 + z1 + z3, CONST_BITS - PASS1_BITS);
        p[5] = DESCALE(tmp5 + z2 + z4, CONST_BITS - PASS1_BITS);
        p[3] = DESCALE(tmp6 + z2 + z3, CONST_BITS - PASS1_BITS);
        p[1] = DESCALE(tmp7 + z1 + z4, CONST_BITS - PASS1_BITS);
    }
    for (p = d, i = 0; i < 8; i++, p++) {             /* columns */
        tmp0 = p[0] + p[56]; tmp7 = p[0] - p[56];
        tmp1 = p[8] + p[48]; tmp6 = p[8] - p[48];
        tmp2 = p[16] + p[40]; tmp5 = p[16] - p[40];
        tmp3 = p[24] + p[32]; tmp4 = p[24] - p[32];
        tmp10 = tmp0 + tmp3; tmp13 = tmp0 - tmp3;
        tmp11 = tmp1 + tmp2; tmp12 = tmp1 - tmp2;
        p[0]  = DESCALE(tmp10 + tmp11, PASS1_BITS);
        p[32] = DESCALE(tmp10 - tmp11, PASS1_BITS);
        z1 = (tmp12 + tmp13) * FIX_0_541196100;
        p[16] = DESCALE(z1 + tmp13 * FIX_0_765366865, CONST_BITS + PASS1_BITS);
        p[48] = DESCALE(z1 - tmp12 * FIX_1_847759065, CONST_BITS + PASS1_BITS);
        z1 = tmp4 + tmp7; z2 = tmp5 + tmp6; z3 = tmp4 + tmp6; z4 = tmp5 + tmp7;
        z5 = (z3 + z4) * FIX_1_175875602;
        tmp4 *= FIX_0_298631336; tmp5 *= FIX_2_053119869;
        tmp6 *= FIX_3_072711026; tmp7 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223; z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560; z4 *= -FIX_0_390180644;
        z3 += z5; z4 += z5;
        p[56] = DESCALE(tmp4 + z1 + z3, CONST_BITS + PASS1_BITS);
        p[40] = DESCALE(tmp5 + z2 + z4, CONST_BITS + PASS1_BITS);
        p[24] = DESCALE(tmp6 + z2 + z3, CONST_BITS + PASS1_BITS);
        p[8]  = DESCALE(tmp7 + z1 + z4, CONST_BITS + PASS1_BITS);
    }
}

/* ---------------------------------------------------------------- blocks */
static int bit_category(int v)
{
    if (v < 0) v = -v;
    int n = 0;
    while (v) { n++; v >>= 1; }
    return n;
}

static void encode_block(jenc_t *e, int32_t blk[64], int tbl, int *dc_pred)
{
    int32_t q[64];
    fdct_islow(blk);
    for (int k = 0; k < 64; k++) {
        int n = k_zigzag[k];
        int32_t c = blk[n];
        int32_t div = e->qdiv[tbl][n];
        q[k] = c >= 0 ? (c + div / 2) / div : -((-c + div / 2) / div);
    }

    const huff_t *dc = &e->dc[tbl], *ac = &e->ac[tbl];
    int diff = q[0] - *dc_pred;
    *dc_pred = q[0];
    int cat = bit_category(diff);
    put_bits(e, dc->code[cat], dc->size[cat]);
    if (cat) put_bits(e, (uint32_t)(diff < 0 ? diff - 1 : diff), cat);

    int run = 0;
    for (int k = 1; k < 64; k++) {
        int v = q[k];
        if (v == 0) { run++; continue; }
        while (run > 15) {                            /* ZRL */
            put_bits(e, ac->code[0xF0], ac->size[0xF0]);
            run -= 16;
        }
        cat = bit_category(v);
        int sym = (run << 4) | cat;
        put_bits(e, ac->code[sym], ac->size[sym]);
        put_bits(e, (uint32_t)(v < 0 ? v - 1 : v), cat);
        run = 0;
    }
    if (run) put_bits(e, ac->code[0x00], ac->size[0x00]);   /* EOB */
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void load_y_block(int32_t blk[64], const uint8_t *y, int stride, int w, int h, int x0, int y0)
{
    for (int r = 0; r < 8; r++) {
        const uint8_t *row = y + (size_t)clampi(y0 + r, 0, h - 1) * stride;
        for (int c = 0; c < 8; c++)
            blk[r * 8 + c] = (int32_t)row[clampi(x0 + c, 0, w - 1)] - 128;
    }
}

/* comp: 0 = Cb (byte 0 of each NV12 pair), 1 = Cr (byte 1). Chroma plane is cw x ch. */
static void load_c_block(int32_t blk[64], const uint8_t *uv, int stride, int cw, int ch,
                         int x0, int y0, int comp)
{
    for (int r = 0; r < 8; r++) {
        const uint8_t *row = uv + (size_t)clampi(y0 + r, 0, ch - 1) * stride;
        for (int c = 0; c < 8; c++)
            blk[r * 8 + c] = (int32_t)row[clampi(x0 + c, 0, cw - 1) * 2 + comp] - 128;
    }
}

/* ---------------------------------------------------------------- headers */
static void write_dht(jenc_t *e, int cls_id, const uint8_t bits[16], const uint8_t *vals)
{
    int n = 0;
    for (int i = 0; i < 16; i++) n += bits[i];
    put_u16(e, 0xFFC4);
    put_u16(e, (unsigned)(2 + 1 + 16 + n));
    put_byte(e, (uint8_t)cls_id);
    for (int i = 0; i < 16; i++) put_byte(e, bits[i]);
    for (int i = 0; i < n; i++) put_byte(e, vals[i]);
}

static void write_headers(jenc_t *e, int w, int h, int gray)
{
    static const uint8_t jfif[14] = { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    put_u16(e, 0xFFD8);                               /* SOI */
    put_u16(e, 0xFFE0); put_u16(e, 16);               /* APP0 JFIF */
    for (int i = 0; i < 14; i++) put_byte(e, jfif[i]);

    int ntab = gray ? 1 : 2;
    for (int t = 0; t < ntab; t++) {                  /* DQT */
        put_u16(e, 0xFFDB); put_u16(e, 67);
        put_byte(e, (uint8_t)t);
        for (int k = 0; k < 64; k++) put_byte(e, e->qtab[t][k_zigzag[k]]);
    }

    int ncomp = gray ? 1 : 3;                         /* SOF0 */
    put_u16(e, 0xFFC0); put_u16(e, (unsigned)(8 + 3 * ncomp));
    put_byte(e, 8); put_u16(e, (unsigned)h); put_u16(e, (unsigned)w);
    put_byte(e, (uint8_t)ncomp);
    if (gray) {
        put_byte(e, 1); put_byte(e, 0x11); put_byte(e, 0);
    } else {
        put_byte(e, 1); put_byte(e, 0x22); put_byte(e, 0);
        put_byte(e, 2); put_byte(e, 0x11); put_byte(e, 1);
        put_byte(e, 3); put_byte(e, 0x11); put_byte(e, 1);
    }

    write_dht(e, 0x00, k_dc_lum_bits, k_dc_vals);
    write_dht(e, 0x10, k_ac_lum_bits, k_ac_lum_vals);
    if (!gray) {
        write_dht(e, 0x01, k_dc_chr_bits, k_dc_vals);
        write_dht(e, 0x11, k_ac_chr_bits, k_ac_chr_vals);
    }

    put_u16(e, 0xFFDA); put_u16(e, (unsigned)(6 + 2 * ncomp));   /* SOS */
    put_byte(e, (uint8_t)ncomp);
    put_byte(e, 1); put_byte(e, 0x00);
    if (!gray) { put_byte(e, 2); put_byte(e, 0x11); put_byte(e, 3); put_byte(e, 0x11); }
    put_byte(e, 0); put_byte(e, 63); put_byte(e, 0);
}

/* ---------------------------------------------------------------- API */
size_t jpeg_encode_nv12(const uint8_t *y, int y_stride,
                        const uint8_t *uv, int uv_stride,
                        int width, int height, int quality, int grayscale,
                        uint8_t *out, size_t out_cap)
{
    if (!y || !out || width <= 0 || height <= 0 || width > 65535 || height > 65535) return 0;
    if (!grayscale && !uv) return 0;

    static jenc_t e;   /* ~4.5 KB; static keeps it off small thread stacks (not re-entrant) */
    memset(&e, 0, sizeof(e));
    e.out = out; e.cap = out_cap;
    scale_qtable(e.qtab[0], k_std_lum_q, quality);
    scale_qtable(e.qtab[1], k_std_chr_q, quality);
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 64; i++) e.qdiv[t][i] = 8 * e.qtab[t][i];
    build_huff(&e.dc[0], k_dc_lum_bits, k_dc_vals);
    build_huff(&e.ac[0], k_ac_lum_bits, k_ac_lum_vals);
    build_huff(&e.dc[1], k_dc_chr_bits, k_dc_vals);
    build_huff(&e.ac[1], k_ac_chr_bits, k_ac_chr_vals);

    write_headers(&e, width, height, grayscale);

    int32_t blk[64];
    int pred_y = 0, pred_cb = 0, pred_cr = 0;
    if (grayscale) {
        for (int by = 0; by < height; by += 8)
            for (int bx = 0; bx < width; bx += 8) {
                load_y_block(blk, y, y_stride, width, height, bx, by);
                encode_block(&e, blk, 0, &pred_y);
            }
    } else {
        int cw = (width + 1) / 2, ch = (height + 1) / 2;
        for (int my = 0; my < height; my += 16)
            for (int mx = 0; mx < width; mx += 16) {
                for (int sub = 0; sub < 4; sub++) {
                    load_y_block(blk, y, y_stride, width, height,
                                 mx + (sub & 1) * 8, my + (sub >> 1) * 8);
                    encode_block(&e, blk, 0, &pred_y);
                }
                load_c_block(blk, uv, uv_stride, cw, ch, mx / 2, my / 2, 0);
                encode_block(&e, blk, 1, &pred_cb);
                load_c_block(blk, uv, uv_stride, cw, ch, mx / 2, my / 2, 1);
                encode_block(&e, blk, 1, &pred_cr);
            }
    }
    flush_bits(&e);
    put_u16(&e, 0xFFD9);                              /* EOI */
    return e.overflow ? 0 : e.pos;
}
