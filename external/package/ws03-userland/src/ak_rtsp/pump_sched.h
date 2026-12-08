#pragma once
/* Scheduling policy for the VENC pump thread (rtsp.c venc_pump_loop).
 *
 * 12 h soak on two cameras: /sub (ch1) lost 11 and 14 single frames (venc
 * ch1_ts_gaps: seq_no continuous, timestamp +67 ms), /main lost none, and every
 * gap fell inside an SSH login (dropbear key exchange plus ~30 short processes).
 * One pump thread drains both encoders on a single ARM926 core with HZ=100, so
 * delayed pickup on SCHED_OTHER could leave buffers occupied long enough
 * to cost an encoder frame. The encoder-side cause isn't proven.
 *
 * The pump gets a better nice value, not a real-time class.  SCHED_FIFO/RR
 * would be unbounded on one core: a pump that spins would starve the USB Wi-Fi
 * driver's SCHED_OTHER kthreads and workqueues, which costs far more than one
 * lost sub frame. A nice value shifts CPU share without switching to a
 * scheduler class that can exclude ordinary threads. */

#include <errno.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PUMP_NICE_WANT   (-8)   /* applied by default                 */
#define PUMP_NICE_FLOOR  (-10)  /* never more favourable than this    */
#define PUMP_NICE_CEIL   (-1)   /* never a no-op or a penalty         */

/* Frames taken from one channel per wakeup, so a pump that was late catches up
 * at once instead of one frame per 4 ms idle sleep. */
#define PUMP_DRAIN_MAX   4

static inline int pump_clamp_nice(int want)
{
    if (want < PUMP_NICE_FLOOR) return PUMP_NICE_FLOOR;
    if (want > PUMP_NICE_CEIL)  return PUMP_NICE_CEIL;
    return want;
}

/* Set the CALLING thread's nice value (setpriority on the tid affects only
 * that thread on Linux).  Best effort: returns 0 on success, -1 with errno set
 * otherwise, and stores the clamped value tried in *applied. */
static inline int pump_set_nice(int want, int *applied)
{
    int n = pump_clamp_nice(want);
    if (applied) *applied = n;
    return setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), n);
}
