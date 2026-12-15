#ifndef M2L_FRAME_H
#define M2L_FRAME_H
#include "m2l_common.h"
M2L_BEGIN_C

/* M2L v1 over-the-air frame (all multi-byte header fields little-endian):
 *   0      SOF 0xA5
 *   1      ver(4) | type(4)
 *   2..3   node id
 *   4..5   sequence number
 *   6      flags
 *   7      payload length
 *   8..    payload
 *   ..     CRC-16/CCITT-FALSE over bytes 1..end-of-payload (LE)
 * See docs/PROTOCOL.md. */

#define M2L_SOF          0xA5
/* Versions: 1 = plaintext (legacy), 2 = secure session (AES-CCM, see m2l_secure.h and docs/PROTOCOL.md).
 * Receivers accept [MIN, MAX]; frames outside that range are counted as bad headers and dropped. */
#define M2L_VERSION      1
#define M2L_VERSION_MIN  1
#define M2L_VERSION_MAX  2
#define M2L_HDR_LEN      8
#define M2L_CRC_LEN      2
#define M2L_MAX_PAYLOAD  200
#define M2L_MAX_FRAME    (M2L_HDR_LEN + M2L_MAX_PAYLOAD + M2L_CRC_LEN)

#define M2L_TYPE_DATA       0
#define M2L_TYPE_ACK        1
#define M2L_TYPE_HEARTBEAT  2
#define M2L_TYPE_JOIN_REQ   3   /* v2 only: node -> gateway, authenticated, not encrypted */
#define M2L_TYPE_JOIN_ACC   4   /* v2 only: gateway -> node */

#define M2L_FLAG_ACK_REQ  0x01
#define M2L_FLAG_RETRY    0x02

/* Record status codes: 0 = OK; 0x01..0xEF = the Modbus exception code returned by the slave, verbatim (any
 * structurally valid code, including ones this software does not name); 0xF0..0xF2 = local/transport errors. */
#define M2L_ST_OK       0x00
#define M2L_ST_TIMEOUT  0xF0
#define M2L_ST_CRC      0xF1
#define M2L_ST_INVALID  0xF2

typedef struct {
    uint8_t  ver;      /* 0 on encode means M2L_VERSION; set by the decoder on receive */
    uint8_t  type;
    uint16_t node;
    uint16_t seq;
    uint8_t  flags;
    uint8_t  len;
    uint8_t  payload[M2L_MAX_PAYLOAD];
} m2l_frame_t;

/* Returns encoded length, or 0 on error (payload too long / buffer too small). */
size_t m2l_frame_encode(const m2l_frame_t *f, uint8_t *out, size_t cap);

typedef struct {
    uint32_t frames;
    uint32_t crc_errors;
    uint32_t bad_headers;
} m2l_rx_stats_t;

/* Byte-stream decoder with automatic resynchronisation (garbage, truncated or corrupted frames). */
typedef struct {
    uint8_t  buf[M2L_MAX_FRAME];
    uint16_t pos;
    m2l_rx_stats_t stats;
} m2l_rx_t;

void m2l_rx_init(m2l_rx_t *rx);
/* Feed one byte. Returns 1 when *out holds a complete, CRC-valid frame; 0 otherwise. */
int  m2l_rx_feed(m2l_rx_t *rx, uint8_t byte, m2l_frame_t *out);

/* ---- DATA payload: [count u8] then `count` records ----
 * record = slave u8, func u8, start u16 LE, qty u8, status u8, [qty*2 raw register bytes (BE) if status==0] */
typedef struct {
    uint8_t  slave;
    uint8_t  func;
    uint16_t start;
    uint8_t  qty;
    uint8_t  status;
    const uint8_t *data; /* NULL unless status == 0 */
} m2l_record_t;

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
} m2l_pb_t;

void   m2l_pb_init(m2l_pb_t *pb, uint8_t *buf, size_t cap);
/* Returns 0 on success, -1 if the record does not fit (builder unchanged). */
int    m2l_pb_add(m2l_pb_t *pb, uint8_t slave, uint8_t func, uint16_t start,
                  uint8_t qty, uint8_t status, const uint8_t *data);
size_t m2l_pb_size(const m2l_pb_t *pb);
size_t m2l_record_size(uint8_t qty, uint8_t status);

typedef struct {
    const uint8_t *p;
    size_t   len;
    size_t   pos;
    uint8_t  remaining;
} m2l_pit_t;

/* Returns 0 on success, -1 if the payload is malformed. */
int m2l_pit_init(m2l_pit_t *it, const uint8_t *payload, size_t len);
/* Returns 1 with *rec filled, 0 at the end, -1 if malformed. */
int m2l_pit_next(m2l_pit_t *it, m2l_record_t *rec);

/* ---- Frame validation (type-specific rules, applied after CRC) ----
 * Rules: node 1..0xFFFE; flags only from M2L_FLAGS_MASK; ACK = empty, no flags;
 * HEARTBEAT = exactly M2L_HB_LEN bytes, no flags; DATA = >= 1 record, every record well-formed
 * (func 0x03/0x04, qty 1..125, status in the defined set), no trailing bytes. */
#define M2L_FLAGS_MASK  (M2L_FLAG_ACK_REQ | M2L_FLAG_RETRY)

#define M2L_VAL_OK          0
#define M2L_VAL_BAD_NODE   (-1)
#define M2L_VAL_BAD_TYPE   (-2)
#define M2L_VAL_BAD_FLAGS  (-3)
#define M2L_VAL_BAD_LEN    (-4)
#define M2L_VAL_BAD_PAYLOAD (-5)
#define M2L_VAL_BAD_VERSION (-6)

#define M2L_JOIN_LEN  16   /* nonce(8) + truncated CMAC tag(8) */

int m2l_status_valid(uint8_t status);
int m2l_frame_validate(const m2l_frame_t *f);
/* 1 when `f` is a well-formed ACK for exactly (node, seq): full validation, then type, node and seq. */
int m2l_ack_matches(const m2l_frame_t *f, uint16_t node, uint16_t seq);

/* ---- HEARTBEAT payload (10 bytes) ---- */
#define M2L_HB_LEN 10
typedef struct {
    uint32_t uptime_s;
    uint16_t tx_frames;
    uint16_t mb_errors;
    uint8_t  fw_major;
    uint8_t  fw_minor;
} m2l_heartbeat_t;
size_t m2l_hb_encode(const m2l_heartbeat_t *hb, uint8_t *out, size_t cap);
int    m2l_hb_decode(const uint8_t *p, size_t len, m2l_heartbeat_t *hb);

/* ---- Diagnostic HEARTBEAT payload (22 bytes): the 10 bytes above, then
 *      regmap_hash u32 | missed_polls u16 | tx_drops u16 | reset_reason u8 | radio_faults u8 | queue_hw u8 | wd_stalls u8
 * A HEARTBEAT is valid with either length; receivers key on the length. reset_reason: 0 other/power, 1 watchdog. */
#define M2L_HB2_LEN 22
typedef struct {
    m2l_heartbeat_t base;
    uint32_t regmap_hash;
    uint16_t missed_polls;
    uint16_t tx_drops;
    uint8_t  reset_reason;
    uint8_t  radio_faults;
    uint8_t  queue_hw;
    uint8_t  wd_stalls;
} m2l_heartbeat2_t;
size_t m2l_hb2_encode(const m2l_heartbeat2_t *hb, uint8_t *out, size_t cap);
int    m2l_hb2_decode(const uint8_t *p, size_t len, m2l_heartbeat2_t *hb);

M2L_END_C
#endif
