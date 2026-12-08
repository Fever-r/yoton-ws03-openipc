/* ITU-T G.711 mu-law / A-law. Algorithm as in the public-domain Sun reference
 * implementation (CCITT G.711, 1972): segment search over the magnitude, then
 * 4 mantissa bits. Written from the published algorithm for ak_rtsp v2 (WS03). */
#include "g711.h"

static const int16_t seg_aend[8] = { 0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF };
static const int16_t seg_uend[8] = { 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF };

#define ULAW_BIAS 0x84   /* bias for linear code (16-bit domain) */
#define ULAW_CLIP 8159   /* 14-bit domain clip */

static int seg_search(int val, const int16_t *table, int size)
{
    for (int i = 0; i < size; i++)
        if (val <= table[i]) return i;
    return size;
}

uint8_t g711_linear_to_alaw(int16_t pcm16)
{
    int pcm = pcm16 >> 3;   /* 13-bit magnitude domain */
    int mask;
    if (pcm >= 0) {
        mask = 0xD5;        /* sign (7th) bit = 1, even bits inverted */
    } else {
        mask = 0x55;
        pcm = -pcm - 1;
    }
    int seg = seg_search(pcm, seg_aend, 8);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);
    int aval = seg << 4;
    if (seg < 2) aval |= (pcm >> 1) & 0x0F;
    else         aval |= (pcm >> seg) & 0x0F;
    return (uint8_t)(aval ^ mask);
}

int16_t g711_alaw_to_linear(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    int seg = (a & 0x70) >> 4;
    switch (seg) {
    case 0:  t += 8; break;
    case 1:  t += 0x108; break;
    default: t += 0x108; t <<= seg - 1; break;
    }
    return (int16_t)((a & 0x80) ? t : -t);
}

uint8_t g711_linear_to_ulaw(int16_t pcm16)
{
    int pcm = pcm16 >> 2;   /* 14-bit domain */
    int mask;
    if (pcm < 0) {
        pcm = -pcm;
        mask = 0x7F;
    } else {
        mask = 0xFF;
    }
    if (pcm > ULAW_CLIP) pcm = ULAW_CLIP;
    pcm += (ULAW_BIAS >> 2);
    int seg = seg_search(pcm, seg_uend, 8);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);
    int uval = (seg << 4) | ((pcm >> (seg + 1)) & 0x0F);
    return (uint8_t)(uval ^ mask);
}

int16_t g711_ulaw_to_linear(uint8_t u)
{
    u = (uint8_t)~u;
    int t = ((u & 0x0F) << 3) + ULAW_BIAS;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (ULAW_BIAS - t) : (t - ULAW_BIAS));
}

void g711_encode(int codec, const int16_t *in, uint8_t *out, size_t n)
{
    if (codec == 1) {
        for (size_t i = 0; i < n; i++) out[i] = g711_linear_to_alaw(in[i]);
    } else {
        for (size_t i = 0; i < n; i++) out[i] = g711_linear_to_ulaw(in[i]);
    }
}
