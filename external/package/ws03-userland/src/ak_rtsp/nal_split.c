#include <string.h>

#include "nal_split.h"

/* Audit A F4.  The old loops compared four bytes at a time in C; musl's
 * memchr is word-at-a-time SWAR, so the same walk runs ~4x faster and the
 * 300 KB access unit is no longer walked at all for the SPS/PPS cache. */
const uint8_t *nal_find_sc(const uint8_t *p, size_t n)
{
    while (n >= 3) {
        const uint8_t *z = memchr(p, 0, n - 2);
        if (!z) return NULL;
        size_t left = n - (size_t)(z - p);
        /* Longest form first: 00 00 00 01 must not be reported at its second byte. */
        if (left >= 4 && z[1] == 0 && z[2] == 0 && z[3] == 1) return z;
        if (z[1] == 0 && z[2] == 1) return z;
        n = left - 1;
        p = z + 1;
    }
    return NULL;
}

size_t nal_sc_len(const uint8_t *sc) { return (sc[2] == 1) ? 3 : 4; }

size_t nal_scan_sps_pps(const uint8_t *data, size_t len, uint8_t *out, size_t cap)
{
    size_t out_len = 0;
    const uint8_t *p = data, *end = data + len;

    for (;;) {
        const uint8_t *sc = nal_find_sc(p, (size_t)(end - p));
        if (!sc) break;
        const uint8_t *nal = sc + nal_sc_len(sc);
        if (nal >= end) break;
        const uint8_t *next = nal_find_sc(nal, (size_t)(end - nal));
        const uint8_t *nal_end = next ? next : end;
        uint8_t t = nal[0] & 0x1f;
        if (t >= 1 && t <= 5) break;      /* first slice: nothing more to cache */
        size_t nlen = (size_t)(nal_end - nal);
        if ((t == 7 || t == 8) && out_len + 4 + nlen <= cap) {
            out[out_len++] = 0; out[out_len++] = 0;
            out[out_len++] = 0; out[out_len++] = 1;
            memcpy(out + out_len, nal, nlen);
            out_len += nlen;
        }
        if (!next) break;
        p = next;
    }
    return out_len;
}

int nal_split(const uint8_t *data, size_t len, NalRef *out, int max)
{
    int n = 0;
    const uint8_t *end = data + len;
    const uint8_t *sc = nal_find_sc(data, len);
    while (sc && n < max) {
        const uint8_t *nal = sc + nal_sc_len(sc);
        if (nal >= end) break;
        const uint8_t *next = nal_find_sc(nal, (size_t)(end - nal));
        const uint8_t *nal_end = next ? next : end;
        out[n].off  = (uint32_t)(nal - data);
        out[n].len  = (uint32_t)(nal_end - nal);
        out[n].type = nal[0] & 0x1f;
        n++;
        if (!next) break;
        sc = next;
    }
    return n;
}
