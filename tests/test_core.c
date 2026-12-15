/* Host unit tests for lib/m2l_core. Run from the repo root: `make test-c`. */
#include "m2l_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static void to_hex(const uint8_t *p, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
    out[2 * n] = 0;
}

static char golden_buf[8192];
static const char *golden(const char *key)
{
    static char val[1024];
    FILE *f = fopen("tests/golden.txt", "r");
    if (!f) { printf("cannot open tests/golden.txt\n"); exit(2); }
    size_t n = fread(golden_buf, 1, sizeof golden_buf - 1, f);
    golden_buf[n] = 0;
    fclose(f);
    for (char *line = strtok(golden_buf, "\n"); line; line = strtok(NULL, "\n")) {
        size_t kl = strlen(key);
        if (line[0] != '#' && strncmp(line, key, kl) == 0 && line[kl] == ' ') {
            strncpy(val, line + kl + 1, sizeof val - 1);
            return val;
        }
    }
    printf("golden key %s missing\n", key);
    exit(2);
}

static size_t with_crc(uint8_t *buf, size_t n)
{
    uint16_t c = m2l_crc16_modbus(buf, n);
    buf[n] = (uint8_t)c; buf[n + 1] = (uint8_t)(c >> 8);
    return n + 2;
}

static void test_crc(void)
{
    CHECK(m2l_crc16_modbus((const uint8_t *)"123456789", 9) == 0x4B37);
    CHECK(m2l_crc16_ccitt((const uint8_t *)"123456789", 9) == 0x29B1);
    CHECK(m2l_crc16_modbus(NULL, 0) == 0xFFFF);
    CHECK(strtoul(golden("crc_modbus_123456789"), NULL, 16) == 0x4B37);
    CHECK(strtoul(golden("crc_ccitt_123456789"), NULL, 16) == 0x29B1);
}

static void test_modbus(void)
{
    uint8_t req[16], rsp[300];
    char s[600];

    size_t n = m2l_mb_build_read(req, sizeof req, 1, 3, 0, 10);
    CHECK(n == 8);
    to_hex(req, n, s);
    CHECK(strcmp(s, golden("modbus_req_read")) == 0);
    CHECK(req[6] == 0xC5 && req[7] == 0xCD); /* canonical 01 03 00 00 00 0A C5 CD */

    CHECK(m2l_mb_build_read(req, sizeof req, 1, 6, 0, 1) == 0);   /* bad function */
    CHECK(m2l_mb_build_read(req, sizeof req, 1, 3, 0, 0) == 0);   /* qty 0 */
    CHECK(m2l_mb_build_read(req, sizeof req, 1, 3, 0, 126) == 0); /* qty too large */
    CHECK(m2l_mb_build_read(req, 7, 1, 3, 0, 1) == 0);            /* buffer too small */

    n = m2l_mb_build_read(req, sizeof req, 5, 4, 0x0102, 2);
    CHECK(m2l_mb_expected_len(req, n) == 9);

    /* valid read response: 5 04 | 4 | 00 EB 03 E8 */
    size_t rl = 0;
    rsp[rl++] = 5; rsp[rl++] = 4; rsp[rl++] = 4;
    rsp[rl++] = 0x00; rsp[rl++] = 0xEB; rsp[rl++] = 0x03; rsp[rl++] = 0xE8;
    rl = with_crc(rsp, rl);
    uint8_t exc = 99; const uint8_t *d = NULL; size_t dl = 0;
    CHECK(m2l_mb_parse_response(req, n, rsp, rl, &exc, &d, &dl) == M2L_MB_OK);
    CHECK(dl == 4 && d == &rsp[3] && d[1] == 0xEB && exc == 0);

    uint8_t bad[300]; memcpy(bad, rsp, rl);
    bad[4] ^= 0x01;
    CHECK(m2l_mb_parse_response(req, n, bad, rl, &exc, &d, &dl) == M2L_MB_ERR_CRC);
    CHECK(m2l_mb_parse_response(req, n, rsp, 4, &exc, &d, &dl) == M2L_MB_ERR_SHORT);

    memcpy(bad, rsp, rl); bad[0] = 6; with_crc(bad, rl - 2);
    CHECK(m2l_mb_parse_response(req, n, bad, rl, &exc, &d, &dl) == M2L_MB_ERR_ADDR);

    memcpy(bad, rsp, rl); bad[1] = 3; with_crc(bad, rl - 2);
    CHECK(m2l_mb_parse_response(req, n, bad, rl, &exc, &d, &dl) == M2L_MB_ERR_FUNC);

    memcpy(bad, rsp, rl); bad[2] = 6; with_crc(bad, rl - 2);
    CHECK(m2l_mb_parse_response(req, n, bad, rl, &exc, &d, &dl) == M2L_MB_ERR_LEN);

    /* exception response: 5 84 02 */
    uint8_t ex[5] = {5, 0x84, 0x02}; with_crc(ex, 3);
    CHECK(m2l_mb_parse_response(req, n, ex, 5, &exc, &d, &dl) == M2L_MB_EXCEPTION && exc == 2);

    /* write single / multi echo */
    n = m2l_mb_build_write_single(req, sizeof req, 9, 0x0010, 0x1234);
    CHECK(n == 8 && m2l_mb_expected_len(req, n) == 8);
    CHECK(m2l_mb_parse_response(req, n, req, n, &exc, &d, &dl) == M2L_MB_OK); /* echo */

    uint16_t vals[3] = {1, 2, 3};
    size_t wn = m2l_mb_build_write_multi(rsp, sizeof rsp, 9, 0x0020, vals, 3);
    CHECK(wn == 9 + 6 && rsp[6] == 6 && rsp[7] == 0 && rsp[8] == 1);
    CHECK(m2l_mb_expected_len(rsp, wn) == 8);
    uint8_t ack[8] = {9, 0x10, 0x00, 0x20, 0x00, 0x03}; with_crc(ack, 6);
    CHECK(m2l_mb_parse_response(rsp, wn, ack, 8, &exc, &d, &dl) == M2L_MB_OK);
    CHECK(m2l_mb_build_write_multi(rsp, 10, 9, 0, vals, 3) == 0);
}

static size_t build_golden_frame(uint8_t *out)
{
    m2l_frame_t f;
    memset(&f, 0, sizeof f);
    m2l_pb_t pb;
    m2l_pb_init(&pb, f.payload, sizeof f.payload);
    const uint8_t d1[4] = {0x00, 0xEB, 0x03, 0xE8};
    CHECK(m2l_pb_add(&pb, 1, 3, 0, 2, 0, d1) == 0);
    CHECK(m2l_pb_add(&pb, 2, 4, 0x0010, 1, M2L_ST_TIMEOUT, NULL) == 0);
    f.type = M2L_TYPE_DATA; f.node = 0x0102; f.seq = 0x0304; f.flags = M2L_FLAG_ACK_REQ;
    f.len = (uint8_t)m2l_pb_size(&pb);
    return m2l_frame_encode(&f, out, M2L_MAX_FRAME);
}

static void test_frames(void)
{
    uint8_t wire[M2L_MAX_FRAME];
    char s[1024];
    size_t n = build_golden_frame(wire);
    to_hex(wire, n, s);
    CHECK(strcmp(s, golden("frame_data")) == 0);

    /* heartbeat + ack golden */
    m2l_frame_t hbf; memset(&hbf, 0, sizeof hbf);
    m2l_heartbeat_t hb = {86400, 513, 3, 1, 2};
    hbf.type = M2L_TYPE_HEARTBEAT; hbf.node = 7; hbf.seq = 9; hbf.len = (uint8_t)m2l_hb_encode(&hb, hbf.payload, sizeof hbf.payload);
    uint8_t w2[64]; size_t n2 = m2l_frame_encode(&hbf, w2, sizeof w2);
    to_hex(w2, n2, s);
    CHECK(strcmp(s, golden("frame_heartbeat")) == 0);
    m2l_frame_t ackf; memset(&ackf, 0, sizeof ackf);
    ackf.type = M2L_TYPE_ACK; ackf.node = 0x0102; ackf.seq = 0x0304;
    n2 = m2l_frame_encode(&ackf, w2, sizeof w2);
    to_hex(w2, n2, s);
    CHECK(strcmp(s, golden("frame_ack")) == 0);

    /* clean decode */
    m2l_rx_t rx; m2l_rx_init(&rx);
    m2l_frame_t out; int got = 0;
    for (size_t i = 0; i < n; i++) got += m2l_rx_feed(&rx, wire[i], &out);
    CHECK(got == 1 && out.type == M2L_TYPE_DATA && out.node == 0x0102 && out.seq == 0x0304 && out.flags == 1);

    m2l_pit_t it; m2l_record_t rec;
    CHECK(m2l_pit_init(&it, out.payload, out.len) == 0);
    CHECK(m2l_pit_next(&it, &rec) == 1 && rec.slave == 1 && rec.func == 3 && rec.qty == 2 && rec.status == 0 && rec.data[1] == 0xEB);
    CHECK(m2l_pit_next(&it, &rec) == 1 && rec.slave == 2 && rec.start == 0x10 && rec.status == M2L_ST_TIMEOUT && rec.data == NULL);
    CHECK(m2l_pit_next(&it, &rec) == 0);

    /* heartbeat roundtrip */
    m2l_heartbeat_t hb2;
    CHECK(m2l_hb_decode(hbf.payload, hbf.len, &hb2) == 0 && hb2.uptime_s == 86400 && hb2.tx_frames == 513 && hb2.mb_errors == 3 && hb2.fw_minor == 2);
    CHECK(m2l_hb_decode(hbf.payload, 9, &hb2) == -1);

    /* garbage prefix + trailing RSSI byte (0xA5 on purpose) + second frame */
    m2l_rx_init(&rx);
    uint8_t stream[512]; size_t sl = 0;
    const uint8_t junk[] = {0x00, 0xFF, 0xA5, 0xA5, 0x13};
    memcpy(stream + sl, junk, sizeof junk); sl += sizeof junk;
    memcpy(stream + sl, wire, n); sl += n;
    stream[sl++] = 0xA5; /* RSSI byte that looks like SOF */
    memcpy(stream + sl, wire, n); sl += n;
    got = 0;
    for (size_t i = 0; i < sl; i++) got += m2l_rx_feed(&rx, stream[i], &out);
    CHECK(got == 2);

    /* corrupted frame followed by a valid one: only the valid one survives */
    m2l_rx_init(&rx);
    uint8_t corrupt[M2L_MAX_FRAME]; memcpy(corrupt, wire, n); corrupt[10] ^= 0x40;
    got = 0;
    for (size_t i = 0; i < n; i++) got += m2l_rx_feed(&rx, corrupt[i], &out);
    for (size_t i = 0; i < n; i++) got += m2l_rx_feed(&rx, wire[i], &out);
    CHECK(got == 1 && rx.stats.crc_errors >= 1);

    /* a valid frame embedded inside the bytes of a truncated one is still found */
    m2l_rx_init(&rx);
    got = 0;
    for (size_t i = 0; i < 6; i++) got += m2l_rx_feed(&rx, wire[i], &out); /* truncated start */
    for (size_t i = 0; i < n; i++) got += m2l_rx_feed(&rx, wire[i], &out);
    for (size_t i = 0; i < 4; i++) got += m2l_rx_feed(&rx, 0x55, &out);
    CHECK(got >= 1);

    /* oversize length is rejected, encode refuses it */
    m2l_frame_t big; memset(&big, 0, sizeof big); big.len = M2L_MAX_PAYLOAD;
    CHECK(m2l_frame_encode(&big, wire, sizeof wire) == M2L_MAX_FRAME);
    CHECK(m2l_frame_encode(&big, wire, 20) == 0);
}

static void test_frames_overflow(void)
{
    uint8_t pbuf[16]; m2l_pb_t pb; m2l_pb_init(&pb, pbuf, sizeof pbuf);
    uint8_t dd[20] = {0};
    CHECK(m2l_pb_add(&pb, 1, 3, 0, 5, 0, dd) == -1);
    CHECK(m2l_pb_size(&pb) == 1 && pbuf[0] == 0);
    CHECK(m2l_pb_add(&pb, 1, 3, 0, 4, 0, dd) == 0);
    CHECK(m2l_pb_size(&pb) == 15 && pbuf[0] == 1);

    /* malformed payloads */
    m2l_pit_t it; m2l_record_t rec;
    uint8_t trunc[] = {1, 1, 3, 0, 0, 2, 0, 0xAA}; /* claims 2 regs, has 1 byte */
    CHECK(m2l_pit_init(&it, trunc, sizeof trunc) == 0);
    CHECK(m2l_pit_next(&it, &rec) == -1);
    uint8_t trailing[] = {0, 0xEE};
    m2l_pit_init(&it, trailing, sizeof trailing);
    CHECK(m2l_pit_next(&it, &rec) == -1);
}

static void test_values(void)
{
    const uint8_t d[] = {0xFF, 0x38,  0x00, 0x01, 0x86, 0xA0,  0x86, 0xA0, 0x00, 0x01,  0x3F, 0x80, 0x00, 0x00};
    double v;
    m2l_reg_t s16 = {"t", "C", 0, M2L_REG_S16, 0, 0.1, 0.0};
    CHECK(m2l_reg_decode(&s16, d, 7, &v) == 0 && v > -20.01 && v < -19.99);   /* 0xFF38 = -200 -> -20.0 */
    m2l_reg_t u16 = {"t", "", 0, M2L_REG_U16, 0, 1.0, 0.0};
    CHECK(m2l_reg_decode(&u16, d, 7, &v) == 0 && v == 65336.0);
    m2l_reg_t u32 = {"e", "", 1, M2L_REG_U32, 0, 1.0, 0.0};                    /* 0x000186A0 = 100000 */
    CHECK(m2l_reg_decode(&u32, d, 7, &v) == 0 && v == 100000.0);
    m2l_reg_t u32le = {"e", "", 3, M2L_REG_U32, 1, 0.01, 0.0};                  /* words 86A0 0001 low-first */
    CHECK(m2l_reg_decode(&u32le, d, 7, &v) == 0 && v > 999.99 && v < 1000.01);
    m2l_reg_t f32 = {"f", "", 5, M2L_REG_F32, 0, 2.0, 1.0};                    /* 1.0f*2+1 */
    CHECK(m2l_reg_decode(&f32, d, 7, &v) == 0 && v == 3.0);
    m2l_reg_t s32 = {"p", "", 0, M2L_REG_S32, 0, 1.0, 0.0};                    /* 0xFF380001 */
    CHECK(m2l_reg_decode(&s32, d, 7, &v) == 0 && v == (double)(int32_t)0xFF380001u);
    m2l_reg_t oob = {"x", "", 6, M2L_REG_U32, 0, 1.0, 0.0};
    CHECK(m2l_reg_decode(&oob, d, 7, &v) == -1);
    CHECK(strcmp(m2l_status_str(0xF0), "timeout") == 0 && strcmp(m2l_status_str(2), "illegal_data_address") == 0);
}

static void test_nonfinite_and_duty_extremes(void)
{
    double v;
    const uint8_t nan[4] = {0x7F, 0xC0, 0x00, 0x00}, inf[4] = {0x7F, 0x80, 0x00, 0x00}, ninf[4] = {0xFF, 0x80, 0x00, 0x00};
    const uint8_t negzero[4] = {0x80, 0x00, 0x00, 0x00}, big[4] = {0x7F, 0x7F, 0xFF, 0xFF};
    m2l_reg_t f = {"f", "", 0, M2L_REG_F32, 0, 1.0, 0.0};
    CHECK(m2l_reg_decode(&f, nan, 2, &v) == -2);
    CHECK(m2l_reg_decode(&f, inf, 2, &v) == -2);
    CHECK(m2l_reg_decode(&f, ninf, 2, &v) == -2);
    CHECK(m2l_reg_decode(&f, negzero, 2, &v) == 0 && v == 0.0);
    CHECK(m2l_reg_decode(&f, big, 2, &v) == 0 && v > 3.0e38);
    m2l_reg_t of = {"f", "", 0, M2L_REG_F32, 0, 1.0e300, 0.0};
    CHECK(m2l_reg_decode(&of, big, 2, &v) == -2);                                    /* scale overflow -> inf */

    CHECK(m2l_airtime_ms(40, 0) == 0xFFFFFFFFu);                                     /* zero rate = impossible */
    CHECK(m2l_airtime_ms(2000000u, 2400) == 0xFFFFFFFFu);
    CHECK(m2l_airtime_ms(0, 62500) > 0);
    m2l_duty_t d;
    m2l_duty_init(&d, 0, 100000u, 0);                                                /* window 0 and pct > 100 % clamp */
    CHECK(d.pct_x100 == 10000u && d.cap == 10000u);
    m2l_duty_init(&d, 3600000u, 0, 0);                                               /* 0 % = never */
    CHECK(m2l_duty_try(&d, 1000000u, 1) == 0 && m2l_duty_wait_ms(&d, 1000000u, 1) == 0xFFFFFFFFu);
    m2l_duty_init(&d, 0xFFFFFFFFu, 10000u, 0);                                       /* maximum window x 100 % must not overflow */
    CHECK(m2l_duty_try(&d, 0, 0xFFFFFFFEu) == 1);
    CHECK(m2l_duty_try(&d, 0, 0xFFFFFFFFu) == 0);                                    /* the "impossible" airtime is never granted */
    m2l_duty_init(&d, 3600000u, 100u, 0);
    CHECK(m2l_duty_try(&d, 0, 0) == 1);                                              /* zero airtime consumes nothing */
}

static void test_duty(void)
{
    m2l_duty_t d;
    m2l_duty_init(&d, 3600000u, 100u, 0); /* 1 % of 1 h = 36 s */
    uint32_t at = m2l_airtime_ms(40, 2400); /* (40+12)*8/2.4k = 173.33 -> 174 ms */
    CHECK(at == 174);
    int sent = 0;
    while (m2l_duty_try(&d, 0, at)) sent++;
    CHECK(sent == 36000 / 174);                 /* bucket starts full: 206 frames */
    CHECK(m2l_duty_try(&d, 0, at) == 0);
    uint32_t w = m2l_duty_wait_ms(&d, 0, at);
    CHECK(w > 0 && w < 100000);
    CHECK(m2l_duty_try(&d, w, at) == 1);        /* credit regenerates at exactly 1 % */
    CHECK(m2l_duty_try(&d, w, at) == 0);
    /* wrap-around of the 32-bit ms counter must not break accounting */
    m2l_duty_init(&d, 3600000u, 100u, 0xFFFFFF00u);
    CHECK(m2l_duty_try(&d, 0x00000100u, 1000) == 1);
    CHECK(m2l_duty_wait_ms(&d, 0, 40000000u) == 0xFFFFFFFFu); /* can never fit in the window */
}

static void test_validate(void)
{
    uint8_t wire[M2L_MAX_FRAME];
    build_golden_frame(wire);
    m2l_frame_t f; memset(&f, 0, sizeof f);
    m2l_pb_t pb; m2l_pb_init(&pb, f.payload, sizeof f.payload);
    const uint8_t d[2] = {0, 1};
    m2l_pb_add(&pb, 1, 3, 0, 1, 0, d);
    f.type = M2L_TYPE_DATA; f.node = 5; f.seq = 1; f.flags = M2L_FLAG_ACK_REQ; f.len = (uint8_t)m2l_pb_size(&pb);
    CHECK(m2l_frame_validate(&f) == M2L_VAL_OK);

    m2l_frame_t g = f; g.node = 0;      CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_NODE);
    g = f; g.node = 0xFFFF;             CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_NODE);
    g = f; g.type = 9;                  CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_TYPE);
    g = f; g.flags = 0x80;              CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_FLAGS);
    g = f; g.payload[0] = 0;            CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);   /* zero records */
    g = f; g.payload[2] = 0x06;         CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);   /* func not pollable */
    g = f; g.payload[5] = 0;            CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);   /* qty 0 */
    for (unsigned code = 1; code <= 0xEF; code++) {                                          /* every Modbus exception code is representable */
        m2l_frame_t x; memset(&x, 0, sizeof x); x.type = M2L_TYPE_DATA; x.node = 5;
        m2l_pb_t xp; m2l_pb_init(&xp, x.payload, sizeof x.payload);
        CHECK(m2l_pb_add(&xp, 1, 3, 0, 1, (uint8_t)code, NULL) == 0);
        x.len = (uint8_t)m2l_pb_size(&xp);
        CHECK(m2l_frame_validate(&x) == M2L_VAL_OK);
    }
    g = f; g.payload[6] = 0x77;         CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);   /* exception status but data bytes still attached */
    g = f; g.payload[6] = 0xF5;         CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);   /* reserved local-error range */
    g = f; g.len = (uint8_t)(f.len + 1); CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);  /* trailing byte */
    g = f; g.len = 0;                   CHECK(m2l_frame_validate(&g) == M2L_VAL_BAD_PAYLOAD);

    m2l_frame_t a; memset(&a, 0, sizeof a); a.type = M2L_TYPE_ACK; a.node = 1;
    CHECK(m2l_frame_validate(&a) == M2L_VAL_OK);
    a.len = 1;                          CHECK(m2l_frame_validate(&a) == M2L_VAL_BAD_LEN);
    a.len = 0; a.flags = M2L_FLAG_RETRY; CHECK(m2l_frame_validate(&a) == M2L_VAL_BAD_FLAGS);

    m2l_frame_t h; memset(&h, 0, sizeof h); h.type = M2L_TYPE_HEARTBEAT; h.node = 1; h.len = M2L_HB_LEN;
    CHECK(m2l_frame_validate(&h) == M2L_VAL_OK);
    h.len = 9;                          CHECK(m2l_frame_validate(&h) == M2L_VAL_BAD_LEN);
    h.len = M2L_HB2_LEN;                CHECK(m2l_frame_validate(&h) == M2L_VAL_OK);
    h.len = M2L_HB2_LEN + 1;            CHECK(m2l_frame_validate(&h) == M2L_VAL_BAD_LEN);
    {
        m2l_heartbeat2_t a = {{86400, 513, 3, 2, 0}, 0xDEADBEEFu, 700, 9, 1, 4, 17, 2}, b;
        uint8_t buf[M2L_HB2_LEN];
        CHECK(m2l_hb2_encode(&a, buf, sizeof buf) == M2L_HB2_LEN && m2l_hb2_decode(buf, sizeof buf, &b) == 0);
        CHECK(b.regmap_hash == 0xDEADBEEFu && b.missed_polls == 700 && b.tx_drops == 9 && b.reset_reason == 1 &&
              b.radio_faults == 4 && b.queue_hw == 17 && b.wd_stalls == 2 && b.base.uptime_s == 86400 && b.base.fw_major == 2);
        CHECK(m2l_hb2_decode(buf, M2L_HB_LEN, &b) == -1 && m2l_hb2_encode(&a, buf, 21) == 0);
    }
    CHECK(m2l_status_valid(0) && m2l_status_valid(2) && m2l_status_valid(0xF2) && m2l_status_valid(7) && m2l_status_valid(0xEF));
    CHECK(!m2l_status_valid(0xF3) && !m2l_status_valid(0xFF));
    CHECK(strcmp(m2l_status_str(0x07), "modbus_exception") == 0 && strcmp(m2l_status_str(0xF3), "unknown") == 0);

    /* ACK acceptance requires the complete, valid frame to match node and seq exactly */
    m2l_frame_t k; memset(&k, 0, sizeof k); k.type = M2L_TYPE_ACK; k.node = 9; k.seq = 77;
    CHECK(m2l_ack_matches(&k, 9, 77));
    CHECK(!m2l_ack_matches(&k, 9, 78) && !m2l_ack_matches(&k, 8, 77));              /* wrong seq / node */
    k.len = 1;              CHECK(!m2l_ack_matches(&k, 9, 77)); k.len = 0;           /* unexpected payload */
    k.flags = M2L_FLAG_RETRY; CHECK(!m2l_ack_matches(&k, 9, 77)); k.flags = 0x40;
    CHECK(!m2l_ack_matches(&k, 9, 77)); k.flags = 0;                                 /* invalid flags */
    k.ver = 7;              CHECK(!m2l_ack_matches(&k, 9, 77)); k.ver = 0;           /* unsupported version */
    k.type = M2L_TYPE_DATA; CHECK(!m2l_ack_matches(&k, 9, 77)); k.type = M2L_TYPE_ACK;
    CHECK(!m2l_ack_matches(NULL, 9, 77));

    /* version handling: v1 and v2 are accepted by the decoder, others are counted as bad headers */
    for (uint8_t v = 0; v < 16; v++) {
        uint8_t w[16]; m2l_frame_t e; memset(&e, 0, sizeof e);
        e.type = M2L_TYPE_ACK; e.node = 3; e.ver = v;
        size_t en = m2l_frame_encode(&e, w, sizeof w);
        CHECK((en != 0) == (v == 0 || (v >= M2L_VERSION_MIN && v <= M2L_VERSION_MAX)));
    }
    {   /* forged version nibble with a valid CRC is rejected by the decoder, a valid v2 header is accepted */
        uint8_t w[16]; m2l_frame_t e, o; memset(&e, 0, sizeof e);
        e.type = M2L_TYPE_ACK; e.node = 3; e.ver = 2;
        size_t en = m2l_frame_encode(&e, w, sizeof w);
        m2l_rx_t r; m2l_rx_init(&r); int got = 0;
        for (size_t i = 0; i < en; i++) got += m2l_rx_feed(&r, w[i], &o);
        CHECK(got == 1 && o.ver == 2);
        w[1] = (uint8_t)((3 << 4) | M2L_TYPE_ACK);
        uint16_t c = m2l_crc16_ccitt(&w[1], 7); w[8] = (uint8_t)c; w[9] = (uint8_t)(c >> 8);
        m2l_rx_init(&r); got = 0;
        for (size_t i = 0; i < en; i++) got += m2l_rx_feed(&r, w[i], &o);
        CHECK(got == 0 && r.stats.bad_headers >= 1);
    }
}

/* Deterministic pseudo-random robustness / differential test (runs under ASan+UBSan). */
static uint32_t rng_state = 0x1234ABCDu;
static uint32_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }

static void test_random(void)
{
    m2l_rx_t rx; m2l_rx_init(&rx);
    m2l_frame_t out;
    /* 1. pure noise must never crash or overrun, whatever it contains */
    for (int i = 0; i < 300000; i++) {
        if (m2l_rx_feed(&rx, (uint8_t)rnd(), &out)) {
            m2l_pit_t it; m2l_record_t r;
            if (m2l_pit_init(&it, out.payload, out.len) == 0) while (m2l_pit_next(&it, &r) == 1) {}
            (void)m2l_frame_validate(&out);
        }
    }
    CHECK(rx.pos <= M2L_MAX_FRAME);

    /* 2. random valid frames interleaved with short noise bursts are all recovered, in order */
    m2l_rx_init(&rx);
    enum { N = 400 };
    static m2l_frame_t sent[N];
    int got = 0, ordered = 1;
    for (int i = 0; i < N; i++) {
        m2l_frame_t *f = &sent[i];
        memset(f, 0, sizeof *f);
        f->node = (uint16_t)(1 + rnd() % 0xFFFE);
        f->seq = (uint16_t)rnd();
        if (rnd() % 4 == 0) { f->type = M2L_TYPE_HEARTBEAT; f->len = M2L_HB_LEN; for (int k = 0; k < M2L_HB_LEN; k++) f->payload[k] = (uint8_t)rnd(); }
        else if (rnd() % 4 == 0) { f->type = M2L_TYPE_ACK; }
        else {
            f->type = M2L_TYPE_DATA; f->flags = (uint8_t)(rnd() & M2L_FLAGS_MASK);
            m2l_pb_t pb; m2l_pb_init(&pb, f->payload, sizeof f->payload);
            uint8_t data[250];
            for (unsigned k = 0; k < sizeof data; k++) data[k] = (uint8_t)rnd();
            for (int r = 0, n = 1 + rnd() % 5; r < n; r++)
                (void)m2l_pb_add(&pb, (uint8_t)(1 + rnd() % 247), (uint8_t)(3 + rnd() % 2), (uint16_t)rnd(),
                                 (uint8_t)(1 + rnd() % 30), (uint8_t)((rnd() % 5 == 0) ? M2L_ST_TIMEOUT : 0), data);
            f->len = (uint8_t)m2l_pb_size(&pb);
        }
        CHECK(m2l_frame_validate(f) == M2L_VAL_OK);
        uint8_t wire[M2L_MAX_FRAME];
        size_t n = m2l_frame_encode(f, wire, sizeof wire);
        for (unsigned k = 0, noise = rnd() % 6; k < noise; k++) {         /* short noise burst, may contain 0xA5 */
            uint8_t b = (rnd() % 3 == 0) ? 0xA5 : (uint8_t)rnd();
            if (m2l_rx_feed(&rx, b, &out)) got++;
        }
        for (size_t k = 0; k < n; k++) {
            if (m2l_rx_feed(&rx, wire[k], &out)) {
                if (got < N && (out.node != sent[got].node || out.seq != sent[got].seq)) ordered = 0;
                got++;
            }
        }
    }
    for (int k = 0; k < 800; k++) if (m2l_rx_feed(&rx, 0x00, &out)) got++;   /* flush */
    CHECK(got == N);
    CHECK(ordered);

    /* 3. Modbus response parser against random bytes and random CRC-valid garbage */
    uint8_t req[8]; size_t rl = m2l_mb_build_read(req, sizeof req, 7, 3, 0, 10);
    for (int i = 0; i < 100000; i++) {
        uint8_t buf[300]; size_t n = rnd() % 260;
        for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)rnd();
        if (n >= 5 && (rnd() & 1)) { buf[0] = 7; buf[1] = (rnd() & 1) ? 3 : 0x83; with_crc(buf, n - 2); }
        uint8_t exc; const uint8_t *d; size_t dl;
        int rc = m2l_mb_parse_response(req, rl, buf, n, &exc, &d, &dl);
        if (rc == M2L_MB_OK) CHECK(dl == 20 && d != NULL);
    }
}

int main(void)
{
    test_crc();
    test_modbus();
    test_frames();
    test_frames_overflow();
    test_values();
    test_duty();
    test_nonfinite_and_duty_extremes();
    test_validate();
    test_random();
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
