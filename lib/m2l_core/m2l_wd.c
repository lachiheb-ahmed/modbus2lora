#include "m2l_wd.h"

void m2l_wd_init(m2l_wd_t *w)
{
    w->count = 0;
    for (unsigned i = 0; i < M2L_WD_MAX_TASKS; i++) { w->last[i] = 0; w->limit_ms[i] = 0; }
}

int m2l_wd_register(m2l_wd_t *w, uint32_t limit_ms, uint32_t now_ms)
{
    if (w->count >= M2L_WD_MAX_TASKS || limit_ms == 0) return -1;
    int id = w->count++;
    w->limit_ms[id] = limit_ms;
    w->last[id] = now_ms;
    return id;
}

void m2l_wd_mark(m2l_wd_t *w, int id, uint32_t now_ms)
{
    if (id >= 0 && id < M2L_WD_MAX_TASKS) w->last[id] = now_ms;
}

uint32_t m2l_wd_check(const m2l_wd_t *w, uint32_t now_ms)
{
    uint32_t bad = 0;
    for (unsigned i = 0; i < w->count; i++)
        if ((uint32_t)(now_ms - w->last[i]) > w->limit_ms[i]) bad |= 1u << i;
    return bad;
}
