#ifndef M2L_DUTY_H
#define M2L_DUTY_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Duty-cycle limiter (token bucket), e.g. 1 % per hour for EU868 sub-band g1.
 * pct_x100 is in hundredths of a percent (1 % = 100). Time is a free-running uint32 ms counter. */
typedef struct {
    uint64_t credit; /* ms * 10000 */
    uint64_t cap;
    uint32_t pct_x100;
    uint32_t last_ms;
} m2l_duty_t;

#define M2L_AIR_OVERHEAD_BYTES 12 /* preamble + radio header, conservative */

/* window_ms is clamped to >= 1 and pct_x100 to 0..10000 (0 % = never allowed to transmit). The bucket starts full.
 * Refill: credit grows by pct_x100 per elapsed millisecond (units: ms x 10000), capped at window_ms x pct_x100. */
void     m2l_duty_init(m2l_duty_t *d, uint32_t window_ms, uint32_t pct_x100, uint32_t now_ms);
/* Consumes `airtime_ms` of budget and returns 1 if available, else returns 0 and consumes nothing. */
int      m2l_duty_try(m2l_duty_t *d, uint32_t now_ms, uint32_t airtime_ms);
/* Milliseconds to wait until `airtime_ms` becomes available (0 if available now). */
uint32_t m2l_duty_wait_ms(m2l_duty_t *d, uint32_t now_ms, uint32_t airtime_ms);
/* Conservative on-air time ESTIMATE (not a measurement) for a frame sent through a UART LoRa module.
 * Returns 0xFFFFFFFF (= can never be sent) if air_rate_bps is 0 or the result would overflow. */
uint32_t m2l_airtime_ms(size_t frame_len, uint32_t air_rate_bps);

M2L_END_C
#endif
