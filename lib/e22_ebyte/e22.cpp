#include "e22.h"

const char *e22ErrStr(E22Err e)
{
    switch (e) {
    case E22_OK: return "ok";
    case E22_ERR_AUX_CONFIG_ENTER: return "AUX timeout entering configuration mode";
    case E22_ERR_NO_RESPONSE: return "no response from module";
    case E22_ERR_BAD_RESPONSE: return "unexpected response from module";
    case E22_ERR_WRITE_FAILED: return "parameter write not acknowledged";
    case E22_ERR_VERIFY_MISMATCH: return "read-back differs from requested parameters";
    case E22_ERR_AUX_NORMAL_ENTER: return "AUX timeout returning to normal mode";
    case E22_ERR_INVALID_CONFIG: return "invalid configuration value";
    default: return "?";
    }
}

static int baudBits(uint32_t b)
{
    switch (b) {
    case 1200: return 0;  case 2400: return 1;   case 4800: return 2;  case 9600: return 3;
    case 19200: return 4; case 38400: return 5;  case 57600: return 6; case 115200: return 7;
    default: return -1;
    }
}

static int airBits(uint32_t r)
{
    switch (r) {
    case 2400: return 2;  case 4800: return 3;  case 9600: return 4;
    case 19200: return 5; case 38400: return 6; case 62500: return 7;
    default: return -1;
    }
}

static int subBits(uint8_t s)
{
    switch (s) { case 240: return 0; case 128: return 1; case 64: return 2; case 32: return 3; default: return -1; }
}

bool E22::encode(const E22Config &c, uint8_t o[9])
{
    int bb = baudBits(c.uart_baud), ab = airBits(c.air_rate), sb = subBits(c.subpacket);
    if (bb < 0 || ab < 0 || sb < 0 || c.channel > 80 || c.power_idx > 3) return false;
    o[0] = (uint8_t)(c.addr >> 8);
    o[1] = (uint8_t)c.addr;
    o[2] = c.netid;
    o[3] = (uint8_t)((bb << 5) | (0 << 3) /* 8N1 */ | ab);
    o[4] = (uint8_t)((sb << 6) | (0 << 5) /* no ambient-noise RSSI */ | (c.power_idx & 0x03));
    o[5] = c.channel;
    o[6] = (uint8_t)(((c.rssi_byte ? 1 : 0) << 7) | (0 << 6) /* transparent transmission */ | (0 << 5) /* no relay */
                     | ((c.lbt ? 1 : 0) << 4));
    o[7] = 0; /* key (not used) */
    o[8] = 0;
    return true;
}

bool E22::sameParams(const uint8_t a[9], const uint8_t b[9])
{
    /* compare with masks: ignore reserved bits the module may report differently; the key bytes are write-only */
    static const uint8_t mask[9] = {0xFF, 0xFF, 0xFF, 0xFF, 0xE3, 0xFF, 0xFF, 0x00, 0x00};
    for (int i = 0; i < 9; i++)
        if ((a[i] & mask[i]) != (b[i] & mask[i])) return false;
    return true;
}

E22Err E22::fail(E22Err e)
{
    diag_.last_error = e;
    diag_.config_failures++;
    return e;
}

bool E22::waitIdle(uint32_t timeoutMs)
{
    uint32_t t0 = millis();
    while (!idle()) {
        if (millis() - t0 > timeoutMs) { diag_.aux_timeouts++; return false; }
        delay(1);
    }
    delay(3); /* datasheet: wait a little after AUX rises */
    return true;
}

void E22::normalMode()
{
    digitalWrite(m0_, LOW);
    digitalWrite(m1_, LOW);
    delay(10);
}

bool E22::readExact(uint8_t *buf, size_t n, uint32_t timeoutMs)
{
    size_t got = 0;
    uint32_t t0 = millis();
    while (got < n && millis() - t0 < timeoutMs) {
        if (s_.available()) buf[got++] = (uint8_t)s_.read();
        else delay(1);
    }
    return got == n;
}

E22Err E22::readParams(uint8_t out[9])
{
    while (s_.available()) s_.read();
    const uint8_t cmd[3] = {0xC1, 0x00, 0x09};
    s_.write(cmd, sizeof cmd);
    s_.flush();
    uint8_t r[12];
    if (!readExact(r, sizeof r, 1000)) { diag_.bad_responses++; return E22_ERR_NO_RESPONSE; }
    if (r[0] != 0xC1 || r[1] != 0x00 || r[2] != 0x09) { diag_.bad_responses++; return E22_ERR_BAD_RESPONSE; }
    memcpy(out, r + 3, 9);
    return E22_OK;
}

E22Err E22::writeParams(const uint8_t in[9])
{
    while (s_.available()) s_.read();
    uint8_t cmd[12] = {0xC0, 0x00, 0x09};
    memcpy(cmd + 3, in, 9);
    s_.write(cmd, sizeof cmd);
    s_.flush();
    diag_.flash_writes++;
    uint8_t r[12];
    if (!readExact(r, sizeof r, 1500)) { diag_.bad_responses++; return E22_ERR_WRITE_FAILED; }
    if (r[0] != 0xC1 || r[1] != 0x00 || r[2] != 0x09) { diag_.bad_responses++; return E22_ERR_WRITE_FAILED; }
    return E22_OK;
}

/* Best effort: the product-information command (C3 C3 C3) answers with a C3 header followed by model/version bytes.
 * The exact layout differs between module revisions, so the answer is stored raw for diagnostics and a missing
 * answer is NOT an error. Compare diag().info with your module's datasheet. */
bool E22::readInfo()
{
    while (s_.available()) s_.read();
    const uint8_t cmd[3] = {0xC3, 0xC3, 0xC3};
    s_.write(cmd, sizeof cmd);
    s_.flush();
    uint8_t r[7];
    diag_.info_valid = readExact(r, sizeof r, 400) && r[0] == 0xC3;
    if (diag_.info_valid) memcpy(diag_.info, r, sizeof r);
    return diag_.info_valid;
}

E22Err E22::configure(const E22Config &cfg, SerialBeginFn beginFn)
{
    uint8_t want[9];
    if (!encode(cfg, want)) return fail(E22_ERR_INVALID_CONFIG);

    pinMode(m0_, OUTPUT);
    pinMode(m1_, OUTPUT);
    pinMode(aux_, INPUT);

    /* 1. enter configuration mode (M0 = M1 = 1) and confirm it through AUX */
    digitalWrite(m0_, HIGH);
    digitalWrite(m1_, HIGH);
    delay(100);
    if (!waitIdle(2000)) { normalMode(); return fail(E22_ERR_AUX_CONFIG_ENTER); }
    beginFn(9600); /* configuration mode always talks 9600 8N1 */
    delay(50);

    /* 2. read; one retry because the first bytes after a mode switch can be lost */
    uint8_t cur[9];
    E22Err e = readParams(cur);
    if (e != E22_OK) { delay(100); e = readParams(cur); }
    if (e != E22_OK) { normalMode(); beginFn(cfg.uart_baud); return fail(e); }
    readInfo();
    while (s_.available()) s_.read();

    /* 3. write only if different, then read back and verify */
    if (!sameParams(cur, want)) {
        e = writeParams(want);
        if (e != E22_OK) { normalMode(); beginFn(cfg.uart_baud); return fail(e); }
        if (!waitIdle(2000)) { normalMode(); beginFn(cfg.uart_baud); return fail(E22_ERR_AUX_CONFIG_ENTER); }
        delay(50);
        e = readParams(cur);
        if (e != E22_OK) { normalMode(); beginFn(cfg.uart_baud); return fail(e); }
        if (!sameParams(cur, want)) {
            diag_.verify_mismatches++;
            normalMode();
            beginFn(cfg.uart_baud);
            return fail(E22_ERR_VERIFY_MISMATCH);
        }
    }

    /* 4. back to normal mode, UART at the working baud rate, AUX must confirm */
    normalMode();
    beginFn(cfg.uart_baud);
    if (!waitIdle(3000)) return fail(E22_ERR_AUX_NORMAL_ENTER);
    diag_.last_error = E22_OK;
    return E22_OK;
}
