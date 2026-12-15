#ifndef M2L_LOGIC_H
#define M2L_LOGIC_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Hardware-independent firmware logic, extracted from the node/gateway mains so that it can be unit-tested
 * and simulated on the host. All time is a free-running uint32 millisecond counter (wrap-safe). No I/O, no heap. */

/* ---------------------------------------------------------------- fixed-deadline scheduler */
typedef struct {
    uint32_t base;       /* nominal deadline, advances by exactly one period per poll */
    uint32_t due;        /* base + jitter of the current cycle */
    uint32_t period_ms;
    uint32_t skipped;    /* total cycles skipped because a deadline was overrun */
} m2l_sched_t;

void     m2l_sched_init(m2l_sched_t *s, uint32_t first_due_ms, uint32_t period_ms);
int      m2l_sched_is_due(const m2l_sched_t *s, uint32_t now_ms);
/* Call after performing the poll. Moves to the next period; if that deadline has already passed, the missed
 * cycles are skipped (not replayed). Jitter (0..jitter_ms) is added to this cycle only and never accumulates.
 * Returns the number of cycles skipped by this call. */
uint32_t m2l_sched_advance(m2l_sched_t *s, uint32_t now_ms, uint32_t jitter_ms);

/* ---------------------------------------------------------------- gateway duplicate filter */
#ifndef M2L_DEDUP_NODES
#define M2L_DEDUP_NODES 16       /* override with -DM2L_DEDUP_NODES=n */
#endif
typedef struct {
    uint16_t node;
    uint16_t last_seq;
    uint32_t last_seen;
    uint8_t  used;
    uint8_t  seen;
} m2l_dedup_entry_t;

typedef struct { m2l_dedup_entry_t e[M2L_DEDUP_NODES]; } m2l_dedup_t;

void m2l_dedup_init(m2l_dedup_t *d);
/* Returns 1 if the frame is a retransmission of the last accepted frame of that node (do not process again),
 * else 0 and the frame is recorded as accepted. Valid because the node runs stop-and-wait ARQ.
 * The table is bounded: when full, the least recently seen node is evicted. */
int  m2l_dedup_check(m2l_dedup_t *d, uint32_t now_ms, uint16_t node, uint16_t seq, uint8_t flags);
/* Forget a node (call when it starts a new session: its sequence numbers restart, old state must not match). */
void m2l_dedup_forget(m2l_dedup_t *d, uint16_t node);

/* ---------------------------------------------------------------- gateway ACK queue */
#define M2L_ACKQ_SIZE 4
typedef struct {
    uint16_t node[M2L_ACKQ_SIZE];
    uint16_t seq[M2L_ACKQ_SIZE];
    uint8_t  count;
    uint32_t dropped;
} m2l_ackq_t;

void m2l_ackq_init(m2l_ackq_t *q);
/* 0 = queued, 1 = identical ACK already waiting (ignored), -1 = queue full (counted in dropped) */
int  m2l_ackq_push(m2l_ackq_t *q, uint16_t node, uint16_t seq);
int  m2l_ackq_peek(const m2l_ackq_t *q, uint16_t *node, uint16_t *seq);
void m2l_ackq_pop(m2l_ackq_t *q);

/* ---------------------------------------------------------------- node stop-and-wait ARQ */
typedef enum {
    M2L_ARQ_IDLE = 0,
    M2L_ARQ_NEED_SEND,
    M2L_ARQ_WAIT_ACK,
    M2L_ARQ_BACKOFF,
    M2L_ARQ_DONE_OK,
    M2L_ARQ_DONE_FAIL
} m2l_arq_state_t;

typedef enum {
    M2L_ARQ_ACT_NONE = 0,   /* nothing to do now: keep listening for the ACK / wait */
    M2L_ARQ_ACT_SEND,       /* put the frame on air (then call m2l_arq_sent) or report m2l_arq_send_failed */
    M2L_ARQ_ACT_DONE_OK,    /* acknowledged */
    M2L_ARQ_ACT_DONE_FAIL   /* retries exhausted */
} m2l_arq_action_t;

typedef struct {
    uint8_t  state;
    uint8_t  attempt;       /* transmit attempts consumed so far */
    uint8_t  max_retries;   /* attempts allowed = max_retries + 1 */
    uint16_t seq;
    uint32_t deadline;
    uint32_t tx_count;      /* frames actually sent (statistics) */
} m2l_arq_t;

void             m2l_arq_start(m2l_arq_t *a, uint16_t seq, uint8_t max_retries);
/* Flags to set on the frame for the current attempt: ACK_REQ, plus RETRY from the second attempt on. */
uint8_t          m2l_arq_flags(const m2l_arq_t *a);
/* rnd: any 32-bit random value, used for the backoff after an ACK timeout. */
m2l_arq_action_t m2l_arq_poll(m2l_arq_t *a, uint32_t now_ms, uint32_t rnd);
/* The frame is fully on air at now_ms. rnd: any 32-bit random value (ACK timeout jitter). */
void             m2l_arq_sent(m2l_arq_t *a, uint32_t now_ms, uint32_t air_ms, uint32_t rnd);
/* The attempt could not be transmitted (radio busy, ...): it is consumed and a backoff starts. */
void             m2l_arq_send_failed(m2l_arq_t *a, uint32_t now_ms, uint32_t rnd);
/* An ACK for `seq` was received. Ignored unless it matches the frame in flight. */
void             m2l_arq_on_ack(m2l_arq_t *a, uint16_t seq);

M2L_END_C
#endif
