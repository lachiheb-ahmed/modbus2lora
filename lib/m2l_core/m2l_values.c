#include "m2l_values.h"
#include <string.h>
#include <float.h>

typedef char m2l_static_assert_float32[(sizeof(float) == 4 && FLT_MANT_DIG == 24) ? 1 : -1];

uint8_t m2l_reg_width(uint8_t type)
{
    return (type == M2L_REG_U32 || type == M2L_REG_S32 || type == M2L_REG_F32) ? 2 : 1;
}

static uint16_t word_at(const uint8_t *d, unsigned idx) { return (uint16_t)((d[2 * idx] << 8) | d[2 * idx + 1]); }

int m2l_reg_decode(const m2l_reg_t *r, const uint8_t *data, uint8_t qty, double *out)
{
    if (!r || !data || !out) return -1;
    uint8_t w = m2l_reg_width(r->type);
    if ((unsigned)r->offset + w > qty) return -1;
    double raw;
    if (w == 1) {
        uint16_t v = word_at(data, r->offset);
        raw = (r->type == M2L_REG_S16) ? (double)(int16_t)v : (double)v;
    } else {
        uint16_t w0 = word_at(data, r->offset), w1 = word_at(data, (unsigned)r->offset + 1u);
        uint32_t u = r->word_order_le ? (((uint32_t)w1 << 16) | w0) : (((uint32_t)w0 << 16) | w1);
        if (r->type == M2L_REG_F32) {
            float f;
            memcpy(&f, &u, sizeof f);
            raw = (double)f;
        } else if (r->type == M2L_REG_S32) {
            raw = (double)(int32_t)u;
        } else {
            raw = (double)u;
        }
    }
    double v = raw * r->scale + r->bias;
    if (!(v - v == 0.0)) return -2; /* NaN or +-Inf (v - v is NaN for both) */
    *out = v;
    return 0;
}

const char *m2l_status_str(uint8_t s)
{
    switch (s) {
    case 0x00: return "ok";
    case 0x01: return "illegal_function";
    case 0x02: return "illegal_data_address";
    case 0x03: return "illegal_data_value";
    case 0x04: return "slave_device_failure";
    case 0x05: return "acknowledge";
    case 0x06: return "slave_busy";
    case 0x08: return "memory_parity_error";
    case 0x0A: return "gateway_path_unavailable";
    case 0x0B: return "gateway_target_failed";
    case 0xF0: return "timeout";
    case 0xF1: return "crc_error";
    case 0xF2: return "invalid_response";
    default:   return (s >= 0x01 && s <= 0xEF) ? "modbus_exception" : "unknown";
    }
}
