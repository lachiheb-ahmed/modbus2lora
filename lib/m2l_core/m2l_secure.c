#include "m2l_secure.h"
#include <string.h>

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get_le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

void m2l_session_clear(m2l_session_t *s) { memset(s, 0, sizeof *s); }

void m2l_session_derive(m2l_session_t *s, const uint8_t key[16], uint16_t node, const uint8_t nn[8], const uint8_t gn[8])
{
    m2l_aes128_t root;
    uint8_t msg[4 + 2 + 8 + 8], sk[16];
    memcpy(msg, "SKEY", 4);
    put_le16(msg + 4, node);
    memcpy(msg + 6, nn, 8);
    memcpy(msg + 14, gn, 8);
    m2l_aes128_init(&root, key);
    m2l_cmac(&root, msg, sizeof msg, sk);
    m2l_session_clear(s);
    m2l_aes128_init(&s->k, sk);
    s->active = 1;
    memset(sk, 0, sizeof sk);
    memset(&root, 0, sizeof root);
}

/* ---------------------------------------------------------------- sealed frames */
static void make_nonce(uint8_t n[13], uint8_t dir, uint16_t node, uint8_t type, uint32_t ctr)
{
    memset(n, 0, 13);
    n[0] = dir;
    put_le16(n + 1, node);
    n[3] = type;
    put_le32(n + 4, ctr);
}

static void make_aad(uint8_t aad[7], uint8_t type, uint16_t node, uint16_t seq, uint8_t flags, uint8_t len)
{
    aad[0] = (uint8_t)((2 << 4) | (type & 0x0F));
    put_le16(aad + 1, node);
    put_le16(aad + 3, seq);
    aad[5] = flags;
    aad[6] = len;
}

static int sealable(uint8_t type)
{
    return type == M2L_TYPE_DATA || type == M2L_TYPE_ACK || type == M2L_TYPE_HEARTBEAT;
}

int m2l_sec_seal(m2l_session_t *s, uint8_t dir, const m2l_frame_t *plain, m2l_frame_t *out)
{
    if (!s || !plain || !out || dir > 1 || !sealable(plain->type)) return M2L_SEC_ERR_ARG;
    if (!s->active) return M2L_SEC_ERR_STATE;
    if (plain->len > M2L_SEC_MAX_PLAIN) return M2L_SEC_ERR_LEN;
    if (s->tx_ctr == 0xFFFFFFFFu) return M2L_SEC_ERR_EXHAUSTED;

    uint32_t ctr = s->tx_ctr;
    uint8_t nonce[13], aad[7];
    uint8_t total = (uint8_t)(plain->len + M2L_SEC_OVERHEAD);
    make_nonce(nonce, dir, plain->node, plain->type, ctr);
    make_aad(aad, plain->type, plain->node, plain->seq, plain->flags, total);

    out->ver = 2;
    out->type = plain->type;
    out->node = plain->node;
    out->seq = plain->seq;
    out->flags = plain->flags;
    out->len = total;
    put_le32(out->payload, ctr);
    if (m2l_ccm_seal(&s->k, nonce, aad, sizeof aad, plain->payload, plain->len, out->payload + 4) != 0)
        return M2L_SEC_ERR_ARG;
    s->tx_ctr = ctr + 1;
    return M2L_SEC_OK;
}

int m2l_sec_open(m2l_session_t *s, uint8_t dir, const m2l_frame_t *in, m2l_frame_t *plain)
{
    if (!s || !in || !plain || dir > 1) return M2L_SEC_ERR_ARG;
    if (in->ver != 2 || !sealable(in->type)) return M2L_SEC_ERR_VERSION;
    if (!s->active) return M2L_SEC_ERR_STATE;
    if (in->len < M2L_SEC_OVERHEAD) return M2L_SEC_ERR_LEN;

    uint32_t ctr = get_le32(in->payload);
    uint8_t nonce[13], aad[7];
    size_t n = (size_t)in->len - M2L_SEC_OVERHEAD;
    make_nonce(nonce, dir, in->node, in->type, ctr);
    make_aad(aad, in->type, in->node, in->seq, in->flags, in->len);

    m2l_frame_t tmp;
    memset(&tmp, 0, sizeof tmp);
    if (m2l_ccm_open(&s->k, nonce, aad, sizeof aad, in->payload + 4, n + M2L_SEC_TAG_LEN, tmp.payload) != 0)
        return M2L_SEC_ERR_AUTH;
    if (s->rx_any && ctr <= s->rx_max) return M2L_SEC_ERR_REPLAY;   /* authentic but old: never reaches the application */

    tmp.ver = 1;                      /* the plaintext frame is validated with the ordinary v1 rules */
    tmp.type = in->type;
    tmp.node = in->node;
    tmp.seq = in->seq;
    tmp.flags = in->flags;
    tmp.len = (uint8_t)n;
    *plain = tmp;
    s->rx_max = ctr;
    s->rx_any = 1;
    return M2L_SEC_OK;
}

/* ---------------------------------------------------------------- join */
static void join_tag(const uint8_t key[16], const char label[4], uint16_t node, const uint8_t nn[8], const uint8_t *gn, uint8_t tag[8])
{
    m2l_aes128_t k;
    uint8_t msg[4 + 2 + 8 + 8], full[16];
    size_t len = 14;
    memcpy(msg, label, 4);
    put_le16(msg + 4, node);
    memcpy(msg + 6, nn, 8);
    if (gn) { memcpy(msg + 14, gn, 8); len = 22; }
    m2l_aes128_init(&k, key);
    m2l_cmac(&k, msg, len, full);
    memcpy(tag, full, 8);
    memset(&k, 0, sizeof k);
}

static void join_frame(m2l_frame_t *out, uint8_t type, uint16_t node, uint16_t seq, const uint8_t n8[8], const uint8_t tag[8])
{
    memset(out, 0, sizeof *out);
    out->ver = 2;
    out->type = type;
    out->node = node;
    out->seq = seq;
    out->len = M2L_JOIN_LEN;
    memcpy(out->payload, n8, 8);
    memcpy(out->payload + 8, tag, 8);
}

int m2l_join_make_req(const uint8_t key[16], uint16_t node, uint16_t seq, const uint8_t nn[8], m2l_frame_t *out)
{
    uint8_t tag[8];
    if (!key || !nn || !out || node == 0 || node == 0xFFFF) return M2L_SEC_ERR_ARG;
    join_tag(key, "JREQ", node, nn, NULL, tag);
    join_frame(out, M2L_TYPE_JOIN_REQ, node, seq, nn, tag);
    return M2L_SEC_OK;
}

int m2l_join_check_req(const uint8_t key[16], const m2l_frame_t *in, uint8_t nn_out[8])
{
    uint8_t tag[8];
    if (!key || !in || !nn_out) return M2L_SEC_ERR_ARG;
    if (in->ver != 2 || in->type != M2L_TYPE_JOIN_REQ) return M2L_SEC_ERR_VERSION;
    if (in->len != M2L_JOIN_LEN || in->flags) return M2L_SEC_ERR_LEN;
    join_tag(key, "JREQ", in->node, in->payload, NULL, tag);
    if (!m2l_ct_equal(tag, in->payload + 8, 8)) return M2L_SEC_ERR_AUTH;
    memcpy(nn_out, in->payload, 8);
    return M2L_SEC_OK;
}

int m2l_join_make_acc(const uint8_t key[16], uint16_t node, uint16_t seq, const uint8_t nn[8], const uint8_t gn[8], m2l_frame_t *out)
{
    uint8_t tag[8];
    if (!key || !nn || !gn || !out) return M2L_SEC_ERR_ARG;
    join_tag(key, "JACC", node, nn, gn, tag);
    join_frame(out, M2L_TYPE_JOIN_ACC, node, seq, gn, tag);
    return M2L_SEC_OK;
}

int m2l_join_check_acc(const uint8_t key[16], const m2l_frame_t *in, const uint8_t nn[8], uint8_t gn_out[8])
{
    uint8_t tag[8];
    if (!key || !in || !nn || !gn_out) return M2L_SEC_ERR_ARG;
    if (in->ver != 2 || in->type != M2L_TYPE_JOIN_ACC) return M2L_SEC_ERR_VERSION;
    if (in->len != M2L_JOIN_LEN || in->flags) return M2L_SEC_ERR_LEN;
    join_tag(key, "JACC", in->node, nn, in->payload, tag);   /* binds the node's own fresh nonce: old accepts do not verify */
    if (!m2l_ct_equal(tag, in->payload + 8, 8)) return M2L_SEC_ERR_AUTH;
    memcpy(gn_out, in->payload, 8);
    return M2L_SEC_OK;
}

/* ---------------------------------------------------------------- gateway table */
void m2l_gws_init(m2l_gwsess_t *g) { memset(g, 0, sizeof *g); }

static m2l_gw_entry_t *gws_find(m2l_gwsess_t *g, uint16_t node)
{
    for (unsigned i = 0; i < M2L_GW_SESSIONS; i++)
        if (g->e[i].used && g->e[i].node == node) return &g->e[i];
    return NULL;
}

static m2l_gw_entry_t *gws_alloc(m2l_gwsess_t *g, uint16_t node, uint32_t now_ms)
{
    m2l_gw_entry_t *victim = &g->e[0];
    for (unsigned i = 0; i < M2L_GW_SESSIONS; i++) {
        if (!g->e[i].used) { victim = &g->e[i]; break; }
        if ((uint32_t)(now_ms - g->e[i].last_seen) > (uint32_t)(now_ms - victim->last_seen)) victim = &g->e[i];
    }
    if (victim->used) g->evictions++;
    memset(victim, 0, sizeof *victim);
    victim->used = 1;
    victim->node = node;
    victim->last_seen = now_ms;
    return victim;
}

int m2l_gws_join(m2l_gwsess_t *g, const uint8_t key[16], const m2l_frame_t *req, const uint8_t gn[8],
                 uint32_t now_ms, m2l_frame_t *acc_out)
{
    uint8_t nn[8];
    int rc = m2l_join_check_req(key, req, nn);
    if (rc != M2L_SEC_OK) { if (rc == M2L_SEC_ERR_AUTH) g->auth_failures++; return rc; }
    m2l_gw_entry_t *e = gws_find(g, req->node);
    if (!e) e = gws_alloc(g, req->node, now_ms);
    m2l_session_derive(&e->pending, key, req->node, nn, gn);
    e->has_pending = 1;
    e->last_seen = now_ms;
    g->joins++;
    return m2l_join_make_acc(key, req->node, req->seq, nn, gn, acc_out);
}

int m2l_gws_open(m2l_gwsess_t *g, uint32_t now_ms, const m2l_frame_t *in, m2l_frame_t *plain)
{
    m2l_gw_entry_t *e = gws_find(g, in->node);
    if (!e) return M2L_SEC_ERR_STATE;
    if (e->active.active && (uint32_t)(now_ms - e->last_seen) > M2L_SESSION_IDLE_MS) { /* idle too long: expire */
        m2l_session_clear(&e->active);
        g->expired++;
    }
    int rc = e->active.active ? m2l_sec_open(&e->active, M2L_DIR_UP, in, plain) : M2L_SEC_ERR_STATE;
    if (rc == M2L_SEC_OK) { e->last_seen = now_ms; return rc; }
    if (rc == M2L_SEC_ERR_REPLAY) { g->replays++; return rc; }
    if (e->has_pending) {                       /* the node may have moved to the session it just negotiated */
        int rp = m2l_sec_open(&e->pending, M2L_DIR_UP, in, plain);
        if (rp == M2L_SEC_OK) {
            e->active = e->pending;             /* promote: the old session (and everything captured from it) is gone */
            m2l_session_clear(&e->pending);
            e->has_pending = 0;
            e->last_seen = now_ms;
            g->promoted++;
            return M2L_SEC_OK;
        }
        if (rp == M2L_SEC_ERR_REPLAY) { g->replays++; return rp; }
    }
    if (rc == M2L_SEC_ERR_AUTH || rc == M2L_SEC_ERR_STATE) g->auth_failures++;
    return rc;
}

int m2l_gws_seal_ack(m2l_gwsess_t *g, uint16_t node, uint16_t seq, m2l_frame_t *out)
{
    m2l_gw_entry_t *e = gws_find(g, node);
    if (!e || !e->active.active) return M2L_SEC_ERR_STATE;
    m2l_frame_t ack;
    memset(&ack, 0, sizeof ack);
    ack.type = M2L_TYPE_ACK;
    ack.node = node;
    ack.seq = seq;
    return m2l_sec_seal(&e->active, M2L_DIR_DOWN, &ack, out);
}
