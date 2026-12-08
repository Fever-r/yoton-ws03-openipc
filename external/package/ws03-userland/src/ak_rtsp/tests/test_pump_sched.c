/* Host test for pump_sched.h: the nice clamp must keep the pump strictly more
 * favourable than a default thread but never beyond the floor, and a refused
 * setpriority must be reported, not fatal.  Build/run: run_rtsp_tests.sh */
#include <stdio.h>
#include "pump_sched.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    CHECK(pump_clamp_nice(-8)   == -8);
    CHECK(pump_clamp_nice(-10)  == -10);
    CHECK(pump_clamp_nice(-19)  == PUMP_NICE_FLOOR);
    CHECK(pump_clamp_nice(-1)   == -1);
    CHECK(pump_clamp_nice(0)    == PUMP_NICE_CEIL);   /* no-op becomes -1 */
    CHECK(pump_clamp_nice(15)   == PUMP_NICE_CEIL);   /* never a penalty  */
    CHECK(PUMP_NICE_WANT >= PUMP_NICE_FLOOR && PUMP_NICE_WANT <= PUMP_NICE_CEIL);
    CHECK(PUMP_DRAIN_MAX >= 2 && PUMP_DRAIN_MAX <= 8);   /* bounded catch-up */

    /* Unprivileged runs get EACCES/EPERM; privileged or emulated ones succeed.
     * Either way *applied is the clamped value and nothing crashes. */
    int used = 0;
    int rc = pump_set_nice(-50, &used);
    CHECK(used == PUMP_NICE_FLOOR);
    CHECK(rc == 0 || rc == -1);
    CHECK(pump_set_nice(-8, NULL) == 0 || pump_set_nice(-8, NULL) == -1);

    if (fails) return 1;
    puts("test_pump_sched: all checks passed");
    return 0;
}
