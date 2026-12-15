#ifndef M2L_WD_H
#define M2L_WD_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Task health monitor for a hardware watchdog supervisor.
 *
 * Every monitored task records the time of its last progress with m2l_wd_mark() (a single aligned 32-bit store: atomic
 * on Cortex-M and Xtensa, no read-modify-write, so concurrent tasks cannot lose each other's marks).
 * The supervisor calls m2l_wd_check() on every period and refreshes the hardware watchdog ONLY if it returns 0.
 * Health is derived from the AGE of each task's last mark, evaluated afresh every time: there is no accumulated state,
 * so a stale mark can never authorise a refresh. Each task has its own limit, sized for its longest legitimate
 * blocking operation. */
#define M2L_WD_MAX_TASKS 8

typedef struct {
    volatile uint32_t last[M2L_WD_MAX_TASKS];
    uint32_t limit_ms[M2L_WD_MAX_TASKS];
    uint8_t  count;
} m2l_wd_t;

void m2l_wd_init(m2l_wd_t *w);
/* Registers a task; returns its id (0..7) or -1 if the table is full or limit_ms is 0. All tasks must be registered
 * before supervision starts. `now_ms` is the registration time (counts as the first mark). */
int  m2l_wd_register(m2l_wd_t *w, uint32_t limit_ms, uint32_t now_ms);
void m2l_wd_mark(m2l_wd_t *w, int id, uint32_t now_ms);
/* Bit i is set when task i has not made progress for longer than its limit. 0 = every task healthy. */
uint32_t m2l_wd_check(const m2l_wd_t *w, uint32_t now_ms);

M2L_END_C
#endif
