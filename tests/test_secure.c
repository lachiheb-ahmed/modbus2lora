/* Host tests for the M2L v2 secure layer: cross-language golden vectors, tamper/replay/impersonation/restart scenarios. */
#include "m2l_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t rs = 0xBADC0DEu;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static void rbytes(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

static void to_hex(const uint8_t *p, size_t n, char *out) { for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]); out[2 * n] = 0; }
static size_t from_hex(const char *s, uint8_t *o) { size_t n = 0; unsigned v; while (s[0] && s[1] && sscanf(s, "%2x", &v) == 1) { o[n++] = (uint8_t)v; s += 2; } return n; }

static char gbuf[8192];
static const char *golden(const char *key)
{
    static char val[2048];
    FILE *f = fopen("tests/golden_secure.txt", "r");
    if (!f) { printf("cannot open tests/golden_secure.txt\n"); exit(2); }
    size_t n = fread(gbuf, 1, sizeof gbuf - 1, f); gbuf[n] = 0; fclose(f);
    for (char *l = strtok(gbuf, "\n"); l; l = strtok(NULL, "\n"))
        if (l[0] != '#' && strncmp(l, key, strlen(key)) == 0 && l[strlen(key)] == ' ') { strncpy(val, l + strlen(key) + 1, sizeof val - 1); return val; }
    printf("golden key %s missing\n", key); exit(2);
}

/* decode a wire frame produced by the Python reference */
static int decode_hex_frame(const char *hex, m2l_frame_t *out)
{
    uint8_t w[M2L_MAX_FRAME]; size_t n = from_hex(hex, w);
    m2l_rx_t rx; m2l_rx_init(&rx);
    int got = 0;
    for (size_t i = 0; i < n; i++) got += m2l_rx_feed(&rx, w[i], out);
    return got;
}
static void encode_hex(const m2l_frame_t *f, char *hex)
{
    uint8_t w[M2L_MAX_FRAME]; size_t n = m2l_frame_encode(f, w, sizeof w); to_hex(w, n, hex);
}

static void test_golden(void)
{
    uint8_t key[16], nn[8], gn[8], sk[16];
    from_hex(golden("root_key"), key); from_hex(golden("nn"), nn); from_hex(golden("gn"), gn); from_hex(golden("session_key"), sk);
    const uint16_t node = 0x0102;
    char hex[1024];

    m2l_session_t s; m2l_session_derive(&s, key, node, nn, gn);
    CHECK(memcmp(s.k.rk, sk, 16) == 0);                                          /* same session key as the Python reference */

    m2l_aes128_t k; m2l_aes128_init(&k, key);
    uint8_t mac[16]; m2l_cmac(&k, (const uint8_t *)"hello", 5, mac); to_hex(mac, 16, hex);
    CHECK(strcmp(hex, golden("cmac_hello")) == 0);

    m2l_frame_t f;
    CHECK(m2l_join_make_req(key, node, 5, nn, &f) == 0); encode_hex(&f, hex); CHECK(strcmp(hex, golden("join_req")) == 0);
    CHECK(m2l_join_make_acc(key, node, 5, nn, gn, &f) == 0); encode_hex(&f, hex); CHECK(strcmp(hex, golden("join_acc")) == 0);

    /* C seals exactly what Python seals (counter forced to the golden value) */
    m2l_frame_t plain, sealed;
    CHECK(decode_hex_frame(golden("plain_data"), &plain) == 1);
    s.tx_ctr = 0; CHECK(m2l_sec_seal(&s, M2L_DIR_UP, &plain, &sealed) == 0); encode_hex(&sealed, hex);
    CHECK(strcmp(hex, golden("sealed_data_ctr0")) == 0);

    /* C opens what Python sealed */
    m2l_session_t rx; m2l_session_derive(&rx, key, node, nn, gn);
    m2l_frame_t py, got;
    CHECK(decode_hex_frame(golden("sealed_data_ctr0"), &py) == 1 && py.ver == 2);
    CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &py, &got) == 0 && got.len == plain.len && memcmp(got.payload, plain.payload, plain.len) == 0);
    CHECK(m2l_frame_validate(&got) == M2L_VAL_OK);
    CHECK(decode_hex_frame(golden("sealed_hb_ctr7"), &py) == 1 && m2l_sec_open(&rx, M2L_DIR_UP, &py, &got) == 0 && got.len == M2L_HB_LEN);
    /* downlink ACK: the node side holds its own receive counter (a session object only receives in one direction) */
    m2l_session_t node_side; m2l_session_derive(&node_side, key, node, nn, gn);
    CHECK(decode_hex_frame(golden("sealed_ack_down_ctr3"), &py) == 1);
    CHECK(m2l_sec_open(&node_side, M2L_DIR_DOWN, &py, &got) == 0 && got.type == M2L_TYPE_ACK && got.len == 0 && m2l_ack_matches(&got, node, 0x0304));
    m2l_session_t refl; m2l_session_derive(&refl, key, node, nn, gn);
    CHECK(m2l_sec_open(&refl, M2L_DIR_UP, &py, &got) == M2L_SEC_ERR_AUTH);      /* direction is bound into the nonce: no reflection */
}

static void test_seal_open(void)
{
    uint8_t key[16], nn[8], gn[8]; rbytes(key, 16); rbytes(nn, 8); rbytes(gn, 8);
    m2l_session_t tx, rx;
    m2l_session_derive(&tx, key, 7, nn, gn); m2l_session_derive(&rx, key, 7, nn, gn);
    m2l_frame_t p, w, o; memset(&p, 0, sizeof p);
    p.type = M2L_TYPE_HEARTBEAT; p.node = 7; p.seq = 1; p.len = M2L_HB_LEN; rbytes(p.payload, M2L_HB_LEN);

    for (int i = 0; i < 50; i++) {
        p.seq = (uint16_t)i;
        CHECK(m2l_sec_seal(&tx, M2L_DIR_UP, &p, &w) == 0 && w.ver == 2 && w.len == M2L_HB_LEN + M2L_SEC_OVERHEAD);
        CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &w, &o) == 0 && o.len == p.len && memcmp(o.payload, p.payload, p.len) == 0);
        CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &w, &o) == M2L_SEC_ERR_REPLAY);    /* the very same frame again */
    }
    CHECK(tx.tx_ctr == 50 && rx.rx_max == 49);

    /* a captured older frame is rejected even though it is authentic */
    p.seq = 100; m2l_frame_t old; m2l_sec_seal(&tx, M2L_DIR_UP, &p, &old);
    p.seq = 101; m2l_sec_seal(&tx, M2L_DIR_UP, &p, &w);
    CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &w, &o) == 0);
    CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &old, &o) == M2L_SEC_ERR_REPLAY);      /* arrives out of order: dropped */

    /* every single-bit modification of header, counter, ciphertext or tag is detected */
    uint8_t wire[M2L_MAX_FRAME]; p.seq = 102; m2l_sec_seal(&tx, M2L_DIR_UP, &p, &w);
    m2l_rx_t dec;
    int accepted = 0, tried = 0;
    size_t n = m2l_frame_encode(&w, wire, sizeof wire);
    for (size_t byte = 1; byte < n - 2; byte++) for (int bit = 0; bit < 8; bit++) {   /* skip SOF and CRC: tag must catch the rest */
        m2l_frame_t t = w;
        switch (byte) {
        case 1: t.type ^= (uint8_t)(1 << (bit % 4)); if (bit >= 4) t.ver ^= (uint8_t)(1 << (bit - 4)); break;
        case 2: t.node ^= (uint16_t)(1 << bit); break;
        case 3: t.node ^= (uint16_t)(1 << (bit + 8)); break;
        case 4: t.seq ^= (uint16_t)(1 << bit); break;
        case 5: t.seq ^= (uint16_t)(1 << (bit + 8)); break;
        case 6: t.flags ^= (uint8_t)(1 << bit); break;
        case 7: continue;                                                    /* length is covered by the framing itself */
        default: t.payload[byte - 8] ^= (uint8_t)(1 << bit);
        }
        m2l_session_t probe = rx;                                            /* fresh copy: state must not matter */
        m2l_frame_t pl; tried++;
        if (m2l_sec_open(&probe, M2L_DIR_UP, &t, &pl) == 0) accepted++;
    }
    (void)dec;
    CHECK(tried > 100 && accepted == 0);

    /* wrong key, wrong node binding, wrong type */
    uint8_t other[16]; rbytes(other, 16);
    m2l_session_t bad; m2l_session_derive(&bad, other, 7, nn, gn);
    CHECK(m2l_sec_open(&bad, M2L_DIR_UP, &w, &o) == M2L_SEC_ERR_AUTH);
    m2l_frame_t x = w; x.type = M2L_TYPE_DATA; CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &x, &o) == M2L_SEC_ERR_AUTH);
    x = w; x.len = (uint8_t)(w.len - 1); CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &x, &o) == M2L_SEC_ERR_AUTH);
    x = w; x.len = 5;  CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &x, &o) == M2L_SEC_ERR_LEN);
    x = w; x.ver = 1;  CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &x, &o) == M2L_SEC_ERR_VERSION);   /* plaintext frame cannot pose as sealed */
    CHECK(m2l_sec_open(&rx, M2L_DIR_UP, &w, &o) == 0);                                       /* the genuine frame still works */

    /* size limits and counter exhaustion */
    m2l_frame_t big; memset(&big, 0, sizeof big); big.type = M2L_TYPE_DATA; big.node = 7;
    big.len = M2L_SEC_MAX_PLAIN; CHECK(m2l_sec_seal(&tx, M2L_DIR_UP, &big, &w) == 0 && w.len == M2L_MAX_PAYLOAD);
    big.len = M2L_SEC_MAX_PLAIN + 1; CHECK(m2l_sec_seal(&tx, M2L_DIR_UP, &big, &w) == M2L_SEC_ERR_LEN);
    big.len = 0; big.type = M2L_TYPE_JOIN_REQ; CHECK(m2l_sec_seal(&tx, M2L_DIR_UP, &big, &w) == M2L_SEC_ERR_ARG);
    tx.tx_ctr = 0xFFFFFFFEu; big.type = M2L_TYPE_ACK;
    CHECK(m2l_sec_seal(&tx, M2L_DIR_UP, &big, &w) == 0 && m2l_sec_seal(&tx, M2L_DIR_UP, &big, &w) == M2L_SEC_ERR_EXHAUSTED);
    m2l_session_t none; m2l_session_clear(&none);
    CHECK(m2l_sec_seal(&none, M2L_DIR_UP, &big, &w) == M2L_SEC_ERR_STATE);
}

/* ---------------------------------------------------------------- node / gateway scenarios */
typedef struct { uint8_t key[16]; uint16_t node; m2l_session_t s; uint8_t nn[8]; uint16_t seq; } nodectx_t;

/* full JOIN exchange: returns 0 on success */
static int node_join(nodectx_t *n, m2l_gwsess_t *g, uint32_t now, m2l_frame_t *captured_req, m2l_frame_t *captured_acc)
{
    rbytes(n->nn, 8);
    m2l_frame_t req, acc; uint8_t gn[8]; rbytes(gn, 8);
    if (m2l_join_make_req(n->key, n->node, n->seq++, n->nn, &req) != 0) return -1;
    if (captured_req) *captured_req = req;
    int rc = m2l_gws_join(g, n->key, &req, gn, now, &acc);
    if (rc) return rc;
    if (captured_acc) *captured_acc = acc;
    uint8_t gn2[8];
    rc = m2l_join_check_acc(n->key, &acc, n->nn, gn2);
    if (rc) return rc;
    m2l_session_derive(&n->s, n->key, n->node, n->nn, gn2);
    return 0;
}

static int node_send_data(nodectx_t *n, m2l_gwsess_t *g, uint32_t now, m2l_frame_t *wire_out, m2l_frame_t *plain_at_gw)
{
    m2l_frame_t p, w; memset(&p, 0, sizeof p);
    p.type = M2L_TYPE_DATA; p.node = n->node; p.seq = n->seq++; p.flags = M2L_FLAG_ACK_REQ;
    m2l_pb_t pb; m2l_pb_init(&pb, p.payload, sizeof p.payload);
    uint8_t d[2] = {1, 2}; m2l_pb_add(&pb, 1, 3, 0, 1, 0, d); p.len = (uint8_t)m2l_pb_size(&pb);
    int rc = m2l_sec_seal(&n->s, M2L_DIR_UP, &p, &w);
    if (rc) return rc;
    if (wire_out) *wire_out = w;
    return m2l_gws_open(g, now, &w, plain_at_gw);
}

static void test_scenarios(void)
{
    static m2l_gwsess_t g; m2l_gws_init(&g);
    nodectx_t n; memset(&n, 0, sizeof n); rbytes(n.key, 16); n.node = 11;
    m2l_frame_t pl, req1, acc1, w;

    /* data before any session is refused */
    CHECK(m2l_sec_seal(&n.s, M2L_DIR_UP, &pl, &w) != 0);
    memset(&pl, 0, sizeof pl);

    CHECK(node_join(&n, &g, 1000, &req1, &acc1) == 0);
    m2l_frame_t first_wire;
    CHECK(node_send_data(&n, &g, 2000, &first_wire, &pl) == 0 && pl.type == M2L_TYPE_DATA && m2l_frame_validate(&pl) == M2L_VAL_OK);
    CHECK(g.promoted == 1);
    /* gateway ACK: sealed with the active session, node opens it and matches seq */
    m2l_frame_t ack, ackp;
    CHECK(m2l_gws_seal_ack(&g, 11, pl.seq, &ack) == 0 && ack.ver == 2);
    CHECK(m2l_sec_open(&n.s, M2L_DIR_DOWN, &ack, &ackp) == 0 && m2l_ack_matches(&ackp, 11, pl.seq));
    CHECK(m2l_sec_open(&n.s, M2L_DIR_DOWN, &ack, &ackp) == M2L_SEC_ERR_REPLAY);               /* replayed ACK refused */

    for (int i = 0; i < 20; i++) CHECK(node_send_data(&n, &g, 3000 + i, NULL, &pl) == 0);

    /* 1. replay of a captured DATA frame */
    CHECK(m2l_gws_open(&g, 4000, &first_wire, &pl) == M2L_SEC_ERR_REPLAY && g.replays >= 1);

    /* 2. replay of a captured JOIN_REQ: the healthy session keeps working (no denial of service) */
    m2l_frame_t acc_replayed; uint8_t gn_atk[8]; rbytes(gn_atk, 8);
    CHECK(m2l_gws_join(&g, n.key, &req1, gn_atk, 5000, &acc_replayed) == 0);                   /* creates a PENDING session only */
    CHECK(node_send_data(&n, &g, 5100, NULL, &pl) == 0 && g.promoted == 1);                    /* node never left the active session */
    uint8_t gnx[8];
    nodectx_t fresh = n; rbytes(fresh.nn, 8);                                                  /* the node's NEXT join uses a new nonce */
    CHECK(m2l_join_check_acc(n.key, &acc_replayed, fresh.nn, gnx) == M2L_SEC_ERR_AUTH);        /* old JOIN_ACC cannot be replayed to it */
    CHECK(m2l_join_check_acc(n.key, &acc1, fresh.nn, gnx) == M2L_SEC_ERR_AUTH);

    /* 3. impersonation: attacker without the key */
    uint8_t evil[16]; rbytes(evil, 16);
    nodectx_t atk; memset(&atk, 0, sizeof atk); memcpy(atk.key, evil, 16); atk.node = 11;
    uint32_t af = g.auth_failures;
    {   /* the attacker signs a JOIN_REQ with a key of his own; the gateway verifies it with the REAL key of node 11 */
        m2l_frame_t areq, aacc; uint8_t ann[8], agn[8]; rbytes(ann, 8); rbytes(agn, 8);
        CHECK(m2l_join_make_req(atk.key, 11, 1, ann, &areq) == 0);
        CHECK(m2l_gws_join(&g, n.key, &areq, agn, 6000, &aacc) == M2L_SEC_ERR_AUTH && g.auth_failures == af + 1);
    }
    m2l_frame_t forged; memset(&forged, 0, sizeof forged);
    forged.ver = 2; forged.type = M2L_TYPE_DATA; forged.node = 11; forged.seq = 999; forged.len = 30;
    for (int i = 0; i < 2000; i++) { rbytes(forged.payload, 30); CHECK(m2l_gws_open(&g, 6100, &forged, &pl) != 0); }
    CHECK(node_send_data(&n, &g, 6200, NULL, &pl) == 0);                                        /* flood of forgeries did not disturb the node */

    /* 4. node restart: new JOIN, first authentic frame promotes it, everything from the old session is dead */
    m2l_frame_t old_wire; CHECK(node_send_data(&n, &g, 7000, &old_wire, &pl) == 0);
    uint32_t pr = g.promoted;
    CHECK(node_join(&n, &g, 8000, NULL, NULL) == 0);                                            /* n.s is a brand-new session, ctr restarts at 0 */
    CHECK(n.s.tx_ctr == 0);
    CHECK(node_send_data(&n, &g, 8100, NULL, &pl) == 0 && g.promoted == pr + 1);
    CHECK(m2l_gws_open(&g, 8200, &old_wire, &pl) == M2L_SEC_ERR_AUTH);                          /* old-session frame rejected */
    CHECK(m2l_gws_open(&g, 8200, &first_wire, &pl) != 0);

    /* 5. gateway restart: sessions are gone, node must re-join, nothing is accepted meanwhile */
    m2l_gws_init(&g);
    CHECK(node_send_data(&n, &g, 9000, NULL, &pl) == M2L_SEC_ERR_STATE);
    CHECK(node_join(&n, &g, 9100, NULL, NULL) == 0 && node_send_data(&n, &g, 9200, NULL, &pl) == 0);

    /* 6. idle expiry */
    CHECK(node_send_data(&n, &g, 9300, &old_wire, &pl) == 0);
    CHECK(node_send_data(&n, &g, 9300u + M2L_SESSION_IDLE_MS + 10u, NULL, &pl) == M2L_SEC_ERR_STATE && g.expired == 1);
    CHECK(node_join(&n, &g, 9400u + M2L_SESSION_IDLE_MS, NULL, NULL) == 0 && node_send_data(&n, &g, 9500u + M2L_SESSION_IDLE_MS, NULL, &pl) == 0);

    /* 7. table overflow: least recently used node is evicted, the others keep working */
    m2l_gws_init(&g);
    static nodectx_t many[M2L_GW_SESSIONS + 1];
    uint32_t t = 100;
    for (int i = 0; i < M2L_GW_SESSIONS + 1; i++) {
        memset(&many[i], 0, sizeof many[i]); rbytes(many[i].key, 16); many[i].node = (uint16_t)(100 + i);
        CHECK(node_join(&many[i], &g, t, NULL, NULL) == 0 && node_send_data(&many[i], &g, t + 1, NULL, &pl) == 0);
        t += 100;
    }
    CHECK(g.evictions == 1);
    CHECK(node_send_data(&many[0], &g, t, NULL, &pl) == M2L_SEC_ERR_STATE);                      /* node 100 was evicted: must re-join */
    CHECK(node_send_data(&many[M2L_GW_SESSIONS], &g, t, NULL, &pl) == 0);
    CHECK(node_join(&many[0], &g, t + 10, NULL, NULL) == 0 && node_send_data(&many[0], &g, t + 20, NULL, &pl) == 0);

    /* 8. cross-node confusion: a frame of node A presented as node B */
    m2l_frame_t wa; CHECK(node_send_data(&many[2], &g, t + 30, &wa, &pl) == 0);
    wa.node = many[3].node; CHECK(m2l_gws_open(&g, t + 40, &wa, &pl) != 0);
}

static void test_random_garbage(void)
{
    static m2l_gwsess_t g; m2l_gws_init(&g);
    nodectx_t n; memset(&n, 0, sizeof n); rbytes(n.key, 16); n.node = 5;
    CHECK(node_join(&n, &g, 1, NULL, NULL) == 0);
    int accepted = 0;
    for (int i = 0; i < 200000; i++) {
        m2l_frame_t f, o; memset(&f, 0, sizeof f);
        f.ver = (uint8_t)(1 + rnd() % 2); f.type = (uint8_t)(rnd() % 5); f.node = (rnd() & 1) ? 5 : (uint16_t)rnd(); f.seq = (uint16_t)rnd();
        f.flags = (uint8_t)rnd(); f.len = (uint8_t)(rnd() % (M2L_MAX_PAYLOAD + 1)); rbytes(f.payload, f.len);
        accepted += (m2l_gws_open(&g, 2, &f, &o) == 0);
        uint8_t nn[8]; (void)m2l_join_check_req(n.key, &f, nn);
    }
    CHECK(accepted == 0);
}

int main(void)
{
    test_golden();
    test_seal_open();
    test_scenarios();
    test_random_garbage();
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
