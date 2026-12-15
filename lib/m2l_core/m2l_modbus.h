#ifndef M2L_MODBUS_H
#define M2L_MODBUS_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Transport-agnostic Modbus RTU master helpers: frame building and response validation.
 * No I/O, no dynamic allocation: runs on the MCU and on the host (unit tests). */

#define M2L_MB_FC_READ_HOLDING 0x03
#define M2L_MB_FC_READ_INPUT   0x04
#define M2L_MB_FC_WRITE_SINGLE 0x06
#define M2L_MB_FC_WRITE_MULTI  0x10
#define M2L_MB_MAX_READ_QTY    125
#define M2L_MB_MAX_WRITE_QTY   123

#define M2L_MB_OK            0
#define M2L_MB_EXCEPTION     1   /* slave answered with an exception (code in *exception) */
#define M2L_MB_ERR_ARG      (-1)
#define M2L_MB_ERR_SHORT    (-2)
#define M2L_MB_ERR_CRC      (-3)
#define M2L_MB_ERR_ADDR     (-4)
#define M2L_MB_ERR_FUNC     (-5)
#define M2L_MB_ERR_LEN      (-6)

/* Each builder returns the full frame length (CRC included) or 0 on invalid arguments. */
size_t m2l_mb_build_read(uint8_t *buf, size_t cap, uint8_t slave, uint8_t func,
                         uint16_t start, uint16_t qty);
size_t m2l_mb_build_write_single(uint8_t *buf, size_t cap, uint8_t slave,
                                 uint16_t addr, uint16_t value);
size_t m2l_mb_build_write_multi(uint8_t *buf, size_t cap, uint8_t slave, uint16_t start,
                                const uint16_t *values, uint16_t qty);

/* Length of the normal (non-exception) response expected for a request; 0 if unsupported. */
size_t m2l_mb_expected_len(const uint8_t *req, size_t req_len);

/* Validates a response against its request (CRC, address, function, byte count).
 * Returns M2L_MB_OK, M2L_MB_EXCEPTION or a negative M2L_MB_ERR_*.
 * For reads, *data points inside rsp at the register bytes (big-endian) and *data_len is set. */
int m2l_mb_parse_response(const uint8_t *req, size_t req_len,
                          const uint8_t *rsp, size_t rsp_len,
                          uint8_t *exception, const uint8_t **data, size_t *data_len);
M2L_END_C
#endif
