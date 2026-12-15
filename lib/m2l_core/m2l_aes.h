#ifndef M2L_AES_H
#define M2L_AES_H
#include "m2l_common.h"
M2L_BEGIN_C

/* Portable AES-128 (encrypt direction only), AES-CMAC (RFC 4493) and AES-CCM (RFC 3610, L = 2, M = 8).
 * Table-free except for the 256-byte S-box, no heap. Not constant-time with respect to cache timing: acceptable for
 * a microcontroller without a shared cache; on a host with untrusted co-tenants use a vetted library instead.
 * Verified against the Python `cryptography` library (tests/golden_secure.txt and tests/test_secure.c). */

typedef struct { uint8_t rk[176]; } m2l_aes128_t;

void m2l_aes128_init(m2l_aes128_t *a, const uint8_t key[16]);
void m2l_aes128_encrypt(const m2l_aes128_t *a, const uint8_t in[16], uint8_t out[16]);

/* AES-CMAC over `len` bytes (len may be 0). */
void m2l_cmac(const m2l_aes128_t *a, const uint8_t *msg, size_t len, uint8_t out[16]);

#define M2L_CCM_NONCE_LEN 13
#define M2L_CCM_TAG_LEN   8
/* out must hold pt_len + 8 bytes (ciphertext followed by the tag). Returns 0, or -1 on invalid arguments
 * (pt_len > 65535 or aad_len > 65279). */
int m2l_ccm_seal(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                 const uint8_t *pt, size_t pt_len, uint8_t *out);
/* in = ciphertext followed by the 8-byte tag (in_len >= 8); pt receives in_len - 8 bytes.
 * Returns 0 if authentic, -1 on invalid arguments, -2 if authentication fails (pt is then zeroed). */
int m2l_ccm_open(const m2l_aes128_t *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                 const uint8_t *in, size_t in_len, uint8_t *pt);

/* Constant-time comparison: 1 if equal. */
int m2l_ct_equal(const uint8_t *a, const uint8_t *b, size_t n);

M2L_END_C
#endif
