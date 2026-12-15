#include "m2l_frame.h"
#include "m2l_crc.h"
#include <string.h>

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t get_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

size_t m2l_frame_encode(const m2l_frame_t *f, uint8_t *out, size_t cap)
{
    if (!f || !out || f->len > M2L_MAX_PAYLOAD) return 0;
    uint8_t ver = f->ver ? f->ver : M2L_VERSION;
    if (ver < M2L_VERSION_MIN || ver > M2L_VERSION_MAX || f->type > 0x0F) return 0;
    size_t total = (size_t)M2L_HDR_LEN + f->len + M2L_CRC_LEN;
    if (cap < total) return 0;
    out[0] = M2L_SOF;
    out[1] = (uint8_t)((ver << 4) | (f->type & 0x0F));
    put_le16(&out[2], f->node);
    put_le16(&out[4], f->seq);
    out[6] = f->flags;
    out[7] = f->len;
    if (f->len) memcpy(&out[M2L_HDR_LEN], f->payload, f->len);
    put_le16(&out[M2L_HDR_LEN + f->len], m2l_crc16_ccitt(&out[1], 7u + f->len));
    return total;
}

void m2l_rx_init(m2l_rx_t *rx) { memset(rx, 0, sizeof(*rx)); }

static void rx_drop(m2l_rx_t *rx, size_t n)
{
    if (n >= rx->pos) { rx->pos = 0; return; }
    memmove(rx->buf, rx->buf + n, rx->pos - n);
    rx->pos = (uint16_t)(rx->pos - n);
}

static int rx_process(m2l_rx_t *rx, m2l_frame_t *out)
{
    for (;;) {
        if (rx->pos == 0) return 0;
        if (rx->buf[0] != M2L_SOF) { rx_drop(rx, 1); continue; }
        if (rx->pos < M2L_HDR_LEN) return 0;

        uint8_t len = rx->buf[7];
        uint8_t ver = (uint8_t)(rx->buf[1] >> 4);
        if (ver < M2L_VERSION_MIN || ver > M2L_VERSION_MAX || len > M2L_MAX_PAYLOAD) {
            rx->stats.bad_headers++;
            rx_drop(rx, 1);
            continue;
        }
        size_t total = (size_t)M2L_HDR_LEN + len + M2L_CRC_LEN;
        if (rx->pos < total) return 0;

        uint16_t calc = m2l_crc16_ccitt(&rx->buf[1], 7u + len);
        uint16_t got = get_le16(&rx->buf[M2L_HDR_LEN + len]);
        if (calc != got) {
            rx->stats.crc_errors++;
            rx_drop(rx, 1); /* the SOF may have been noise: rescan what we already hold */
            continue;
        }
        out->ver = ver;
        out->type = rx->buf[1] & 0x0F;
        out->node = get_le16(&rx->buf[2]);
        out->seq = get_le16(&rx->buf[4]);
        out->flags = rx->buf[6];
        out->len = len;
        if (len) memcpy(out->payload, &rx->buf[M2L_HDR_LEN], len);
        rx_drop(rx, total);
        rx->stats.frames++;
        return 1;
    }
}

int m2l_rx_feed(m2l_rx_t *rx, uint8_t byte, m2l_frame_t *out)
{
    if (rx->pos >= sizeof(rx->buf)) rx_drop(rx, 1);
    rx->buf[rx->pos++] = byte;
    return rx_process(rx, out);
}

/* ---- payload builder / iterator ---- */

size_t m2l_record_size(uint8_t qty, uint8_t status)
{
    return 6u + (status == M2L_ST_OK ? 2u * qty : 0u);
}

void m2l_pb_init(m2l_pb_t *pb, uint8_t *buf, size_t cap)
{
    pb->buf = buf;
    pb->cap = cap;
    pb->len = 1;
    if (cap) buf[0] = 0;
}

int m2l_pb_add(m2l_pb_t *pb, uint8_t slave, uint8_t func, uint16_t start,
               uint8_t qty, uint8_t status, const uint8_t *data)
{
    size_t rs = m2l_record_size(qty, status);
    if (pb->cap < 1 || pb->buf[0] == 0xFF || pb->len + rs > pb->cap) return -1;
    if (status == M2L_ST_OK && !data && qty) return -1;
    uint8_t *p = pb->buf + pb->len;
    p[0] = slave;
    p[1] = func;
    put_le16(&p[2], start);
    p[4] = qty;
    p[5] = status;
    if (status == M2L_ST_OK && qty) memcpy(&p[6], data, 2u * qty);
    pb->len += rs;
    pb->buf[0]++;
    return 0;
}

size_t m2l_pb_size(const m2l_pb_t *pb) { return pb->len; }

int m2l_pit_init(m2l_pit_t *it, const uint8_t *payload, size_t len)
{
    if (!payload || len < 1) return -1;
    it->p = payload;
    it->len = len;
    it->pos = 1;
    it->remaining = payload[0];
    return 0;
}

int m2l_pit_next(m2l_pit_t *it, m2l_record_t *rec)
{
    if (it->remaining == 0) return it->pos == it->len ? 0 : -1;
    if (it->pos + 6 > it->len) return -1;
    const uint8_t *p = it->p + it->pos;
    rec->slave = p[0];
    rec->func = p[1];
    rec->start = get_le16(&p[2]);
    rec->qty = p[4];
    rec->status = p[5];
    size_t rs = m2l_record_size(rec->qty, rec->status);
    if (it->pos + rs > it->len) return -1;
    rec->data = (rec->status == M2L_ST_OK) ? p + 6 : NULL;
    it->pos += rs;
    it->remaining--;
    return 1;
}

/* ---- heartbeat ---- */

size_t m2l_hb_encode(const m2l_heartbeat_t *hb, uint8_t *out, size_t cap)
{
    if (!hb || !out || cap < M2L_HB_LEN) return 0;
    out[0] = (uint8_t)hb->uptime_s;
    out[1] = (uint8_t)(hb->uptime_s >> 8);
    out[2] = (uint8_t)(hb->uptime_s >> 16);
    out[3] = (uint8_t)(hb->uptime_s >> 24);
    put_le16(&out[4], hb->tx_frames);
    put_le16(&out[6], hb->mb_errors);
    out[8] = hb->fw_major;
    out[9] = hb->fw_minor;
    return M2L_HB_LEN;
}

int m2l_hb_decode(const uint8_t *p, size_t len, m2l_heartbeat_t *hb)
{
    if (!p || !hb || len != M2L_HB_LEN) return -1;
    hb->uptime_s = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    hb->tx_frames = get_le16(&p[4]);
    hb->mb_errors = get_le16(&p[6]);
    hb->fw_major = p[8];
    hb->fw_minor = p[9];
    return 0;
}

/* ---- validation ---- */

int m2l_status_valid(uint8_t s)
{
    return s <= 0xEF || s == M2L_ST_TIMEOUT || s == M2L_ST_CRC || s == M2L_ST_INVALID;
}

int m2l_frame_validate(const m2l_frame_t *f)
{
    if (!f) return M2L_VAL_BAD_PAYLOAD;
    uint8_t ver = f->ver ? f->ver : M2L_VERSION;
    if (ver < M2L_VERSION_MIN || ver > M2L_VERSION_MAX) return M2L_VAL_BAD_VERSION;
    if (f->len > M2L_MAX_PAYLOAD) return M2L_VAL_BAD_LEN;
    if (f->node == 0 || f->node == 0xFFFF) return M2L_VAL_BAD_NODE;
    if (f->flags & (uint8_t)~M2L_FLAGS_MASK) return M2L_VAL_BAD_FLAGS;
    switch (f->type) {
    case M2L_TYPE_JOIN_REQ:
    case M2L_TYPE_JOIN_ACC:
        if (ver != 2) return M2L_VAL_BAD_TYPE;           /* join exists only in the secure protocol */
        if (f->len != M2L_JOIN_LEN) return M2L_VAL_BAD_LEN;
        return f->flags ? M2L_VAL_BAD_FLAGS : M2L_VAL_OK;
    case M2L_TYPE_ACK:
        if (f->len != 0) return M2L_VAL_BAD_LEN;
        if (f->flags) return M2L_VAL_BAD_FLAGS;
        return M2L_VAL_OK;
    case M2L_TYPE_HEARTBEAT:
        if (f->len != M2L_HB_LEN && f->len != M2L_HB2_LEN) return M2L_VAL_BAD_LEN;
        if (f->flags) return M2L_VAL_BAD_FLAGS;
        return M2L_VAL_OK;
    case M2L_TYPE_DATA: {
        m2l_pit_t it;
        m2l_record_t r;
        int rc;
        if (f->len < 1 || m2l_pit_init(&it, f->payload, f->len) != 0 || f->payload[0] == 0)
            return M2L_VAL_BAD_PAYLOAD;
        while ((rc = m2l_pit_next(&it, &r)) == 1) {
            if ((r.func != 0x03 && r.func != 0x04) || r.qty < 1 || r.qty > 125 || !m2l_status_valid(r.status))
                return M2L_VAL_BAD_PAYLOAD;
        }
        return rc == 0 ? M2L_VAL_OK : M2L_VAL_BAD_PAYLOAD;
    }
    default:
        return M2L_VAL_BAD_TYPE;
    }
}

int m2l_ack_matches(const m2l_frame_t *f, uint16_t node, uint16_t seq)
{
    return f && f->type == M2L_TYPE_ACK && f->node == node && f->seq == seq && m2l_frame_validate(f) == M2L_VAL_OK;
}

size_t m2l_hb2_encode(const m2l_heartbeat2_t *hb, uint8_t *out, size_t cap)
{
    if (!hb || !out || cap < M2L_HB2_LEN) return 0;
    m2l_hb_encode(&hb->base, out, cap);
    for (int i = 0; i < 4; i++) out[10 + i] = (uint8_t)(hb->regmap_hash >> (8 * i));
    put_le16(&out[14], hb->missed_polls);
    put_le16(&out[16], hb->tx_drops);
    out[18] = hb->reset_reason;
    out[19] = hb->radio_faults;
    out[20] = hb->queue_hw;
    out[21] = hb->wd_stalls;
    return M2L_HB2_LEN;
}

int m2l_hb2_decode(const uint8_t *p, size_t len, m2l_heartbeat2_t *hb)
{
    if (!p || !hb || len != M2L_HB2_LEN) return -1;
    if (m2l_hb_decode(p, M2L_HB_LEN, &hb->base) != 0) return -1;
    hb->regmap_hash = (uint32_t)p[10] | ((uint32_t)p[11] << 8) | ((uint32_t)p[12] << 16) | ((uint32_t)p[13] << 24);
    hb->missed_polls = get_le16(&p[14]);
    hb->tx_drops = get_le16(&p[16]);
    hb->reset_reason = p[18];
    hb->radio_faults = p[19];
    hb->queue_hw = p[20];
    hb->wd_stalls = p[21];
    return 0;
}
