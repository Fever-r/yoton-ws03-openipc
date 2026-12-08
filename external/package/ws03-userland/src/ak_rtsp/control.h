#pragma once

/* TCP tuning/debug control server (127.0.0.1:8091, loopback only; not reachable from the LAN).
 *
 * Text protocol (newline-delimited), one client at a time:
 *   LIST                  -> one "name=value" line per known param, then "."
 *   GET <param>           -> "<param>=<value>" or "ERR ..."
 *   SET <param> <value>   -> "OK <param>=<value>" or "ERR ..."
 * Async log lines (tee'd from stdout) are pushed on the same connection
 * prefixed "LOG " whenever they occur, interleaved with command responses —
 * a client tells them apart by the "LOG " prefix, not by strict
 * request/response framing.
 *
 * See docs/serial_console_and_camera_tuning.md for the full parameter list.
 * The PC-side WinUI3 tuning tab only reaches it through the camera console
 * (ws03ctl / ws03-ctrl on the camera), never directly over the network.
 *
 * Call control_start() as the very first thing in main() (before any other
 * printf-producing init) so the stdout tee captures the full boot log, not
 * just ae/night's own logging. control_stop() on shutdown. */

int  control_start(void);
void control_stop(void);
/* Put wb.mode back to "auto" after the ISP calibration was reloaded (night.c
 * enter_night/enter_day), so the reported state matches the gains in the ISP. */
void control_reset_wb_auto(void);
/* night.c applies night.color_to_gray through the ISP saturation delta
 * (-50 = fully desaturated).  control.c keeps the user's own value separate,
 * so entering/leaving gray no longer erases it; LIST/GET report the value the
 * ISP actually holds. */
void control_apply_gray(int gray);
/* The user's saturation (what SET isp.saturation last asked for), regardless
 * of an active grayscale override. */
int  control_get_user_saturation(void);
/* Re-apply the stored picture controls (saturation/contrast/brightness/
 * sharpness) after a day/night ISP calibration reload restored the profile's
 * own values. Zero means "profile value", i.e. nothing to re-send. Called
 * from night.c enter_night()/enter_day() right after
 * isp_reset_picture_baselines(), before apply_gray(). */
void control_reapply_picture(void);
