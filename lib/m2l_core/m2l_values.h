#ifndef M2L_VALUES_H
#define M2L_VALUES_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Register typing and scaling. The generated header (tools/gen_config.py) instantiates
 * these structures from config/devices.yaml; the gateway uses them to turn raw register
 * bytes into engineering values. */

#define M2L_REG_U16 0
#define M2L_REG_S16 1
#define M2L_REG_U32 2
#define M2L_REG_S32 3
#define M2L_REG_F32 4

typedef struct {
    const char *name;
    const char *unit;
    uint8_t offset;        /* register offset relative to the device start address */
    uint8_t type;          /* M2L_REG_* */
    uint8_t word_order_le; /* 32-bit types: 1 = low word first */
    double  scale;
    double  bias;
} m2l_reg_t;

typedef struct {
    const char *name;
    uint8_t  slave;
    uint8_t  func;
    uint16_t start;
    uint8_t  qty;
    uint16_t interval_s;
    uint8_t  reg_count;
    const m2l_reg_t *regs;
} m2l_device_t;

uint8_t m2l_reg_width(uint8_t type);
/* data = raw register bytes (big-endian, as on the Modbus wire), qty = registers in `data`.
 * Returns 0 and sets *out = raw * scale + bias; -1 if the register falls outside `data`; -2 if the result is not a
 * finite number (a NaN/Inf float register or an overflowing scale): such values must not be published.
 * Assumptions: IEEE-754 binary32 for F32 registers (checked at compile time), any host endianness (the 32-bit value is
 * assembled arithmetically before the bit pattern is reinterpreted). */
int m2l_reg_decode(const m2l_reg_t *r, const uint8_t *data, uint8_t qty, double *out);
const char *m2l_status_str(uint8_t status);

M2L_END_C
#endif
