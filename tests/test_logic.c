/* Host tests for lib/m2l_core/m2l_logic.c plus a lossy-channel system simulation of node ARQ + gateway dedup/ACK. */
#include "m2l_core.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t rs = 0xC0FFEE11u;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void test_sched(void)
{
    m2l_sched_t s;
    m2l_sched_init(&s, 1000, 10000);
    CHECK(!m2l_sched_is_due(&s, 999) && m2l_sched_is_due(&s, 1000));
    /* poll takes 3 s: cadence must not drift (completion-based scheduling would give 11000+3000) */
    CHECK(m2l_sched_advance(&s, 4000, 0) == 0);
    CHECK(s.due == 11000 && s.base == 11000);
    CHECK(m2l_sched_advance(&s, 14000, 0) == 0 && s.due == 21000);
    /* jitter applies to one cycle only and never accumulates */
    m2l_sched_advance(&s, 21500, 700);
    CHECK(s.base == 31000 && s.due == 31700);
    m2l_sched_advance(&s, 31800, 300);
    CHECK(s.base == 41000 && s.due == 41300);
    /* overrun of 2.5 periods: missed cycles are skipped, not replayed */
    CHECK(m2l_sched_advance(&s, 41000 + 25000, 0) == 2);
    CHECK(s.base == 41000 + 30000 && s.skipped == 2 && !m2l_sched_is_due(&s, 66000));
    /* 32-bit wrap */
    m2l_sched_init(&s, 0xFFFFFF00u, 1000);
    CHECK(m2l_sched_is_due(&s, 0xFFFFFF00u) && !m2l_sched_is_due(&s, 0xFFFFFE00u));
    m2l_sched_advance(&s, 0xFFFFFF10u, 0);
    CHECK(s.base == 0xFFFFFF00u + 1000u && !m2l_sched_is_due(&s, 0x00000100u) && m2l_sched_is_due(&s, 0x000003E8u));
}

static void test_dedup(void)
{
    m2l_dedup_t d; m2l_dedup_init(&d);
    CHECK(m2l_dedup_check(&d, 0, 7, 100, M2L_FLAG_ACK_REQ) == 0);
    CHECK(m2l_dedup_check(&d, 1, 7, 100, M2L_FLAG_ACK_REQ | M2L_FLAG_RETRY) == 1);       /* retransmission */
    CHECK(m2l_dedup_check(&d, 2, 7, 100, M2L_FLAG_ACK_REQ | M2L_FLAG_RETRY) == 1);       /* several retries */
    CHECK(m2l_dedup_check(&d, 3, 7, 100, M2L_FLAG_ACK_REQ) == 0);                        /* same seq, no RETRY: new frame (e.g. node reboot) */
    CHECK(m2l_dedup_check(&d, 4, 7, 101, M2L_FLAG_RETRY) == 0);                          /* RETRY of a frame never seen */
    CHECK(m2l_dedup_check(&d, 5, 8, 100, M2L_FLAG_RETRY) == 0);                          /* other node: independent */
    CHECK(m2l_dedup_check(&d, 6, 8, 100, M2L_FLAG_RETRY) == 1);
    CHECK(m2l_dedup_check(&d, 7, 7, 65535, 0) == 0 && m2l_dedup_check(&d, 8, 7, 65535, M2L_FLAG_RETRY) == 1); /* seq wrap edge */
    CHECK(m2l_dedup_check(&d, 9, 7, 0, 0) == 0 && m2l_dedup_check(&d, 10, 7, 0, M2L_FLAG_RETRY) == 1);

    /* a node that starts a new session is forgotten: its restarted sequence numbers can never match old state */
    m2l_dedup_init(&d);
    m2l_dedup_check(&d, 0, 5, 3, 0);
    m2l_dedup_forget(&d, 5);
    CHECK(m2l_dedup_check(&d, 1, 5, 3, M2L_FLAG_RETRY) == 0);

    /* more nodes than slots: every new node is tracked, the least recently seen is evicted */
    m2l_dedup_init(&d);
    uint32_t t = 0;
    for (uint16_t n = 1; n <= M2L_DEDUP_NODES; n++) CHECK(m2l_dedup_check(&d, t++, n, 1, 0) == 0);
    CHECK(m2l_dedup_check(&d, t++, 1, 1, M2L_FLAG_RETRY) == 1);              /* refresh node 1: node 2 is now the oldest */
    CHECK(m2l_dedup_check(&d, t++, 100, 5, 0) == 0);                          /* 17th node evicts node 2 */
    CHECK(m2l_dedup_check(&d, t++, 100, 5, M2L_FLAG_RETRY) == 1);             /* new node is tracked */
    CHECK(m2l_dedup_check(&d, t++, 1, 1, M2L_FLAG_RETRY) == 1);               /* node 1 survived */
    CHECK(m2l_dedup_check(&d, t++, 2, 1, M2L_FLAG_RETRY) == 0);               /* node 2 was evicted: processed again */
    /* eviction ordering across the 32-bit wrap */
    m2l_dedup_init(&d);
    for (uint16_t n = 1; n <= M2L_DEDUP_NODES; n++) m2l_dedup_check(&d, 0xFFFFFFF0u + n, n, 1, 0);
    m2l_dedup_check(&d, 0x00000010u, 99, 1, 0);                                 /* evicts node 1 (oldest across the wrap) */
    CHECK(m2l_dedup_check(&d, 0x00000011u, 1, 1, M2L_FLAG_RETRY) == 0);
    CHECK(m2l_dedup_check(&d, 0x00000012u, 3, 1, M2L_FLAG_RETRY) == 1);
}

static void test_ackq(void)
{
    m2l_ackq_t q; m2l_ackq_init(&q);
    uint16_t n, s;
    CHECK(!m2l_ackq_peek(&q, &n, &s));
    CHECK(m2l_ackq_push(&q, 1, 10) == 0 && m2l_ackq_push(&q, 1, 10) == 1);       /* duplicate ignored */
    CHECK(m2l_ackq_push(&q, 2, 20) == 0 && m2l_ackq_push(&q, 3, 30) == 0 && m2l_ackq_push(&q, 4, 40) == 0);
    CHECK(m2l_ackq_push(&q, 5, 50) == -1 && q.dropped == 1);                      /* full */
    CHECK(m2l_ackq_peek(&q, &n, &s) && n == 1 && s == 10);
    m2l_ackq_pop(&q);
    CHECK(m2l_ackq_peek(&q, &n, &s) && n == 2 && s == 20 && q.count == 3);       /* FIFO */
    CHECK(m2l_ackq_push(&q, 5, 50) == 0 && q.count == 4);
    m2l_ackq_pop(&q); m2l_ackq_pop(&q); m2l_ackq_pop(&q); m2l_ackq_pop(&q); m2l_ackq_pop(&q);
    CHECK(q.count == 0);
}

static void test_arq(void)
{
    m2l_arq_t a;
    /* happy path */
    m2l_arq_start(&a, 5, 3);
    CHECK(m2l_arq_flags(&a) == M2L_FLAG_ACK_REQ);
    CHECK(m2l_arq_poll(&a, 0, 0) == M2L_ARQ_ACT_SEND);
    m2l_arq_sent(&a, 100, 200, 0);                                                /* deadline = 100 + 400 + 1500 */
    CHECK(a.deadline == 2000 && m2l_arq_poll(&a, 1999, 0) == M2L_ARQ_ACT_NONE);
    m2l_arq_on_ack(&a, 4);                                                        /* wrong seq ignored */
    CHECK(m2l_arq_poll(&a, 1999, 0) == M2L_ARQ_ACT_NONE);
    m2l_arq_on_ack(&a, 5);
    CHECK(m2l_arq_poll(&a, 1999, 0) == M2L_ARQ_ACT_DONE_OK && a.tx_count == 1);

    /* ACK never arrives: 1 + 3 attempts, RETRY flag from the 2nd, linear backoff, then failure */
    m2l_arq_start(&a, 6, 3);
    uint32_t now = 0; int sends = 0; m2l_arq_action_t act;
    for (int guard = 0; guard < 100000; guard++, now++) {
        act = m2l_arq_poll(&a, now, 0);
        if (act == M2L_ARQ_ACT_SEND) {
            sends++;
            CHECK(((m2l_arq_flags(&a) & M2L_FLAG_RETRY) != 0) == (sends > 1));
            m2l_arq_sent(&a, now, 100, 0);
        } else if (act == M2L_ARQ_ACT_DONE_FAIL) break;
    }
    CHECK(sends == 4 && act == M2L_ARQ_ACT_DONE_FAIL && a.tx_count == 4);
    CHECK(m2l_arq_poll(&a, now + 1, 0) == M2L_ARQ_ACT_DONE_FAIL);                 /* terminal state is sticky */

    /* radio busy: the attempt is consumed without transmitting, then backoff */
    m2l_arq_start(&a, 7, 1);
    CHECK(m2l_arq_poll(&a, 0, 0) == M2L_ARQ_ACT_SEND);
    m2l_arq_send_failed(&a, 0, 0);                                                 /* backoff 500 ms * 1 */
    CHECK(m2l_arq_poll(&a, 499, 0) == M2L_ARQ_ACT_NONE && m2l_arq_poll(&a, 500, 0) == M2L_ARQ_ACT_SEND);
    m2l_arq_send_failed(&a, 500, 0);                                               /* second and last attempt failed */
    CHECK(m2l_arq_poll(&a, 500, 0) == M2L_ARQ_ACT_DONE_FAIL && a.tx_count == 0);

    /* a late ACK (for an earlier attempt) during backoff still completes the frame */
    m2l_arq_start(&a, 8, 3);
    m2l_arq_poll(&a, 0, 0); m2l_arq_sent(&a, 0, 100, 0);
    CHECK(m2l_arq_poll(&a, 5000, 0) == M2L_ARQ_ACT_NONE && a.state == M2L_ARQ_BACKOFF);
    m2l_arq_on_ack(&a, 8);
    CHECK(m2l_arq_poll(&a, 5001, 0) == M2L_ARQ_ACT_DONE_OK);
}

static void test_watchdog(void)
{
    m2l_wd_t w; m2l_wd_init(&w);
    int a = m2l_wd_register(&w, 10000, 0), b = m2l_wd_register(&w, 5000, 0);
    CHECK(a == 0 && b == 1 && m2l_wd_register(&w, 0, 0) == -1);
    CHECK(m2l_wd_check(&w, 4999) == 0 && m2l_wd_check(&w, 5001) == 2);               /* task b silent for 5.001 s */
    /* regular progress: never unhealthy, however long it runs (no false resets) */
    for (uint32_t t = 0; t < 600000u; t += 500) { m2l_wd_mark(&w, a, t); m2l_wd_mark(&w, b, t); CHECK(m2l_wd_check(&w, t) == 0); }
    /* a long legitimate operation shorter than the task's limit stays healthy */
    m2l_wd_mark(&w, a, 600000u); m2l_wd_mark(&w, b, 600000u);
    CHECK(m2l_wd_check(&w, 600000u + 4900u) == 0);
    /* STOPPING one task must be detected even though the other keeps running (stale marks never authorise a refresh) */
    for (uint32_t t = 600000u; t < 600000u + 30000u; t += 500) m2l_wd_mark(&w, b, t);   /* only b alive */
    CHECK(m2l_wd_check(&w, 630000u) == 1);                                            /* a is reported stalled */
    for (uint32_t t = 630000u; t < 630000u + 30000u; t += 500) m2l_wd_mark(&w, a, t);   /* only a alive */
    CHECK(m2l_wd_check(&w, 660000u) == 2);
    m2l_wd_mark(&w, a, 660000u); m2l_wd_mark(&w, b, 660000u);                         /* recovery */
    CHECK(m2l_wd_check(&w, 660001u) == 0);
    /* wrap-around of the 32-bit clock */
    m2l_wd_init(&w); a = m2l_wd_register(&w, 1000, 0xFFFFFF00u);
    CHECK(m2l_wd_check(&w, 0x00000100u) == 0 && m2l_wd_check(&w, 0x00000400u) == 1);
    m2l_wd_mark(&w, 99, 0); m2l_wd_mark(&w, -1, 0);                                    /* bad ids are ignored */
    for (int i = 0; i < 20; i++) m2l_wd_register(&w, 1, 0);
    CHECK(w.count == M2L_WD_MAX_TASKS);
}

/* ------------------------------------------------------------------------------------------------
 * System simulation: one node (stop-and-wait ARQ) sending N frames over a lossy channel to a gateway
 * (validate-free here: dedup + ACK). Each direction loses packets independently.
 * Properties: no frame is ever processed twice; delivery ratio matches theory; node success => delivered.
 * ---------------------------------------------------------------------------------------------- */
#define SIM_FRAMES 4000
#define AIR_DATA 204u
#define AIR_ACK  74u

typedef struct { int processed, duplicates_processed, node_ok, node_fail, delivered_but_failed, tx, ack_tx; } sim_result_t;

static sim_result_t simulate(unsigned loss_data_pm, unsigned loss_ack_pm, int reboot_gateway_every)
{
    static uint8_t seen[SIM_FRAMES];
    memset(seen, 0, sizeof seen);
    sim_result_t r; memset(&r, 0, sizeof r);
    m2l_dedup_t dd; m2l_dedup_init(&dd);
    m2l_arq_t arq;
    uint32_t now = 1000;
    int ack_pending = 0; uint32_t ack_time = 0; uint16_t ack_seq = 0;

    for (int i = 0; i < SIM_FRAMES; i++) {
        if (reboot_gateway_every && i && i % reboot_gateway_every == 0) m2l_dedup_init(&dd); /* gateway power cycle */
        uint16_t seq = (uint16_t)i;
        m2l_arq_start(&arq, seq, 3);
        ack_pending = 0;
        for (;;) {
            m2l_arq_action_t act = m2l_arq_poll(&arq, now, rnd());
            if (act == M2L_ARQ_ACT_SEND) {
                uint8_t flags = m2l_arq_flags(&arq);
                r.tx++;
                now += AIR_DATA;                                             /* transmission time */
                m2l_arq_sent(&arq, now, AIR_DATA, rnd());
                if (rnd() % 1000 >= loss_data_pm) {                          /* data reached the gateway */
                    if (!m2l_dedup_check(&dd, now, 1, seq, flags)) {         /* new frame: process it */
                        if (seen[i]) r.duplicates_processed++;
                        seen[i] = 1;
                        r.processed++;
                    }
                    r.ack_tx++;                                              /* the gateway ACKs everything it accepts */
                    if (rnd() % 1000 >= loss_ack_pm) { ack_pending = 1; ack_time = now + AIR_ACK; ack_seq = seq; }
                }
            } else if (act == M2L_ARQ_ACT_NONE) {
                if (ack_pending && (int32_t)(now - ack_time) >= 0) { m2l_arq_on_ack(&arq, ack_seq); ack_pending = 0; }
                now++;
            } else {
                if (act == M2L_ARQ_ACT_DONE_OK) { r.node_ok++; CHECK(seen[i]); }
                else { r.node_fail++; if (seen[i]) r.delivered_but_failed++; }
                break;
            }
        }
        now += 10000;                                                        /* idle until the next poll */
    }
    return r;
}

static void test_simulation(void)
{
    sim_result_t r = simulate(0, 0, 0);
    CHECK(r.processed == SIM_FRAMES && r.node_ok == SIM_FRAMES && r.tx == SIM_FRAMES && r.duplicates_processed == 0);

    /* 30 % loss on both directions */
    r = simulate(300, 300, 0);
    printf("  sim 30%%/30%% loss: processed %d/%d (%.2f%%), node-confirmed %d, delivered-but-unconfirmed %d, tx/frame %.2f\n",
           r.processed, SIM_FRAMES, 100.0 * r.processed / SIM_FRAMES, r.node_ok, r.delivered_but_failed, (double)r.tx / SIM_FRAMES);
    CHECK(r.duplicates_processed == 0);                                       /* exactly-once processing */
    CHECK(r.processed >= SIM_FRAMES * 985 / 1000);                            /* theory: 1 - 0.3^4 = 99.19 % */
    CHECK(r.node_ok <= r.processed && r.node_ok + r.node_fail == SIM_FRAMES);
    CHECK(r.node_ok >= SIM_FRAMES * 93 / 100);                                /* theory: ~ 0.7 * 0.7 chain over 4 tries */

    /* heavy ACK loss only: data always arrives, node may give up, gateway must still never double-process */
    r = simulate(0, 700, 0);
    CHECK(r.duplicates_processed == 0 && r.processed == SIM_FRAMES && r.delivered_but_failed > 0);

    /* 100 % loss: nothing delivered, bounded attempts (4 per frame) */
    r = simulate(1000, 0, 0);
    CHECK(r.processed == 0 && r.node_fail == SIM_FRAMES && r.tx == 4 * SIM_FRAMES);

    /* gateway power-cycles mid-run (dedup state lost): at most one reprocessed duplicate per reboot */
    r = simulate(200, 400, 500);
    CHECK(r.duplicates_processed <= SIM_FRAMES / 500);
}

int main(void)
{
    test_sched();
    test_dedup();
    test_ackq();
    test_arq();
    test_watchdog();
    test_simulation();
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
