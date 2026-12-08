/* Host test: the ISP input window ak_rtsp programs (VI 0x101 + channel crops).
 * ak_isp on the AV130 drops every frame when that window is wider than 2304
 * (one SC4336 unit, 2026-12-05), so a full SC4336 readout must be centre-cropped
 * to the encoder size and the 2304x1296 crop mode must stay unchanged. */
#include <stdio.h>
#include "vi.h"

static int fails;

static void check(int in_w, int in_h, int out_w, int out_h,
                  unsigned l, unsigned t, unsigned w, unsigned h)
{
    struct vi_isp_window r = vi_isp_window_for(in_w, in_h, out_w, out_h);
    int ok = r.left == l && r.top == t && r.width == w && r.height == h;
    printf("%s %dx%d -> %ux%u: %u,%u %ux%u\n", ok ? "ok  " : "FAIL", in_w, in_h,
           (unsigned)out_w, (unsigned)out_h, (unsigned)r.left, (unsigned)r.top,
           (unsigned)r.width, (unsigned)r.height);
    if (!ok)
        fails++;
}

int main(void)
{
    check(2304, 1296, 2304, 1296, 0, 0, 2304, 1296);     /* sensor crop mode (ov9): unchanged */
    check(2560, 1440, 2304, 1296, 128, 72, 2304, 1296);  /* SC4336 full readout */
    check(2562, 1442, 2304, 1296, 128, 72, 2304, 1296);  /* odd half-offsets round down to even */
    check(2560, 1440, 2560, 1440, 128, 0, 2304, 1440);   /* never wider than the ISP accepts */
    check(1920, 1080, 2304, 1296, 0, 0, 1920, 1080);     /* smaller frame used whole */
    if (ISP_MAX_IN_WIDTH != 2304) {
        printf("FAIL ISP_MAX_IN_WIDTH %d\n", ISP_MAX_IN_WIDTH);
        fails++;
    }
    return fails ? 1 : 0;
}
