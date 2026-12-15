/*
 * modbus2lora - NODE firmware (STM32 + FreeRTOS), protocol v2
 *
 *   Modbus RTU slaves --RS485--> [ modbus_task ] --queue--> [ uplink_task ] --E22/LoRa--> gateway
 *                                                                  |  JOIN + AES-CCM sealed frames (M2L_SECURE)
 *   [ supervisor ]  task-health watchdog: refreshes the IWDG only while EVERY monitored task shows recent progress
 *
 * All protocol decisions (ARQ, scheduling, health, sessions) are in lib/m2l_core and are tested on the host; this file
 * performs the I/O they ask for.
 */
#include <Arduino.h>
#include <stdarg.h>
#include <STM32FreeRTOS.h>
#include <IWatchdog.h>
#include <e22.h>
#include <m2l_core.h>
#include "board_config.h"
#include "m2l_generated.h"
#if M2L_SECURE
#define M2L_KEYS_NODE
#include "m2l_keys.h"
#endif

static_assert(M2L_PAYLOAD_LIMIT <= M2L_MAX_PAYLOAD, "payload limit exceeds the protocol maximum");

/* ---------------------------------------------------------------- hardware */
static HardwareSerial RS485(PIN_RS485_RX, PIN_RS485_TX);
static HardwareSerial LoRa(PIN_LORA_RX, PIN_LORA_TX);
static E22 radio(LoRa, PIN_E22_M0, PIN_E22_M1, PIN_E22_AUX);

static void loraBegin(uint32_t baud) { LoRa.end(); LoRa.begin(baud); }

/* ---------------------------------------------------------------- shared state */
struct Sample {
    uint8_t dev;
    uint8_t status;
    uint8_t data[2 * M2L_MAX_DEV_QTY];
};
static QueueHandle_t sampleQ;
static SemaphoreHandle_t logMutex;

/* Counters reported in the diagnostic heartbeat. Updated with atomic adds (several tasks). */
static struct {
    volatile uint16_t txFrames, mbErrors, txDrops, missedPolls;
    volatile uint8_t radioFaults, wdStalls, queueHw;
    uint8_t resetReason;
} diag;
#define COUNT(x) __atomic_fetch_add(&(x), 1, __ATOMIC_RELAXED)

struct DevStat { uint32_t polls, errors, lastMs, maxMs; };
static DevStat devStat[M2L_DEVICE_COUNT];

/* Task health (m2l_wd): each task marks progress at points that are only reached while it is not stuck. */
static m2l_wd_t wd;
static int wdModbus, wdUplink;
static inline void wdMark(int id) { m2l_wd_mark(&wd, id, millis()); }

static void logLine(const char *fmt, ...)
{
    char line[112];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        Serial.println(line);
        xSemaphoreGive(logMutex);
    }
}

/* ---------------------------------------------------------------- Modbus */
/* 3.5 character times, rounded up, at least 2 ms (we poll in 1 ms ticks; the spec's fixed 1.75 ms applies > 19200 baud). */
static uint32_t interFrameGapMs()
{
    uint32_t us = 38500000UL / M2L_MB_BAUD; /* 3.5 chars * 11 bits */
    uint32_t ms = (us + 999) / 1000;
    return ms < 2 ? 2 : ms;
}

/* Sends `req` and collects the answer. Returns the number of bytes received; *overflow is set if the slave kept
 * talking after the buffer was full. Late answers to an earlier request are discarded by the flush at the start. */
static size_t rs485Transact(const uint8_t *req, size_t reqLen, uint8_t *rsp, size_t cap, bool *overflow)
{
    *overflow = false;
    while (RS485.available()) RS485.read();
    vTaskDelay(pdMS_TO_TICKS(interFrameGapMs()));

    digitalWrite(PIN_RS485_DE, HIGH);
    RS485.write(req, reqLen);
    RS485.flush(); /* returns when the last stop bit has left the shift register */
    digitalWrite(PIN_RS485_DE, LOW);

    const size_t expected = m2l_mb_expected_len(req, reqLen);
    const uint32_t gap = interFrameGapMs() + 3;
    size_t n = 0;
    uint32_t t0 = millis(), last = t0;
    while (millis() - t0 < M2L_MB_TIMEOUT_MS) {
        while (RS485.available()) {
            uint8_t b = (uint8_t)RS485.read();
            if (n < cap) rsp[n++] = b; else *overflow = true;
            last = millis();
        }
        if (n >= 5 && (rsp[1] & 0x80)) break; /* exception frame is always 5 bytes */
        if (expected && n >= expected) break;
        if (n > 0 && millis() - last > gap) break; /* silence after partial data */
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return n;
}

static uint8_t pollDevice(uint8_t idx, Sample &out)
{
    const m2l_device_t &d = M2L_DEVICES[idx];
    uint8_t req[8], rsp[5 + 2 * M2L_MB_MAX_READ_QTY];
    size_t rl = m2l_mb_build_read(req, sizeof req, d.slave, d.func, d.start, d.qty);
    uint8_t status = M2L_ST_INVALID;

    for (int attempt = 0; attempt <= M2L_MB_RETRIES; attempt++) {
        bool overflow;
        size_t n = rs485Transact(req, rl, rsp, sizeof rsp, &overflow);
        uint8_t exc = 0;
        const uint8_t *data = nullptr;
        size_t dl = 0;
        if (n == 0) {
            status = M2L_ST_TIMEOUT;                                   /* no answer at all */
        } else if (overflow) {
            status = M2L_ST_INVALID;                                   /* longer than any legal answer */
        } else {
            int rc = m2l_mb_parse_response(req, rl, rsp, n, &exc, &data, &dl);
            if (rc == M2L_MB_OK) {
                memcpy(out.data, data, dl);
                return M2L_ST_OK;
            } else if (rc == M2L_MB_EXCEPTION) {
                /* The slave answered: keep its exception code verbatim (1..0xEF) and do not retry. */
                return (exc >= 1 && exc <= 0xEF) ? exc : (uint8_t)M2L_ST_INVALID;
            } else if (rc == M2L_MB_ERR_CRC) {
                status = M2L_ST_CRC;                                   /* partial / corrupted answer */
            } else {
                status = M2L_ST_INVALID;                               /* wrong slave address / function / length */
            }
        }
        wdMark(wdModbus);
    }
    return status;
}

static void modbusTask(void *)
{
    /* Fixed-deadline scheduling (m2l_sched): slow polls do not drag the cadence, overrun cycles are skipped and counted,
     * jitter never accumulates. One slow slave delays the others by at most its own worst-case duration, never more. */
    m2l_sched_t sched[M2L_DEVICE_COUNT];
    uint32_t now = millis(), lastReport = now;
    for (uint8_t i = 0; i < M2L_DEVICE_COUNT; i++)
        m2l_sched_init(&sched[i], now + 2000UL + 500UL * i, M2L_DEVICES[i].interval_s * 1000UL); /* staggered start */

    for (;;) {
        now = millis();
        for (uint8_t i = 0; i < M2L_DEVICE_COUNT; i++) {
            if (!m2l_sched_is_due(&sched[i], now)) continue;
            Sample s;
            s.dev = i;
            uint32_t t0 = millis();
            s.status = pollDevice(i, s);
            uint32_t dt = millis() - t0;
            devStat[i].polls++;
            devStat[i].lastMs = dt;
            if (dt > devStat[i].maxMs) devStat[i].maxMs = dt;
            if (s.status != M2L_ST_OK) {
                devStat[i].errors++;
                COUNT(diag.mbErrors);
                logLine("modbus %s: %s", M2L_DEVICES[i].name, m2l_status_str(s.status));
            }
            if (xQueueSend(sampleQ, &s, 0) != pdTRUE) { /* uplink stalled: drop the OLDEST sample, keep the latest */
                Sample old;
                xQueueReceive(sampleQ, &old, 0);
                COUNT(diag.txDrops);
                xQueueSend(sampleQ, &s, 0);
            }
            uint8_t depth = (uint8_t)uxQueueMessagesWaiting(sampleQ);
            if (depth > diag.queueHw) diag.queueHw = depth;
            uint32_t jitter = M2L_POLL_JITTER_S ? (uint32_t)random(0, M2L_POLL_JITTER_S * 1000UL + 1) : 0;
            uint32_t skipped = m2l_sched_advance(&sched[i], millis(), jitter);
            if (skipped) {
                diag.missedPolls = (uint16_t)(diag.missedPolls + skipped);
                logLine("poll %s: %lu cycle(s) skipped", M2L_DEVICES[i].name, (unsigned long)skipped);
            }
            wdMark(wdModbus);
        }
        if (millis() - lastReport > 300000UL) { /* per-device timing statistics every 5 minutes */
            lastReport = millis();
            for (uint8_t i = 0; i < M2L_DEVICE_COUNT; i++)
                logLine("stat %s: polls=%lu errors=%lu last=%lums max=%lums skipped=%lu", M2L_DEVICES[i].name,
                        (unsigned long)devStat[i].polls, (unsigned long)devStat[i].errors,
                        (unsigned long)devStat[i].lastMs, (unsigned long)devStat[i].maxMs, (unsigned long)sched[i].skipped);
        }
        wdMark(wdModbus);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ---------------------------------------------------------------- session (protocol v2) */
#if M2L_SECURE
static m2l_session_t sess;
static bool sessionOk;
static uint32_t sessionStart;
static uint8_t joinNn[8], joinGn[8];
static bool joinDone;

/* Best-effort entropy for the node nonce. Session freshness does not depend on it: the gateway contributes a
 * hardware-RNG nonce that is bound into the session key. For production prefer the STM32 RNG peripheral. */
static void fillRandom(uint8_t *p, size_t n)
{
    uint32_t x = HAL_GetUIDw0() ^ (HAL_GetUIDw1() * 2654435761UL) ^ HAL_GetUIDw2() ^ micros();
    for (size_t i = 0; i < n; i++) {
        x ^= (uint32_t)analogRead(A0) + micros() + (uint32_t)random(0x7FFFFFFF);
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        p[i] = (uint8_t)(x >> 11);
    }
}
#endif

/* ---------------------------------------------------------------- LoRa uplink */
static m2l_duty_t duty;
static m2l_rx_t ackRx;
static uint16_t seqCounter;
enum AckKind { ACK_NONE, ACK_DATA, ACK_JOIN };

/* Sleeps in small slices so the task-health mark keeps being refreshed during long waits. */
static void uplinkSleep(uint32_t ms)
{
    while (ms) {
        uint32_t step = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
        wdMark(wdUplink);
    }
}

/* Sends one frame. With an ACK kind the stop-and-wait ARQ state machine (m2l_arq, unit-tested and simulated on the host)
 * decides when to (re)transmit, how long to wait and when to give up; this function performs the I/O it asks for.
 * ACKs are fully validated: authenticated + replay-checked in secure mode, whole-frame validation in legacy mode.
 * Returns true when the frame was sent (and acknowledged, if requested). */
static bool transmit(m2l_frame_t &f, AckKind kind)
{
    uint8_t wire[M2L_MAX_FRAME];
    m2l_arq_t arq;
    m2l_arq_start(&arq, f.seq, kind == ACK_NONE ? 0 : M2L_TX_RETRIES);

    for (;;) {
        m2l_arq_action_t act = m2l_arq_poll(&arq, millis(), (uint32_t)random(0x7FFFFFFF));
        if (act == M2L_ARQ_ACT_DONE_OK) return true;
        if (act == M2L_ARQ_ACT_DONE_FAIL) {
            logLine("no ACK for seq %u after %u transmissions", f.seq, (unsigned)arq.tx_count);
            return false;
        }

        if (act == M2L_ARQ_ACT_NONE) { /* waiting for the ACK, or in backoff: listen */
            m2l_frame_t r;
            while (LoRa.available()) {
                if (!m2l_rx_feed(&ackRx, (uint8_t)LoRa.read(), &r)) continue;
                if (kind == ACK_DATA) {
#if M2L_SECURE
                    m2l_frame_t pl;
                    if (r.ver == 2 && r.type == M2L_TYPE_ACK && m2l_sec_open(&sess, M2L_DIR_DOWN, &r, &pl) == M2L_SEC_OK &&
                        m2l_ack_matches(&pl, M2L_NODE_ID, f.seq))
                        m2l_arq_on_ack(&arq, f.seq);
#else
                    if (m2l_ack_matches(&r, M2L_NODE_ID, f.seq)) m2l_arq_on_ack(&arq, f.seq);
#endif
                }
#if M2L_SECURE
                else if (kind == ACK_JOIN) {
                    if (r.type == M2L_TYPE_JOIN_ACC && r.node == M2L_NODE_ID && r.seq == f.seq && m2l_frame_validate(&r) == M2L_VAL_OK &&
                        m2l_join_check_acc(M2L_NODE_KEY, &r, joinNn, joinGn) == M2L_SEC_OK) {
                        joinDone = true;
                        m2l_arq_on_ack(&arq, f.seq);
                    }
                }
#endif
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            wdMark(wdUplink);
            continue;
        }

        /* act == M2L_ARQ_ACT_SEND: build the wire frame for THIS attempt (secure mode: fresh counter per attempt) */
        m2l_frame_t out = f;
        if (kind == ACK_DATA) out.flags = m2l_arq_flags(&arq);
#if M2L_SECURE
        if (f.type != M2L_TYPE_JOIN_REQ) {
            m2l_frame_t sealed;
            int rc = m2l_sec_seal(&sess, M2L_DIR_UP, &out, &sealed);
            if (rc != M2L_SEC_OK) {
                logLine("seal failed (%d): session must be renewed", rc);
                sessionOk = false;
                return false;
            }
            out = sealed;
        }
#endif
        size_t n = m2l_frame_encode(&out, wire, sizeof wire);
        if (n == 0) { logLine("encode failed"); return false; }
        uint32_t air = m2l_airtime_ms(n, M2L_LORA_AIR_RATE);

        /* 1. Wait until the duty-cycle budget allows this frame (nothing consumed yet), but never forever. */
        uint32_t waited = 0, w;
        while ((w = m2l_duty_wait_ms(&duty, millis(), air)) != 0) {
            if (w == 0xFFFFFFFFu || waited > 10UL * 60UL * 1000UL) { logLine("duty cycle: frame dropped"); return false; }
            uint32_t slice = w > 1000 ? 1000 : w + 1;
            uplinkSleep(slice);
            waited += slice;
        }
        /* 2. The radio must be idle (AUX high). If not, the attempt is consumed without transmitting: never send blind. */
        if (!radio.waitIdle(2000)) {
            COUNT(diag.radioFaults);
            logLine("E22 busy: attempt skipped");
            m2l_arq_send_failed(&arq, millis(), (uint32_t)random(0x7FFFFFFF));
            continue;
        }
        /* 3. Consume budget only now that the frame is really going out. */
        if (!m2l_duty_try(&duty, millis(), air)) { m2l_arq_send_failed(&arq, millis(), (uint32_t)random(0x7FFFFFFF)); continue; }
        LoRa.write(wire, n);
        LoRa.flush();
        COUNT(diag.txFrames);
        if (kind == ACK_NONE) return true;
        m2l_arq_sent(&arq, millis(), air, (uint32_t)random(0x7FFFFFFF));
    }
}

#if M2L_SECURE
static bool joinSession()
{
    fillRandom(joinNn, sizeof joinNn);
    m2l_frame_t f;
    if (m2l_join_make_req(M2L_NODE_KEY, M2L_NODE_ID, seqCounter++, joinNn, &f) != M2L_SEC_OK) return false;
    joinDone = false;
    if (!transmit(f, ACK_JOIN) || !joinDone) return false;
    m2l_session_derive(&sess, M2L_NODE_KEY, M2L_NODE_ID, joinNn, joinGn);
    sessionOk = true;
    sessionStart = millis();
    logLine("session established");
    return true;
}
#endif

static bool sendData(const uint8_t *payload, size_t len)
{
    m2l_frame_t f;
    memset(&f, 0, sizeof f);
    f.type = M2L_TYPE_DATA;
    f.node = M2L_NODE_ID;
    f.seq = seqCounter++;
    f.len = (uint8_t)len;
    memcpy(f.payload, payload, len);
    bool ok = transmit(f, M2L_ACK_ENABLED ? ACK_DATA : ACK_NONE);
    if (!ok) { COUNT(diag.txDrops); logLine("frame seq %u lost", f.seq); }
    return ok;
}

static void sendHeartbeat()
{
    m2l_frame_t f;
    memset(&f, 0, sizeof f);
    m2l_heartbeat2_t hb;
    hb.base = {(uint32_t)(millis() / 1000UL), diag.txFrames, diag.mbErrors, FW_VERSION_MAJOR, FW_VERSION_MINOR};
    hb.regmap_hash = M2L_REGMAP_HASH;
    hb.missed_polls = diag.missedPolls;
    hb.tx_drops = diag.txDrops;
    hb.reset_reason = diag.resetReason;
    hb.radio_faults = diag.radioFaults;
    hb.queue_hw = diag.queueHw;
    hb.wd_stalls = diag.wdStalls;
    f.type = M2L_TYPE_HEARTBEAT;
    f.node = M2L_NODE_ID;
    f.seq = seqCounter++;
    f.len = (uint8_t)m2l_hb2_encode(&hb, f.payload, sizeof f.payload);
    transmit(f, ACK_NONE);
}

static void addSample(m2l_pb_t &pb, const Sample &s)
{
    const m2l_device_t &d = M2L_DEVICES[s.dev];
    m2l_pb_add(&pb, d.slave, d.func, d.start, d.qty, s.status, s.data);
}

static void uplinkTask(void *)
{
    uint8_t payload[M2L_PAYLOAD_LIMIT];
    Sample s, pending;
    bool havePending = false;
    uint32_t nextHb = millis() + 15000UL;
#if M2L_SECURE
    uint8_t consecutiveFailures = 0;
#endif

    for (;;) {
        wdMark(wdUplink);
#if M2L_SECURE
        /* (Re)join when there is no session, after repeated failures (gateway restart), or before the counter or the
         * gateway's idle timeout can run out. Samples keep queueing (drop-oldest) meanwhile. */
        if (sessionOk && ((millis() - sessionStart) > 12UL * 3600UL * 1000UL || sess.tx_ctr > 0xFFFF0000UL)) sessionOk = false;
        if (!sessionOk) {
            if (!joinSession()) {
                logLine("join failed, retrying");
                uplinkSleep(5000UL + (uint32_t)random(0, 5000));
                continue;
            }
            consecutiveFailures = 0;
        }
#endif
        if (havePending || xQueueReceive(sampleQ, &s, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (havePending) { s = pending; havePending = false; }
            m2l_pb_t pb;
            m2l_pb_init(&pb, payload, sizeof payload);
            addSample(pb, s);
            uint32_t inFrame = 1UL << s.dev;

            /* Gather everything that arrives within the aggregation window into the same frame. A frame is one
             * snapshot: at most ONE record per device. Telemetry carries no per-sample timestamp (the gateway stamps
             * arrival), so a second sample of the same device (backlog after a long retransmission) starts the next
             * frame instead of being merged: no sample is lost and none is indistinguishable from another. */
            uint32_t deadline = millis() + M2L_AGG_WINDOW_MS;
            while ((int32_t)(deadline - millis()) > 0) {
                Sample n;
                if (xQueueReceive(sampleQ, &n, pdMS_TO_TICKS(100)) != pdTRUE) continue;
                const m2l_device_t &d = M2L_DEVICES[n.dev];
                if ((inFrame & (1UL << n.dev)) || m2l_pb_size(&pb) + m2l_record_size(d.qty, n.status) > sizeof payload) {
                    pending = n;
                    havePending = true;
                    break;
                }
                addSample(pb, n);
                inFrame |= 1UL << n.dev;
            }
#if M2L_SECURE
            if (sendData(payload, m2l_pb_size(&pb))) consecutiveFailures = 0;
            else if (++consecutiveFailures >= 2) { sessionOk = false; COUNT(diag.radioFaults); } /* assume the session is gone */
#else
            sendData(payload, m2l_pb_size(&pb));
#endif
        }
#if M2L_SECURE
        if (sessionOk && (int32_t)(millis() - nextHb) >= 0) {
#else
        if ((int32_t)(millis() - nextHb) >= 0) {
#endif
            sendHeartbeat();
            nextHb = millis() + M2L_HEARTBEAT_S * 1000UL;
        }
    }
}

/* Supervisor: no accumulated state. Every period the age of each task's last progress mark is checked afresh and the
 * hardware watchdog is refreshed only if all tasks are within their limits; a stalled task therefore leads to a reset
 * after the IWDG timeout, and a stale mark can never authorise a refresh. */
static void supervisorTask(void *)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        uint32_t stalled = m2l_wd_check(&wd, millis());
        if (stalled == 0) {
            IWatchdog.reload();
        } else {
            if (diag.wdStalls < 255) COUNT(diag.wdStalls);
            logLine("WATCHDOG: task mask 0x%02lx stalled, not refreshing", (unsigned long)stalled);
        }
    }
}

/* ---------------------------------------------------------------- entry point */
void setup()
{
    Serial.begin(115200);
    diag.resetReason = IWatchdog.isReset(true) ? 1 : 0; /* 1 = the previous run ended with a watchdog reset */
    Serial.println(diag.resetReason ? "reset reason: WATCHDOG" : "reset reason: power-on / other");

    pinMode(PIN_RS485_DE, OUTPUT);
    digitalWrite(PIN_RS485_DE, LOW);
    RS485.begin(M2L_MB_BAUD, M2L_MB_SERIAL_CFG);

    E22Config rc;
    rc.air_rate = M2L_LORA_AIR_RATE;
    rc.channel = M2L_LORA_CHANNEL;
    rc.power_idx = M2L_LORA_POWER_IDX;
    rc.uart_baud = 9600;
    rc.rssi_byte = false; /* the node does not need RSSI; the gateway does */
    /* Fail-stop policy: never run with a radio in an unknown state. Retry, then reboot and try again. */
    E22Err e = E22_ERR_NO_RESPONSE;
    for (int i = 0; i < 5 && e != E22_OK; i++) {
        e = radio.configure(rc, loraBegin);
        if (e != E22_OK) {
            Serial.print("E22 configuration failed: ");
            Serial.println(e22ErrStr(e));
            delay(1000);
        }
    }
    if (e != E22_OK) {
        Serial.println("E22 unavailable: rebooting in 10 s");
        delay(10000);
        NVIC_SystemReset();
    }
    Serial.println("E22 ready");

    randomSeed(analogRead(A0) ^ micros());
    m2l_rx_init(&ackRx);
    m2l_duty_init(&duty, 3600000UL, M2L_DUTY_PCT_X100, millis());

    sampleQ = xQueueCreate(8, sizeof(Sample));
    logMutex = xSemaphoreCreateMutex();

    m2l_wd_init(&wd);
    wdModbus = m2l_wd_register(&wd, 10000UL + (uint32_t)M2L_MB_TIMEOUT_MS * (M2L_MB_RETRIES + 1), millis());
    wdUplink = m2l_wd_register(&wd, 15000UL, millis()); /* longest bounded wait: AUX 2 s, sleeps sliced to 100 ms */

    xTaskCreate(modbusTask, "modbus", 1024, nullptr, 2, nullptr);
    xTaskCreate(uplinkTask, "uplink", 1280, nullptr, 2, nullptr);
    xTaskCreate(supervisorTask, "wdog", 512, nullptr, 3, nullptr); /* 2 KB: it calls logLine() (vsnprintf) when a stall is detected */

    IWatchdog.begin(20UL * 1000000UL); /* 20 s: above the slowest legitimate task limit, tasks are checked every second */
    vTaskStartScheduler();
}

void loop() {}
