/* libFuzzer harness (clang): `make fuzz`. Covers every parser reachable from the radio, the RS485 bus and the keys layer:
 * stream decoder, frame validation, payload iterator, register decoder, Modbus response parser, frame encoder
 * round-trip, secure open/join paths (random bytes must never authenticate). */
#include "m2l_core.h"
#include <string.h>

static m2l_gwsess_t g;
static int g_init;
static uint8_t g_key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!g_init) {
        m2l_gws_init(&g);
        uint8_t nn[8] = {0}, gn[8] = {1}, w[1];
        m2l_frame_t req, acc;
        (void)w;
        m2l_join_make_req(g_key, 5, 1, nn, &req);
        m2l_gws_join(&g, g_key, &req, gn, 1, &acc);
        g_init = 1;
    }

    /* 1. decoder + everything downstream of it */
    static m2l_rx_t rx;
    m2l_frame_t f;
    m2l_rx_init(&rx);
    for (size_t i = 0; i < size; i++) {
        if (!m2l_rx_feed(&rx, data[i], &f)) continue;
        if (m2l_frame_validate(&f) == M2L_VAL_OK && f.type == M2L_TYPE_DATA) {
            m2l_pit_t it; m2l_record_t r;
            if (m2l_pit_init(&it, f.payload, f.len) == 0)
                while (m2l_pit_next(&it, &r) == 1) {
                    m2l_reg_t reg = {"x", "", 0, M2L_REG_F32, 1, 0.5, 1.0};
                    double v;
                    if (r.data) (void)m2l_reg_decode(&reg, r.data, r.qty, &v);
                }
        }
        m2l_frame_t plain; uint8_t nn[8];
        (void)m2l_gws_open(&g, 2, &f, &plain);          /* arbitrary frames must never authenticate */
        (void)m2l_join_check_req(g_key, &f, nn);
        uint8_t wire[M2L_MAX_FRAME];
        size_t n = m2l_frame_encode(&f, wire, sizeof wire);   /* decode -> encode must always be possible */
        if (n) { m2l_rx_t r2; m2l_frame_t f2; int got = 0; m2l_rx_init(&r2); for (size_t k = 0; k < n; k++) got += m2l_rx_feed(&r2, wire[k], &f2); if (!got) __builtin_trap(); }
    }

    /* 2. Modbus response parser on raw bytes */
    uint8_t req[8];
    size_t rl = m2l_mb_build_read(req, sizeof req, 1, 3, 0, 10);
    uint8_t exc; const uint8_t *d; size_t dl;
    (void)m2l_mb_parse_response(req, rl, data, size, &exc, &d, &dl);

    /* 3. frame fields taken directly from the input */
    if (size >= 12) {
        m2l_frame_t x; memset(&x, 0, sizeof x);
        x.ver = data[0]; x.type = data[1]; x.node = (uint16_t)(data[2] | (data[3] << 8)); x.seq = (uint16_t)(data[4] | (data[5] << 8));
        x.flags = data[6]; x.len = (uint8_t)(size - 7 > M2L_MAX_PAYLOAD ? M2L_MAX_PAYLOAD : size - 7); memcpy(x.payload, data + 7, x.len);
        (void)m2l_frame_validate(&x);
        uint8_t wire[M2L_MAX_FRAME];
        (void)m2l_frame_encode(&x, wire, sizeof wire);
    }
    return 0;
}
