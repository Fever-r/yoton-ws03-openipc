#pragma once
/* H.264 Annex-B helpers shared by the RTSP fan-out and the live probe.
 *
 * Extracted from rtsp.c on 2026-11-29 so the start-code scan, the NAL map and
 * the SPS/PPS cache can be exercised by a host unit test
 * (an internal host test, test_nal_split.c) - the camera could
 * not be used to validate them (see REPORT_BATCH1.md §5).
 *
 * Audit A F4: byte-at-a-time loops replaced by a memchr scan (musl's memchr
 * is word-at-a-time SWAR) and the SPS/PPS scan stops at the first VCL NAL.
 * Audit A F5: the NAL map lets the caller put the RTP marker bit on the last
 * packet of the LAST VCL NAL only.
 */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t off;    /* first byte of the NAL header (after the start code) */
    uint32_t len;    /* NAL bytes, header included                        */
    uint8_t  type;   /* nal_unit_type (the low 5 bits of the header)      */
} NalRef;

/* First 00 00 01 / 00 00 00 01 at or after p, or NULL. */
const uint8_t *nal_find_sc(const uint8_t *p, size_t n);

/* Length of the start code at sc: 3 or 4. */
size_t nal_sc_len(const uint8_t *sc);

/* Copy SPS (7) / PPS (8), each with a 4-byte start code, into out; stop at
 * the first VCL NAL (type 1..5).  Returns the number of bytes written. */
size_t nal_scan_sps_pps(const uint8_t *data, size_t len, uint8_t *out, size_t cap);

/* Fill out[] with the NAL map of data[0..len).  Returns the count (<= max). */
int nal_split(const uint8_t *data, size_t len, NalRef *out, int max);
