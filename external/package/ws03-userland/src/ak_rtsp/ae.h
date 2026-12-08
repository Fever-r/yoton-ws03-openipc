#pragma once
#include <stdint.h>

int  ae_init_isp_params(void);
int  ae_start(void);
void ae_stop(void);

/* hw_exp is the legacy name for current analog gain (256 = 1x). */
int  ae_get_last_stats(int *lum, uint32_t *hw_exp, uint32_t *hw_sgain, uint32_t *hw_isp);
void ae_report_stats(int lum, uint32_t hw_exp, uint32_t hw_sgain, uint32_t hw_isp);

typedef struct {
    int stable_range;
    int hold_range;
    int speed;
    int exp_max;
    int enabled;
    int log_enabled;
} ae_tuning_t;

void ae_get_tuning(ae_tuning_t *out);
int  ae_set_tuning(const ae_tuning_t *in);
void ae_set_log_enabled(int on);
