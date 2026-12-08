#pragma once
#include <sys/socket.h>

int  rtsp_pump_start(void);
void rtsp_pump_stop(void);
void handle_client(int client_fd, struct sockaddr_storage *client_addr, socklen_t addr_len);
void spawn_client_thread(int client_fd, struct sockaddr_storage *client_addr, socklen_t addr_len);

/* Per-channel encoder discontinuities observed by the frame pump
 * (poll_one_venc), added by the ov8 soak audit so GET/LIST/ws03ctl can tell
 * "the encoder made no frame" from "this server dropped one".
 *
 *   silent_drops  a GET_STREAM result the pump could not index at all
 *                 (offset outside the DMA ring, empty frame, or a frame
 *                 larger than the channel slot); released, never sent.
 *   seq_gaps      req.seq_no jumped by more than 1 since the previous frame
 *                 (32-bit wrap handled); a pump/encoder-queue drop.
 *   ts_gaps       the frame's own ms timestamp advanced by more than 60 ms
 *                 since the previous frame: one or more frames are missing
 *                 from the timeline even if seq_no looked continuous.
 *
 * Counters are monotonic since process start. Either output pointer may be
 * NULL. Thread-safe (control thread reads, pump thread writes). */
typedef struct {
    unsigned silent_drops;
    unsigned seq_gaps;
    unsigned ts_gaps;
} rtsp_venc_stats_t;

void rtsp_get_venc_stats(rtsp_venc_stats_t *ch0, rtsp_venc_stats_t *ch1);
