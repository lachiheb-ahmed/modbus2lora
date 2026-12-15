#ifndef M2L_SECURE_H
#define M2L_SECURE_H
#include "m2l_common.h"
#include "m2l_frame.h"
#include "m2l_aes.h"
M2L_BEGIN_C

/* M2L v2: authenticated + encrypted frames inside per-session keys. See docs/PROTOCOL.md (Security).
 *
 *  - Each node owns a 128-bit root key K (provisioned out of band, never sent on air).
 *  - JOIN: the node sends JOIN_REQ(node, nn) tagged with CMAC_K; the gateway answers JOIN_ACC(gn) tagged over (nn, gn).
 *    Both derive the session key  SK = CMAC_K("SKEY" | node | nn | gn). nn is chosen by the node, gn by the gateway
 *    (hardware RNG), so every session key is fresh even if the node reboots or the gateway restarts.
 *  - DATA / HEARTBEAT / ACK are AES-CCM sealed with SK: payload = ctr(4, LE) | ciphertext | tag(8). The header (7 bytes
 *    after SOF) is authenticated as AAD. Nonce = dir | node | type | ctr | 0 x 5. ctr is strictly increasing per
 *    direction; the receiver accepts only ctr > highest accepted, so captured frames cannot be replayed, and frames of
 *    an older session cannot authenticate under the current session key.
 *  - No persistent storage is needed: a restart on either side simply triggers a new JOIN. */

#define M2L_SEC_KEY_LEN    16
#define M2L_SEC_NONCE_LEN  8
#define M2L_SEC_TAG_LEN    8
#define M2L_SEC_OVERHEAD   12                         /* ctr(4) + tag(8) */
#define M2L_SEC_MAX_PLAIN  (M2L_MAX_PAYLOAD - M2L_SEC_OVERHEAD)

#define M2L_DIR_UP    0   /* node -> gateway */
#define M2L_DIR_DOWN  1   /* gateway -> node */

#define M2L_SEC_OK            0
#define M2L_SEC_ERR_ARG      (-1)
#define M2L_SEC_ERR_VERSION  (-2)   /* not a v2 frame / wrong type for this operation */
#define M2L_SEC_ERR_LEN      (-3)
#define M2L_SEC_ERR_AUTH     (-4)   /* tag mismatch: forged, corrupted, wrong key or other session */
#define M2L_SEC_ERR_REPLAY   (-5)   /* authentic but counter not newer than the last accepted one */
#define M2L_SEC_ERR_EXHAUSTED (-6)  /* tx counter used up: JOIN again */
#define M2L_SEC_ERR_STATE    (-7)   /* no active session */

typedef struct {
    m2l_aes128_t k;        /* session key schedule */
    uint32_t tx_ctr;       /* next counter to send with */
    uint32_t rx_max;       /* highest counter accepted */
    uint8_t  rx_any;       /* at least one authentic frame accepted in this session */
    uint8_t  active;
} m2l_session_t;

void m2l_session_clear(m2l_session_t *s);
void m2l_session_derive(m2l_session_t *s, const uint8_t key[16], uint16_t node,
                        const uint8_t nn[8], const uint8_t gn[8]);

/* Seals a plaintext DATA / HEARTBEAT / ACK frame into a v2 frame (consumes one tx counter). */
int m2l_sec_seal(m2l_session_t *s, uint8_t dir, const m2l_frame_t *plain, m2l_frame_t *out);
/* Authenticates, checks replay, decrypts. Session state changes only when the frame is authentic AND fresh. */
int m2l_sec_open(m2l_session_t *s, uint8_t dir, const m2l_frame_t *in, m2l_frame_t *plain);

/* Join handshake helpers (seq is echoed in JOIN_ACC so the node's ARQ can match it). */
int m2l_join_make_req(const uint8_t key[16], uint16_t node, uint16_t seq, const uint8_t nn[8], m2l_frame_t *out);
int m2l_join_check_req(const uint8_t key[16], const m2l_frame_t *in, uint8_t nn_out[8]);
int m2l_join_make_acc(const uint8_t key[16], uint16_t node, uint16_t seq, const uint8_t nn[8],
                      const uint8_t gn[8], m2l_frame_t *out);
int m2l_join_check_acc(const uint8_t key[16], const m2l_frame_t *in, const uint8_t nn[8], uint8_t gn_out[8]);

/* ---------------------------------------------------------------- gateway session table */
#ifndef M2L_GW_SESSIONS
#define M2L_GW_SESSIONS 16          /* override with -DM2L_GW_SESSIONS=n (see docs) */
#endif
#define M2L_SESSION_IDLE_MS 86400000UL /* an idle session expires after 24 h and must JOIN again */

typedef struct {
    uint16_t node;
    uint8_t  used;
    uint8_t  has_pending;
    uint32_t last_seen;
    m2l_session_t active;
    m2l_session_t pending;
} m2l_gw_entry_t;

typedef struct {
    m2l_gw_entry_t e[M2L_GW_SESSIONS];
    uint32_t joins, promoted, auth_failures, replays, evictions, expired;
} m2l_gwsess_t;

void m2l_gws_init(m2l_gwsess_t *g);
/* Handles a verified JOIN_REQ: creates/replaces the node's PENDING session (the active one keeps working until the
 * node proves it holds the new key, so a replayed JOIN_REQ cannot knock a healthy node off the air) and builds the
 * JOIN_ACC. gn: 8 fresh random bytes. Returns M2L_SEC_OK or an error. */
int  m2l_gws_join(m2l_gwsess_t *g, const uint8_t key[16], const m2l_frame_t *req, const uint8_t gn[8],
                  uint32_t now_ms, m2l_frame_t *acc_out);
/* Opens an uplink frame: tries the active session, then the pending one (promoting it on success). */
int  m2l_gws_open(m2l_gwsess_t *g, uint32_t now_ms, const m2l_frame_t *in, m2l_frame_t *plain);
/* Seals a downlink ACK for (node, seq) with the node's active session. */
int  m2l_gws_seal_ack(m2l_gwsess_t *g, uint16_t node, uint16_t seq, m2l_frame_t *out);

M2L_END_C
#endif
