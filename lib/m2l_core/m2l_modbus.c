#include "m2l_modbus.h"
#include "m2l_crc.h"
#include <string.h>

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static size_t finish(uint8_t *buf, size_t n)
{
    uint16_t crc = m2l_crc16_modbus(buf, n);
    buf[n] = (uint8_t)(crc & 0xFF); /* Modbus RTU: CRC low byte first */
    buf[n + 1] = (uint8_t)(crc >> 8);
    return n + 2;
}

size_t m2l_mb_build_read(uint8_t *buf, size_t cap, uint8_t slave, uint8_t func,
                         uint16_t start, uint16_t qty)
{
    if (!buf || cap < 8) return 0;
    if (func != M2L_MB_FC_READ_HOLDING && func != M2L_MB_FC_READ_INPUT) return 0;
    if (qty < 1 || qty > M2L_MB_MAX_READ_QTY) return 0;
    buf[0] = slave;
    buf[1] = func;
    put_be16(&buf[2], start);
    put_be16(&buf[4], qty);
    return finish(buf, 6);
}

size_t m2l_mb_build_write_single(uint8_t *buf, size_t cap, uint8_t slave,
                                 uint16_t addr, uint16_t value)
{
    if (!buf || cap < 8) return 0;
    buf[0] = slave;
    buf[1] = M2L_MB_FC_WRITE_SINGLE;
    put_be16(&buf[2], addr);
    put_be16(&buf[4], value);
    return finish(buf, 6);
}

size_t m2l_mb_build_write_multi(uint8_t *buf, size_t cap, uint8_t slave, uint16_t start,
                                const uint16_t *values, uint16_t qty)
{
    if (!buf || !values || qty < 1 || qty > M2L_MB_MAX_WRITE_QTY) return 0;
    size_t need = 9u + 2u * qty;
    if (cap < need) return 0;
    buf[0] = slave;
    buf[1] = M2L_MB_FC_WRITE_MULTI;
    put_be16(&buf[2], start);
    put_be16(&buf[4], qty);
    buf[6] = (uint8_t)(2u * qty);
    for (uint16_t i = 0; i < qty; i++) put_be16(&buf[7 + 2u * i], values[i]);
    return finish(buf, 7u + 2u * qty);
}

size_t m2l_mb_expected_len(const uint8_t *req, size_t req_len)
{
    if (!req || req_len < 8) return 0;
    switch (req[1]) {
    case M2L_MB_FC_READ_HOLDING:
    case M2L_MB_FC_READ_INPUT: {
        if (req_len != 8) return 0;
        uint16_t qty = (uint16_t)((req[4] << 8) | req[5]);
        return 5u + 2u * qty;
    }
    case M2L_MB_FC_WRITE_SINGLE:
        return req_len == 8 ? 8 : 0;
    case M2L_MB_FC_WRITE_MULTI:
        return req_len >= 9 ? 8 : 0;
    default:
        return 0;
    }
}

int m2l_mb_parse_response(const uint8_t *req, size_t req_len,
                          const uint8_t *rsp, size_t rsp_len,
                          uint8_t *exception, const uint8_t **data, size_t *data_len)
{
    if (exception) *exception = 0;
    if (data) *data = NULL;
    if (data_len) *data_len = 0;
    if (!req || !rsp || req_len < 8) return M2L_MB_ERR_ARG;
    if (rsp_len < 5) return M2L_MB_ERR_SHORT;

    uint16_t crc = m2l_crc16_modbus(rsp, rsp_len - 2);
    if (rsp[rsp_len - 2] != (uint8_t)(crc & 0xFF) || rsp[rsp_len - 1] != (uint8_t)(crc >> 8))
        return M2L_MB_ERR_CRC;
    if (rsp[0] != req[0]) return M2L_MB_ERR_ADDR;

    if (rsp[1] == (uint8_t)(req[1] | 0x80)) {
        if (rsp_len != 5) return M2L_MB_ERR_LEN;
        if (exception) *exception = rsp[2];
        return M2L_MB_EXCEPTION;
    }
    if (rsp[1] != req[1]) return M2L_MB_ERR_FUNC;

    switch (req[1]) {
    case M2L_MB_FC_READ_HOLDING:
    case M2L_MB_FC_READ_INPUT: {
        size_t qty = (size_t)((req[4] << 8) | req[5]);
        if (rsp[2] != (uint8_t)(2 * qty) || rsp_len != 5 + 2 * qty) return M2L_MB_ERR_LEN;
        if (data) *data = &rsp[3];
        if (data_len) *data_len = 2 * qty;
        return M2L_MB_OK;
    }
    case M2L_MB_FC_WRITE_SINGLE:
    case M2L_MB_FC_WRITE_MULTI:
        if (rsp_len != 8 || memcmp(&rsp[2], &req[2], 4) != 0) return M2L_MB_ERR_LEN;
        return M2L_MB_OK;
    default:
        return M2L_MB_ERR_FUNC;
    }
}
