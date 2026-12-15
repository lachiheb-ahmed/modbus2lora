#ifndef E22_EBYTE_H
#define E22_EBYTE_H
#include <Arduino.h>

/* Configurator for EBYTE E22-xxxT22D UART modules (transparent mode).
 *
 * Guarantees: every mode transition is confirmed through AUX (a timeout aborts and returns an explicit error, the
 * module is put back in normal mode), the parameters are read back after writing and compared, and flash is only
 * written when the module differs from the request. All failures are counted in E22Diag. */

enum E22Err : uint8_t {
    E22_OK = 0,
    E22_ERR_AUX_CONFIG_ENTER,   /* AUX never went idle after switching to configuration mode */
    E22_ERR_NO_RESPONSE,        /* no / short answer to the read command (wiring, baud, power) */
    E22_ERR_BAD_RESPONSE,       /* answer present but not the expected C1 00 09 ... frame */
    E22_ERR_WRITE_FAILED,       /* write command not echoed correctly */
    E22_ERR_VERIFY_MISMATCH,    /* read-back differs from the requested parameters */
    E22_ERR_AUX_NORMAL_ENTER,   /* AUX never went idle after returning to normal mode */
    E22_ERR_INVALID_CONFIG      /* unsupported value in E22Config */
};
const char *e22ErrStr(E22Err e);

struct E22Config {
    uint16_t addr = 0;
    uint8_t  netid = 0;
    uint32_t uart_baud = 9600;
    uint32_t air_rate = 2400;  /* 2400, 4800, 9600, 19200, 38400, 62500 */
    uint8_t  channel = 18;     /* 850.125 + CH MHz (868 MHz variant), 0..80 */
    uint8_t  power_idx = 0;    /* 0 = 22 dBm, 1 = 17, 2 = 13, 3 = 10 */
    uint8_t  subpacket = 240;  /* 240, 128, 64, 32 */
    bool     rssi_byte = false;/* append one RSSI byte to every received packet */
    bool     lbt = false;      /* listen-before-talk */
};

struct E22Diag {
    uint16_t aux_timeouts = 0;        /* every waitIdle() that timed out, in or out of configuration */
    uint16_t config_failures = 0;     /* configure() calls that did not end in E22_OK */
    uint16_t bad_responses = 0;       /* unexpected / short answers from the module */
    uint16_t verify_mismatches = 0;   /* read-back differed from the request */
    uint16_t flash_writes = 0;        /* parameter writes performed (each wears the module's flash) */
    E22Err   last_error = E22_OK;
    uint8_t  info[7] = {0};           /* raw product-info answer (best effort, see readInfo) */
    bool     info_valid = false;
};

class E22 {
public:
    typedef void (*SerialBeginFn)(uint32_t baud); /* (re)opens the UART at the given baud rate */

    E22(Stream &serial, int m0, int m1, int aux) : s_(serial), m0_(m0), m1_(m1), aux_(aux) {}

    /* Programs the module if needed and returns it to normal mode. Never leaves the module in configuration mode. */
    E22Err configure(const E22Config &cfg, SerialBeginFn beginFn);
    void normalMode();
    bool waitIdle(uint32_t timeoutMs);        /* AUX high = module idle; counts timeouts in diag() */
    bool idle() const { return digitalRead(aux_) == HIGH; }
    const E22Diag &diag() const { return diag_; }

    /* RSSI byte appended by the module -> dBm */
    static int rssiDbm(uint8_t b) { return -(256 - (int)b); }

private:
    static bool encode(const E22Config &c, uint8_t out[9]);
    static bool sameParams(const uint8_t a[9], const uint8_t b[9]);
    E22Err readParams(uint8_t out[9]);
    E22Err writeParams(const uint8_t in[9]);
    bool readInfo();
    bool readExact(uint8_t *buf, size_t n, uint32_t timeoutMs);
    E22Err fail(E22Err e);

    Stream &s_;
    int m0_, m1_, aux_;
    E22Diag diag_;
};
#endif
