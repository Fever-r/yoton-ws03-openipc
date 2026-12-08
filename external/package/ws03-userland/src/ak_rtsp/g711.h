#pragma once
/* ITU-T G.711 mu-law (PCMU) and A-law (PCMA) codecs, pure C, no tables.
 * Same segment/bias arithmetic as the public-domain Sun Microsystems
 * reference (g711.c): 16-bit linear in, 8-bit code out. ak_rtsp v2 (WS03). */
#include <stdint.h>
#include <stddef.h>

uint8_t g711_linear_to_ulaw(int16_t pcm);
uint8_t g711_linear_to_alaw(int16_t pcm);
int16_t g711_ulaw_to_linear(uint8_t u);
int16_t g711_alaw_to_linear(uint8_t a);

/* Encode n samples. codec: 0 = mu-law, 1 = A-law. */
void g711_encode(int codec, const int16_t *in, uint8_t *out, size_t n);
