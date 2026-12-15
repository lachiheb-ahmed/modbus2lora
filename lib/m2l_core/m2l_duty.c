#include "m2l_duty.h"

void m2l_duty_init(m2l_duty_t *d, uint32_t window_ms, uint32_t pct_x100, uint32_t now_ms)
{
    if (window_ms == 0) window_ms = 1;
    if (pct_x100 > 10000u) pct_x100 = 10000u;
    d->pct_x100 = pct_x100;
    d->cap = (uint64_t)window_ms * pct_x100;
    d->credit = d->cap;
    d->last_ms = now_ms;
}

static void refill(m2l_duty_t *d, uint32_t now_ms)
{
    uint32_t elapsed = now_ms - d->last_ms; /* wrap-safe */
    d->last_ms = now_ms;
    d->credit += (uint64_t)elapsed * d->pct_x100;
    if (d->credit > d->cap) d->credit = d->cap;
}

int m2l_duty_try(m2l_duty_t *d, uint32_t now_ms, uint32_t airtime_ms)
{
    refill(d, now_ms);
    uint64_t need = (uint64_t)airtime_ms * 10000u;
    if (d->credit < need) return 0;
    d->credit -= need;
    return 1;
}

uint32_t m2l_duty_wait_ms(m2l_duty_t *d, uint32_t now_ms, uint32_t airtime_ms)
{
    refill(d, now_ms);
    uint64_t need = (uint64_t)airtime_ms * 10000u;
    if (d->credit >= need) return 0;
    if (d->pct_x100 == 0 || need > d->cap) return 0xFFFFFFFFu;
    uint64_t missing = need - d->credit;
    return (uint32_t)((missing + d->pct_x100 - 1) / d->pct_x100);
}

uint32_t m2l_airtime_ms(size_t frame_len, uint32_t air_rate_bps)
{
    if (air_rate_bps == 0 || frame_len > 1000000u) return 0xFFFFFFFFu;
    uint64_t bits = ((uint64_t)frame_len + M2L_AIR_OVERHEAD_BYTES) * 8u;
    uint64_t ms = (bits * 1000u + air_rate_bps - 1) / air_rate_bps;
    return ms > 0xFFFFFFFEu ? 0xFFFFFFFFu : (uint32_t)ms;
}
