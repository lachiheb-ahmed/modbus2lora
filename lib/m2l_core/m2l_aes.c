#include "m2l_aes.h"
#include <string.h>

static const uint8_t SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};

static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x >> 7) * 0x1b)); }

void m2l_aes128_init(m2l_aes128_t *a, const uint8_t key[16])
{
    memcpy(a->rk, key, 16);
    uint8_t rcon = 1;
    for (unsigned i = 16; i < 176; i += 4) {
        uint8_t t[4] = {a->rk[i - 4], a->rk[i - 3], a->rk[i - 2], a->rk[i - 1]};
        if (i % 16 == 0) {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(SBOX[t[1]] ^ rcon);
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[tmp];
            rcon = xtime(rcon);
        }
        for (unsigned j = 0; j < 4; j++) a->rk[i + j] = (uint8_t)(a->rk[i - 16 + j] ^ t[j]);
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk) { for (unsigned i = 0; i < 16; i++) s[i] ^= rk[i]; }

void m2l_aes128_encrypt(const m2l_aes128_t *a, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16], t[16];
    for (unsigned i = 0; i < 16; i++) s[i] = in[i];
    add_round_key(s, a->rk);
    for (unsigned round = 1; round <= 10; round++) {
        for (unsigned i = 0; i < 16; i++) s[i] = SBOX[s[i]];                          /* SubBytes */
        for (unsigned c = 0; c < 4; c++)                                              /* ShiftRows (column-major state) */
            for (unsigned r = 0; r < 4; r++) t[r + 4 * c] = s[r + 4 * ((c + r) % 4)];
        if (round != 10) {                                                            /* MixColumns */
            for (unsigned c = 0; c < 4; c++) {
                uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                uint8_t all = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[4 * c]     = (uint8_t)(a0 ^ all ^ xtime((uint8_t)(a0 ^ a1)));
                s[4 * c + 1] = (uint8_t)(a1 ^ all ^ xtime((uint8_t)(a1 ^ a2)));
                s[4 * c + 2] = (uint8_t)(a2 ^ all ^ xtime((uint8_t)(a2 ^ a3)));
                s[4 * c + 3] = (uint8_t)(a3 ^ all ^ xtime((uint8_t)(a3 ^ a0)));
            }
        } else {
            for (unsigned i = 0; i < 16; i++) s[i] = t[i];
        }
        add_round_key(s, a->rk + 16 * round);
    }
    for (unsigned i = 0; i < 16; i++) out[i] = s[i];
}

int m2l_ct_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

/* ---------------------------------------------------------------- CMAC */
static void dbl(const uint8_t in[16], uint8_t out[16])
{
    uint8_t carry = (uint8_t)(in[0] >> 7);
    for (unsigned i = 0; i < 15; i++) out[i] = (uint8_t)((in[i] << 1) | (in[i + 1] >> 7));
    out[15] = (uint8_t)((in[15] << 1) ^ (carry ? 0x87 : 0x00));
}

void m2l_cmac(const m2l_aes128_t *a, const uint8_t *msg, size_t len, uint8_t out[16])
{
    uint8_t zero[16] = {0}, l[16], k1[16], k2[16], x[16] = {0}, blk[16];
    m2l_aes128_encrypt(a, zero, l);
    dbl(l, k1);
    dbl(k1, k2);
    size_t n = (len + 15) / 16;
    int complete = (len != 0 && len % 16 == 0);
    if (n == 0) n = 1;
    for (size_t i = 0; i + 1 < n; i++) {
        for (unsigned j = 0; j < 16; j++) x[j] ^= msg[16 * i + j];
        m2l_aes128_encrypt(a, x, x);
    }
    size_t rem = len - 16 * (n - 1);
    memset(blk, 0, 16);
    if (rem) memcpy(blk, msg + 16 * (n - 1), rem);
    if (complete) { for (unsigned j = 0; j < 16; j++) blk[j] ^= k1[j]; }
    else { blk[rem] = 0x80; for (unsigned j = 0; j < 16; j++) blk[j] ^= k2[j]; }
    for (unsigned j = 0; j < 16; j++) x[j] ^= blk[j];
    m2l_aes128_encrypt(a, x, out);
}

/* ---------------------------------------------------------------- CCM (L = 2, M = 8) */
static void ccm_mac(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                    const uint8_t *msg, size_t msg_len, uint8_t t[8])
{
    uint8_t b[16], x[16];
    b[0] = (uint8_t)((aad_len ? 0x40 : 0x00) | (((M2L_CCM_TAG_LEN - 2) / 2) << 3) | 1);
    memcpy(&b[1], nonce, 13);
    b[14] = (uint8_t)(msg_len >> 8);
    b[15] = (uint8_t)msg_len;
    m2l_aes128_encrypt(a, b, x);
    if (aad_len) {
        uint8_t blk[16];
        size_t pos = 0, used = 2;
        blk[0] = (uint8_t)(aad_len >> 8);
        blk[1] = (uint8_t)aad_len;
        while (pos < aad_len || used > 0) {
            size_t take = aad_len - pos < 16 - used ? aad_len - pos : 16 - used;
            memset(blk + used, 0, 16 - used);
            if (take) memcpy(blk + used, aad + pos, take);
            for (unsigned j = 0; j < 16; j++) x[j] ^= blk[j];
            m2l_aes128_encrypt(a, x, x);
            pos += take;
            used = 0;
            if (pos >= aad_len) break;
        }
    }
    for (size_t pos = 0; pos < msg_len; pos += 16) {
        size_t take = msg_len - pos < 16 ? msg_len - pos : 16;
        for (size_t j = 0; j < take; j++) x[j] ^= msg[pos + j];
        m2l_aes128_encrypt(a, x, x);
    }
    memcpy(t, x, 8);
}

static void ccm_ctr(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *in, size_t len, uint8_t *out, uint8_t s0[16])
{
    uint8_t ctr[16], ks[16];
    ctr[0] = 1; /* L - 1 */
    memcpy(&ctr[1], nonce, 13);
    ctr[14] = 0; ctr[15] = 0;
    m2l_aes128_encrypt(a, ctr, s0);
    for (size_t pos = 0, i = 1; pos < len; pos += 16, i++) {
        ctr[14] = (uint8_t)(i >> 8);
        ctr[15] = (uint8_t)i;
        m2l_aes128_encrypt(a, ctr, ks);
        size_t take = len - pos < 16 ? len - pos : 16;
        for (size_t j = 0; j < take; j++) out[pos + j] = (uint8_t)(in[pos + j] ^ ks[j]);
    }
}

int m2l_ccm_seal(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                 const uint8_t *pt, size_t pt_len, uint8_t *out)
{
    if (!a || !nonce || !out || (!pt && pt_len) || (!aad && aad_len) || pt_len > 65535 || aad_len > 65279) return -1;
    uint8_t t[8], s0[16];
    ccm_mac(a, nonce, aad, aad_len, pt, pt_len, t);
    ccm_ctr(a, nonce, pt, pt_len, out, s0);
    for (unsigned j = 0; j < 8; j++) out[pt_len + j] = (uint8_t)(t[j] ^ s0[j]);
    return 0;
}

int m2l_ccm_open(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                 const uint8_t *in, size_t in_len, uint8_t *pt)
{
    if (!a || !nonce || !in || !pt || (!aad && aad_len) || in_len < 8 || in_len - 8 > 65535 || aad_len > 65279) return -1;
    size_t n = in_len - 8;
    uint8_t t[8], s0[16], rx[8];
    ccm_ctr(a, nonce, in, n, pt, s0);
    for (unsigned j = 0; j < 8; j++) rx[j] = (uint8_t)(in[n + j] ^ s0[j]);
    ccm_mac(a, nonce, aad, aad_len, pt, n, t);
    if (!m2l_ct_equal(t, rx, 8)) { memset(pt, 0, n); return -2; }
    return 0;
}
