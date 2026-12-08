#pragma once

void venc_reset_stale_channel(void);
int  venc_create_pool(void);
int  venc_create_encoder(void);
int  venc_bind_vi(void);
int  venc_activate(void);

/* Request an IDR on chn (0 = main, 1 = sub) through VENC_IOCTL_SET_ENC_IFRAME
 * (0x400456f3).  Rate-limited to one request per 250 ms per channel, so several
 * viewers joining at once cannot machine-gun the encoder.  Returns 0 when the
 * request was sent or deliberately suppressed, -1 on a real ioctl error. */
int  venc_request_idr(int chn);

/* Sub-stream 640x360 H.264 on /dev/venc-chn1 (non-fatal if unsupported/OOM) */
int  venc_init_sub_channel(void);
