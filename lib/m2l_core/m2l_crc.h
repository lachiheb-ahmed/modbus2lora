#ifndef M2L_CRC_H
#define M2L_CRC_H
#include "m2l_common.h"
M2L_BEGIN_C
/* CRC-16/MODBUS: poly 0xA001 (reflected), init 0xFFFF. Check("123456789") = 0x4B37 */
uint16_t m2l_crc16_modbus(const uint8_t *data, size_t len);
/* CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF. Check("123456789") = 0x29B1 */
uint16_t m2l_crc16_ccitt(const uint8_t *data, size_t len);
M2L_END_C
#endif
