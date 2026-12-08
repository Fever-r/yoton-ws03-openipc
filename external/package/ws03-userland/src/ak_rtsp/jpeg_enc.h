#pragma once
/* Tiny baseline JPEG encoder (ISO/IEC 10918-1, JFIF), pure C, no libc beyond
 * memset/memcpy, integer-only (the AK3918 ARM926EJ-S has no FPU).
 *   - input: NV12 (Y plane + interleaved CbCr plane at half resolution)
 *   - output: YCbCr 4:2:0 (H2V2) or grayscale (Y only), standard Annex K
 *     quantisation tables scaled by quality (IJG formula) and standard
 *     Annex K Huffman tables.
 *   - any width/height (edges are replicated to fill partial MCUs).
 * ak_rtsp v2 (WS03 SNAP command). */
#include <stdint.h>
#include <stddef.h>

/* Returns the number of bytes written to out, or 0 on error (bad arguments
 * or out_cap too small). A safe out_cap is w*h*2 + 1024. */
size_t jpeg_encode_nv12(const uint8_t *y, int y_stride,
                        const uint8_t *uv, int uv_stride,
                        int width, int height, int quality, int grayscale,
                        uint8_t *out, size_t out_cap);
