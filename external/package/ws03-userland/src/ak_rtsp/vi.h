#pragma once

#include <stdint.h>

/* Widest input window (VI 0x101 global crop) ak_isp on the AV130 streams.
 * Measured on one WS03 (SC4336 full readout, 2026-12-05): 2304-wide windows
 * (2304x1296 and 2304x1440) deliver every frame; 2320, 2400, 2496 and 2560
 * make the ISP drop every frame on all channels before any channel or the
 * encoder bridge sees it, whatever the channel crop, scale, done mode or
 * 3D-NR size. A wider sensor readout is therefore centre-cropped by the ISP
 * to the main encoder size, never downscaled. */
#define ISP_MAX_IN_WIDTH 2304

struct vi_isp_window {
    uint32_t left, top, width, height;
};

/* The window ak_isp gets from an in_w x in_h sensor frame: out_w x out_h
 * (the main encoder size), centred, even offsets so the Bayer order does not
 * change. A frame no larger than out_w x out_h is used whole from 0,0. */
static inline struct vi_isp_window vi_isp_window_for(int in_w, int in_h,
                                                     int out_w, int out_h)
{
    struct vi_isp_window w = { 0, 0, (uint32_t)in_w, (uint32_t)in_h };

    if (out_w > ISP_MAX_IN_WIDTH)
        out_w = ISP_MAX_IN_WIDTH;
    if (in_w > out_w) {
        w.left  = (uint32_t)((in_w - out_w) / 2) & ~1u;
        w.width = (uint32_t)out_w;
    }
    if (in_h > out_h) {
        w.top    = (uint32_t)((in_h - out_h) / 2) & ~1u;
        w.height = (uint32_t)out_h;
    }
    return w;
}

/* The ISP window for the loaded sensor (g_sensor_in_w x g_sensor_in_h). */
struct vi_isp_window vi_isp_window(void);

int vi_set_channel_attr(void);
int vi_start_capture(void);
int vi_grab_sub_frame(const char *path);
/* --grab-then-exit: wait up to timeout_ms for a driver sequence to advance
 * (VI DQBUF or venc GET_STREAM). Does not look at pixel values. */
int vi_grab_sub_frame_wait(const char *path, int timeout_ms);
int vi_capture_sub_jpeg(const char *path, int quality, int grayscale, size_t *out_bytes);
