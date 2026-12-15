#include "m2l_logic.h"
#include "m2l_frame.h"

/* ---------------------------------------------------------------- scheduler */
void m2l_sched_init(m2l_sched_t *s, uint32_t first_due_ms, uint32_t period_ms)
{
    s->base = s->due = first_due_ms;
    s->period_ms = period_ms ? period_ms : 1;
    s->skipped = 0;
}

int m2l_sched_is_due(const m2l_sched_t *s, uint32_t now_ms)
{
    return (int32_t)(now_ms - s->due) >= 0;
}

uint32_t m2l_sched_advance(m2l_sched_t *s, uint32_t now_ms, uint32_t jitter_ms)
{
    uint32_t skipped = 0;
    s->base += s->period_ms;
    if ((int32_t)(now_ms - s->base) >= 0) { /* the poll overran at least one whole period */
        skipped = (now_ms - s->base) / s->period_ms + 1;
        s->base += skipped * s->period_ms;
        s->skipped += skipped;
    }
    s->due = s->base + jitter_ms;
    return skipped;
}

/* ---------------------------------------------------------------- dedup */
void m2l_dedup_init(m2l_dedup_t *d)
{
    for (unsigned i = 0; i < M2L_DEDUP_NODES; i++) d->e[i].used = 0;
}

int m2l_dedup_check(m2l_dedup_t *d, uint32_t now_ms, uint16_t node, uint16_t seq, uint8_t flags)
{
    m2l_dedup_entry_t *victim = &d->e[0];
    m2l_dedup_entry_t *hit = 0;
    for (unsigned i = 0; i < M2L_DEDUP_NODES; i++) {
        m2l_dedup_entry_t *e = &d->e[i];
        if (e->used && e->node == node) { hit = e; break; }
        if (!e->used) { if (victim->used) victim = e; continue; }
        if (victim->used && (uint32_t)(now_ms - e->last_seen) > (uint32_t)(now_ms - victim->last_seen)) victim = e;
    }
    if (!hit) { /* unknown node: take a free slot or evict the least recently seen one */
        hit = victim;
        hit->used = 1;
        hit->node = node;
        hit->seen = 0;
    }
    hit->last_seen = now_ms;
    if (hit->seen && hit->last_seq == seq && (flags & M2L_FLAG_RETRY)) return 1;
    hit->last_seq = seq;
    hit->seen = 1;
    return 0;
}

void m2l_dedup_forget(m2l_dedup_t *d, uint16_t node)
{
    for (unsigned i = 0; i < M2L_DEDUP_NODES; i++)
        if (d->e[i].used && d->e[i].node == node) d->e[i].used = 0;
}

/* ---------------------------------------------------------------- ACK queue */
void m2l_ackq_init(m2l_ackq_t *q) { q->count = 0; q->dropped = 0; }

int m2l_ackq_push(m2l_ackq_t *q, uint16_t node, uint16_t seq)
{
    for (uint8_t i = 0; i < q->count; i++)
        if (q->node[i] == node && q->seq[i] == seq) return 1;
    if (q->count == M2L_ACKQ_SIZE) { q->dropped++; return -1; }
    q->node[q->count] = node;
    q->seq[q->count] = seq;
    q->count++;
    return 0;
}

int m2l_ackq_peek(const m2l_ackq_t *q, uint16_t *node, uint16_t *seq)
{
    if (!q->count) return 0;
    *node = q->node[0];
    *seq = q->seq[0];
    return 1;
}

void m2l_ackq_pop(m2l_ackq_t *q)
{
    if (!q->count) return;
    for (uint8_t i = 1; i < q->count; i++) { q->node[i - 1] = q->node[i]; q->seq[i - 1] = q->seq[i]; }
    q->count--;
}

/* ---------------------------------------------------------------- ARQ */
void m2l_arq_start(m2l_arq_t *a, uint16_t seq, uint8_t max_retries)
{
    a->state = M2L_ARQ_NEED_SEND;
    a->attempt = 0;
    a->max_retries = max_retries;
    a->seq = seq;
    a->deadline = 0;
    a->tx_count = 0;
}

uint8_t m2l_arq_flags(const m2l_arq_t *a)
{
    return (uint8_t)(M2L_FLAG_ACK_REQ | (a->attempt ? M2L_FLAG_RETRY : 0));
}

static void arq_next_attempt(m2l_arq_t *a, uint32_t now_ms, uint32_t rnd)
{
    a->attempt++;
    if (a->attempt > a->max_retries) { a->state = M2L_ARQ_DONE_FAIL; return; }
    /* randomised linear backoff: (500..1999 ms) x attempts consumed so far */
    a->deadline = now_ms + (500u + rnd % 1500u) * a->attempt;
    a->state = M2L_ARQ_BACKOFF;
}

m2l_arq_action_t m2l_arq_poll(m2l_arq_t *a, uint32_t now_ms, uint32_t rnd)
{
    switch (a->state) {
    case M2L_ARQ_NEED_SEND:
        return M2L_ARQ_ACT_SEND;
    case M2L_ARQ_BACKOFF:
        if ((int32_t)(now_ms - a->deadline) >= 0) { a->state = M2L_ARQ_NEED_SEND; return M2L_ARQ_ACT_SEND; }
        return M2L_ARQ_ACT_NONE;
    case M2L_ARQ_WAIT_ACK:
        if ((int32_t)(now_ms - a->deadline) >= 0) {
            arq_next_attempt(a, now_ms, rnd); /* ACK timeout */
            if (a->state == M2L_ARQ_DONE_FAIL) return M2L_ARQ_ACT_DONE_FAIL;
        }
        return M2L_ARQ_ACT_NONE;
    case M2L_ARQ_DONE_OK:
        return M2L_ARQ_ACT_DONE_OK;
    case M2L_ARQ_DONE_FAIL:
        return M2L_ARQ_ACT_DONE_FAIL;
    default:
        return M2L_ARQ_ACT_NONE;
    }
}

void m2l_arq_sent(m2l_arq_t *a, uint32_t now_ms, uint32_t air_ms, uint32_t rnd)
{
    a->tx_count++;
    /* The ACK is a short frame sent after the gateway received ours: allow 2 x airtime + 1.5 s + 0..499 ms */
    a->deadline = now_ms + 2u * air_ms + 1500u + rnd % 500u;
    a->state = M2L_ARQ_WAIT_ACK;
}

void m2l_arq_send_failed(m2l_arq_t *a, uint32_t now_ms, uint32_t rnd)
{
    arq_next_attempt(a, now_ms, rnd);
}

void m2l_arq_on_ack(m2l_arq_t *a, uint16_t seq)
{
    if (seq == a->seq && (a->state == M2L_ARQ_WAIT_ACK || a->state == M2L_ARQ_BACKOFF || a->state == M2L_ARQ_NEED_SEND))
        a->state = M2L_ARQ_DONE_OK; /* a late ACK of an earlier attempt still completes the frame */
}
