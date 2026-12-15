/*
 * Executable host runtime for the REAL firmware sources (firmware/node/src/main.cpp, firmware/gateway/src/main.cpp,
 * lib/e22_ebyte/e22.cpp): time-warped clock, pthread-based FreeRTOS tasks/queues, GPIO/UART, an EBYTE E22 configuration-mode
 * emulator, a Modbus RTU slave emulator, a watchdog that really kills the process, a MQTT broker stand-in that prints
 * what is published, and a packet pipe to the Python orchestrator (tests/sim/run_system_tests.py) that plays the radio channel.
 *
 * Fault injection through environment variables (times are in WARPED seconds since start):
 *   SIM_WARP=10                     clock speed-up
 *   SIM_LORA_TX_FD / SIM_LORA_RX_FD packet pipes to the orchestrator (u16 BE length + bytes)
 *   SIM_M0 / SIM_M1 / SIM_AUX       pin numbers of the E22 control lines
 *   SIM_AUX_LOW=S:E                 AUX held low (module busy) in that window
 *   SIM_MQTT_DOWN=S:E               broker unreachable in that window
 *   SIM_FREEZE=task:S               the named FreeRTOS task blocks forever from S on (hang injection)
 *   SIM_EXC=slave:code              that Modbus slave answers every request with that exception
 *   SIM_DEAD=slave[,slave]          those slaves never answer
 *   SIM_E22_FAIL=1                  the E22 emulator never answers in configuration mode
 *   SIM_WAS_WDG=1                   IWatchdog.isReset() reports a previous watchdog reset
 * Never compiled into firmware; test infrastructure only.
 */
#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <STM32FreeRTOS.h>
#include <IWatchdog.h>
#include <esp_system.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <deque>
#include <vector>
#include <string>
#include <atomic>

extern "C" {
#include "m2l_crc.h"
}

/* ------------------------------------------------------------------ environment helpers */
static double env_d(const char *n, double d) { const char *v = getenv(n); return v ? atof(v) : d; }
static int env_i(const char *n, int d) { const char *v = getenv(n); return v ? atoi(v) : d; }
static bool env_window(const char *n, double *s, double *e)
{
    const char *v = getenv(n);
    return v && sscanf(v, "%lf:%lf", s, e) == 2;
}

/* ------------------------------------------------------------------ warped clock */
static double g_warp = 10.0;
static struct timespec g_t0;
static pthread_once_t g_clock_once = PTHREAD_ONCE_INIT;
static void clock_init() { clock_gettime(CLOCK_MONOTONIC, &g_t0); g_warp = env_d("SIM_WARP", 10.0); }
static double real_ms()
{
    pthread_once(&g_clock_once, clock_init);
    struct timespec n; clock_gettime(CLOCK_MONOTONIC, &n);
    return (n.tv_sec - g_t0.tv_sec) * 1000.0 + (n.tv_nsec - g_t0.tv_nsec) / 1e6;
}
unsigned long millis() { return (uint32_t)(real_ms() * g_warp); }
unsigned long micros() { return (uint32_t)(real_ms() * g_warp * 1000.0); }
static double now_s() { return real_ms() * g_warp / 1000.0; }
static void sleep_warped_ms(double ms)
{
    double us = ms * 1000.0 / g_warp;
    if (us < 20) us = 20;
    usleep((useconds_t)us);
}

/* ------------------------------------------------------------------ task identity + hang injection */
static thread_local const char *tl_name = nullptr;
static void maybe_freeze()
{
    static const char *name = getenv("SIM_FREEZE");
    if (!name || !tl_name) return;
    char task[32]; double at;
    if (sscanf(name, "%31[^:]:%lf", task, &at) != 2) return;
    if (!strcmp(task, tl_name) && now_s() >= at) {
        printf("SIM: task '%s' frozen\n", tl_name);
        for (;;) sleep(3600);
    }
}

void delay(unsigned long ms) { maybe_freeze(); sleep_warped_ms((double)ms); }
void vTaskDelay(TickType_t t) { maybe_freeze(); sleep_warped_ms((double)t); }

/* ------------------------------------------------------------------ GPIO / misc */
static int g_pin[512];
void pinMode(int, int) {}
void digitalWrite(int p, int v) { if (p >= 0 && p < 512) g_pin[p] = v; }
int digitalRead(int p)
{
    static int aux = env_i("SIM_AUX", -1);
    double s, e;
    if (p == aux && env_window("SIM_AUX_LOW", &s, &e) && now_s() >= s && now_s() < e) return LOW;
    if (p == aux) return HIGH;
    return (p >= 0 && p < 512) ? g_pin[p] : 0;
}
static thread_local unsigned tl_seed = 0;
static unsigned next_rand()
{
    if (!tl_seed) tl_seed = (unsigned)(real_ms() * 1000) ^ (unsigned)(uintptr_t)&tl_seed ^ (unsigned)getpid();
    return (unsigned)rand_r(&tl_seed);
}
int analogRead(int) { return (int)(next_rand() & 0x3FF); }
long random(long m) { return m <= 0 ? 0 : (long)(next_rand() % (unsigned long)m); }
long random(long a, long b) { return b <= a ? a : a + random(b - a); }
void randomSeed(unsigned long) {}
size_t strlcpy(char *d, const char *s, size_t n)
{
    size_t l = strlen(s);
    if (n) { size_t c = l >= n ? n - 1 : l; memcpy(d, s, c); d[c] = 0; }
    return l;
}
void configTime(long, long, const char *, const char *) {}
void esp_fill_random(void *p, size_t n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) { size_t r = fread(p, 1, n, f); (void)r; fclose(f); }
}
uint32_t HAL_GetUIDw0() { return 0x11223344u; }
uint32_t HAL_GetUIDw1() { return 0x55667788u; }
uint32_t HAL_GetUIDw2() { return 0x99AABBCCu; }

static void hard_reset(const char *why, int code)
{
    printf("SIM: %s\n", why);
    fflush(stdout);
    _exit(code);
}
void NVIC_SystemReset() { hard_reset("SYSTEM RESET", 98); }
uint64_t EspClass::getEfuseMac() { return 0x112233445566ull; }
uint32_t EspClass::getFreeHeap() { return 200000; }
void EspClass::restart() { hard_reset("ESP RESTART", 98); }
EspClass ESP;

/* ------------------------------------------------------------------ FreeRTOS on pthreads */
struct Queue {
    pthread_mutex_t m;
    pthread_cond_t c;
    size_t item, cap;
    std::deque<std::vector<uint8_t>> q;
};

QueueHandle_t xQueueCreate(unsigned len, unsigned item)
{
    Queue *q = new Queue();
    pthread_mutex_init(&q->m, nullptr);
    pthread_cond_init(&q->c, nullptr);
    q->item = item;
    q->cap = len;
    return q;
}

static void abs_deadline(struct timespec *ts, TickType_t ticks)
{
    clock_gettime(CLOCK_REALTIME, ts);
    double ms = (double)ticks / g_warp;
    ts->tv_sec += (time_t)(ms / 1000.0);
    ts->tv_nsec += (long)((ms - (double)(long)(ms / 1000.0) * 1000.0) * 1e6);
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

BaseType_t xQueueSend(QueueHandle_t h, const void *item, TickType_t ticks)
{
    Queue *q = (Queue *)h;
    pthread_mutex_lock(&q->m);
    if (q->q.size() >= q->cap && ticks) {
        struct timespec ts; abs_deadline(&ts, ticks);
        while (q->q.size() >= q->cap && pthread_cond_timedwait(&q->c, &q->m, &ts) == 0) {}
    }
    bool ok = q->q.size() < q->cap;
    if (ok) { q->q.emplace_back((const uint8_t *)item, (const uint8_t *)item + q->item); pthread_cond_broadcast(&q->c); }
    pthread_mutex_unlock(&q->m);
    return ok ? pdTRUE : pdFALSE;
}

static BaseType_t queue_get(QueueHandle_t h, void *out, TickType_t ticks, bool pop)
{
    Queue *q = (Queue *)h;
    pthread_mutex_lock(&q->m);
    if (q->q.empty() && ticks) {
        struct timespec ts; abs_deadline(&ts, ticks);
        while (q->q.empty() && pthread_cond_timedwait(&q->c, &q->m, &ts) == 0) {}
    }
    bool ok = !q->q.empty();
    if (ok) {
        memcpy(out, q->q.front().data(), q->item);
        if (pop) { q->q.pop_front(); pthread_cond_broadcast(&q->c); }
    }
    pthread_mutex_unlock(&q->m);
    return ok ? pdTRUE : pdFALSE;
}
BaseType_t xQueueReceive(QueueHandle_t h, void *out, TickType_t t) { maybe_freeze(); return queue_get(h, out, t, true); }
BaseType_t xQueuePeek(QueueHandle_t h, void *out, TickType_t t) { return queue_get(h, out, t, false); }
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t h)
{
    Queue *q = (Queue *)h; pthread_mutex_lock(&q->m); UBaseType_t n = (UBaseType_t)q->q.size(); pthread_mutex_unlock(&q->m); return n;
}
UBaseType_t uxQueueSpacesAvailable(QueueHandle_t h)
{
    Queue *q = (Queue *)h; pthread_mutex_lock(&q->m); UBaseType_t n = (UBaseType_t)(q->cap - q->q.size()); pthread_mutex_unlock(&q->m); return n;
}

struct TaskArg { void (*fn)(void *); void *arg; std::string name; };
static void *task_main(void *p)
{
    TaskArg a = *(TaskArg *)p;
    delete (TaskArg *)p;
    tl_name = strdup(a.name.c_str());
    a.fn(a.arg);
    return nullptr;
}
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, unsigned, void *arg, unsigned, void *)
{
    pthread_t t; pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    return pthread_create(&t, &at, task_main, new TaskArg{fn, arg, name}) == 0 ? pdTRUE : pdFALSE;
}
BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, unsigned s, void *arg, unsigned p, void *h, int) { return xTaskCreate(fn, name, s, arg, p, h); }
void vTaskStartScheduler() { for (;;) sleep(3600); }

SemaphoreHandle_t xSemaphoreCreateMutex() { pthread_mutex_t *m = new pthread_mutex_t; pthread_mutex_init(m, nullptr); return m; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t ticks)
{
    struct timespec ts; abs_deadline(&ts, ticks);
    return pthread_mutex_timedlock((pthread_mutex_t *)h, &ts) == 0 ? pdTRUE : pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t h) { pthread_mutex_unlock((pthread_mutex_t *)h); return pdTRUE; }

/* ------------------------------------------------------------------ watchdog that really resets the process */
static std::atomic<uint32_t> g_wd_last{0};
static std::atomic<int> g_wd_reloads{0};
static uint32_t g_wd_timeout_ms = 0;
static void *wd_thread(void *)
{
    for (;;) {
        sleep_warped_ms(50);
        if ((uint32_t)(millis() - g_wd_last.load()) > g_wd_timeout_ms) {
            printf("SIM: WATCHDOG RESET (no reload for %u ms)\n", (unsigned)(uint32_t)(millis() - g_wd_last.load()));
            fflush(stdout);
            _exit(99);
        }
    }
}
IWatchdogClass IWatchdog;
void IWatchdogClass::begin(uint32_t us)
{
    g_wd_timeout_ms = us / 1000;
    g_wd_last = (uint32_t)millis();
    pthread_t t; pthread_create(&t, nullptr, wd_thread, nullptr); pthread_detach(t);
}
void IWatchdogClass::reload()
{
    g_wd_last = (uint32_t)millis();
    if (++g_wd_reloads % 10 == 0) printf("SIM: WDG_RELOAD %d\n", g_wd_reloads.load());
}
bool IWatchdogClass::isReset(bool) { return getenv("SIM_WAS_WDG") != nullptr; }

/* ------------------------------------------------------------------ Modbus RTU slave emulator (example config) */
static uint16_t crc_modbus(const uint8_t *d, size_t n) { return m2l_crc16_modbus(d, n); }

static bool slave_regs(uint8_t slave, uint8_t func, uint16_t start, uint16_t qty, std::vector<uint16_t> &out)
{
    static const struct { uint8_t slave, func; uint16_t base; std::vector<uint16_t> regs; } T[] = {
        {1, 3, 0, {2305, 6123, 0x0000, 1488, 0xE240, 0x0001}},   /* V 230.5, A 6.123, W 1488, kWh 1234.56 (word order little) */
        {2, 4, 0, {225, 481}},                                   /* 22.5 degC, 48.1 % */
        {3, 3, 100, {0x4148, 0x0000}},                           /* f32 12.5 */
    };
    for (auto &t : T) {
        if (t.slave != slave || t.func != func) continue;
        if (start < t.base || start + qty > t.base + t.regs.size()) return false;
        for (uint16_t i = 0; i < qty; i++) out.push_back(t.regs[start - t.base + i]);
        return true;
    }
    return false;
}

static void slave_handle(const uint8_t *req, size_t n, std::deque<uint8_t> &rx)
{
    if (n < 8 || crc_modbus(req, n - 2) != (uint16_t)(req[n - 2] | (req[n - 1] << 8))) return;
    uint8_t slave = req[0], func = req[1];
    uint16_t start = (uint16_t)((req[2] << 8) | req[3]), qty = (uint16_t)((req[4] << 8) | req[5]);
    if (const char *dead = getenv("SIM_DEAD")) {
        for (const char *p = dead; *p; ) { if (atoi(p) == slave) return; const char *c = strchr(p, ','); if (!c) break; p = c + 1; }
    }
    std::vector<uint8_t> r;
    int es = -1, ec = 0;
    if (const char *e = getenv("SIM_EXC")) sscanf(e, "%d:%d", &es, &ec);
    std::vector<uint16_t> regs;
    if (es == slave) { r = {slave, (uint8_t)(func | 0x80), (uint8_t)ec}; }
    else if (slave_regs(slave, func, start, qty, regs)) {
        r = {slave, func, (uint8_t)(2 * qty)};
        for (uint16_t v : regs) { r.push_back((uint8_t)(v >> 8)); r.push_back((uint8_t)v); }
    } else { r = {slave, (uint8_t)(func | 0x80), 2}; }           /* illegal data address */
    uint16_t c = crc_modbus(r.data(), r.size());
    r.push_back((uint8_t)c); r.push_back((uint8_t)(c >> 8));
    for (uint8_t b : r) rx.push_back(b);
}

/* ------------------------------------------------------------------ UARTs */
enum { ROLE_CONSOLE = 0, ROLE_RS485 = 1, ROLE_LORA = 2 };
struct Chan { pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; std::deque<uint8_t> rx; };
static Chan &chan(int role) { static Chan c[3]; return c[role]; }
static pthread_mutex_t g_out = PTHREAD_MUTEX_INITIALIZER;

static void lora_reader_start()
{
    static bool started = false;
    if (started) return;
    started = true;
    int fd = env_i("SIM_LORA_RX_FD", -1);
    if (fd < 0) return;
    pthread_t t;
    pthread_create(&t, nullptr, [](void *p) -> void * {
        int fd = (int)(intptr_t)p;
        for (;;) {
            uint8_t h[2];
            ssize_t r = 0;
            while (r < 2) { ssize_t k = read(fd, h + r, 2 - r); if (k <= 0) _exit(0); r += k; }
            size_t len = (size_t)((h[0] << 8) | h[1]);
            std::vector<uint8_t> b(len);
            size_t got = 0;
            while (got < len) { ssize_t k = read(fd, b.data() + got, len - got); if (k <= 0) _exit(0); got += (size_t)k; }
            pthread_mutex_lock(&chan(ROLE_LORA).m);
            for (uint8_t x : b) chan(ROLE_LORA).rx.push_back(x);
            pthread_mutex_unlock(&chan(ROLE_LORA).m);
        }
    }, (void *)(intptr_t)fd);
    pthread_detach(t);
}

static void air_send(const uint8_t *d, size_t n)
{
    static int fd = env_i("SIM_LORA_TX_FD", -1);
    if (fd < 0) return;
    std::vector<uint8_t> pkt;
    pkt.push_back((uint8_t)(n >> 8)); pkt.push_back((uint8_t)n);
    pkt.insert(pkt.end(), d, d + n);
    pthread_mutex_lock(&g_out);
    size_t off = 0;
    while (off < pkt.size()) { ssize_t k = write(fd, pkt.data() + off, pkt.size() - off); if (k <= 0) break; off += (size_t)k; }
    pthread_mutex_unlock(&g_out);
}

/* EBYTE E22 configuration-mode emulator (M0 = M1 = 1): C1 read, C0 write, C3 product info. */
static uint8_t g_e22_params[9];
static bool e22_config_mode()
{
    static int m0 = env_i("SIM_M0", -1), m1 = env_i("SIM_M1", -1);
    return m0 >= 0 && m1 >= 0 && g_pin[m0] == HIGH && g_pin[m1] == HIGH;
}
static void e22_respond(const uint8_t *r, size_t n)
{
    pthread_mutex_lock(&chan(ROLE_LORA).m);
    for (size_t i = 0; i < n; i++) chan(ROLE_LORA).rx.push_back(r[i]);
    pthread_mutex_unlock(&chan(ROLE_LORA).m);
}
static void e22_handle(const uint8_t *b, size_t n)
{
    if (getenv("SIM_E22_FAIL")) return;
    if (n == 3 && b[0] == 0xC1 && b[1] == 0 && b[2] == 9) {
        uint8_t r[12] = {0xC1, 0, 9}; memcpy(r + 3, g_e22_params, 9); e22_respond(r, 12);
    } else if (n == 3 && b[0] == 0xC3) {
        const uint8_t r[7] = {0xC3, 0x00, 0x22, 0x01, 0x00, 0x00, 0x00}; e22_respond(r, 7);
    } else if (n == 12 && b[0] == 0xC0 && b[1] == 0 && b[2] == 9) {
        memcpy(g_e22_params, b + 3, 9);
        uint8_t r[12] = {0xC1, 0, 9}; memcpy(r + 3, g_e22_params, 9); e22_respond(r, 12);
    }
}

HardwareSerial Serial(0);
HardwareSerial::HardwareSerial(uint32_t, uint32_t tx) : role_(tx == 9 ? ROLE_RS485 : tx == 38 ? ROLE_LORA : ROLE_CONSOLE), idx_(0)
{
    if (role_ == ROLE_LORA) lora_reader_start();
}
HardwareSerial::HardwareSerial(int id) : role_(id == 2 ? ROLE_LORA : ROLE_CONSOLE), idx_(id)
{
    if (role_ == ROLE_LORA) lora_reader_start();
}
void HardwareSerial::begin(uint32_t, uint32_t, int, int) {}
void HardwareSerial::end() {}
void HardwareSerial::setRxBufferSize(size_t) {}
void HardwareSerial::flush() {}
int HardwareSerial::available()
{
    pthread_mutex_lock(&chan(role_).m); int n = (int)chan(role_).rx.size(); pthread_mutex_unlock(&chan(role_).m); return n;
}
int HardwareSerial::read()
{
    pthread_mutex_lock(&chan(role_).m);
    int v = -1;
    if (!chan(role_).rx.empty()) { v = chan(role_).rx.front(); chan(role_).rx.pop_front(); }
    pthread_mutex_unlock(&chan(role_).m);
    return v;
}
size_t HardwareSerial::write(uint8_t b) { return write(&b, 1); }
size_t HardwareSerial::write(const uint8_t *d, size_t n)
{
    if (role_ == ROLE_CONSOLE) {
        pthread_mutex_lock(&g_out);
        fwrite(d, 1, n, stdout);
        pthread_mutex_unlock(&g_out);
    } else if (role_ == ROLE_RS485) {
        pthread_mutex_lock(&chan(ROLE_RS485).m);
        slave_handle(d, n, chan(ROLE_RS485).rx);
        pthread_mutex_unlock(&chan(ROLE_RS485).m);
    } else if (e22_config_mode()) {
        e22_handle(d, n);
    } else {
        air_send(d, n);
    }
    return n;
}

size_t Print::write(const uint8_t *d, size_t n) { for (size_t i = 0; i < n; i++) write(d[i]); return n; }
size_t Print::print(const char *s) { return write((const uint8_t *)s, strlen(s)); }
size_t Print::println(const char *s) { std::string t(s); t += "\n"; return write((const uint8_t *)t.data(), t.size()); }
size_t Print::println() { return print("\n"); }
int Print::printf(const char *fmt, ...)
{
    char buf[1024]; va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (n > 0) write((const uint8_t *)buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
    return n;
}

/* ------------------------------------------------------------------ WiFi / MQTT stand-ins */
int WiFiClient::available() { return 0; }
int WiFiClient::read() { return -1; }
size_t WiFiClient::write(uint8_t) { return 1; }
void WiFiClientSecure::setCACert(const char *) {}
WiFiClass WiFi;
void WiFiClass::mode(int) {}
void WiFiClass::begin(const char *, const char *) {}
void WiFiClass::setAutoReconnect(bool) {}
int WiFiClass::status() { return WL_CONNECTED; }
int WiFiClass::RSSI() { return -55; }

static bool mqtt_down()
{
    double s, e;
    return env_window("SIM_MQTT_DOWN", &s, &e) && now_s() >= s && now_s() < e;
}
PubSubClient::PubSubClient(WiFiClient &) {}
PubSubClient &PubSubClient::setServer(const char *, uint16_t) { return *this; }
bool PubSubClient::setBufferSize(uint16_t) { return true; }
PubSubClient &PubSubClient::setSocketTimeout(uint16_t) { return *this; }
bool PubSubClient::connected() { if (connected_ && mqtt_down()) { connected_ = false; printf("MQTT: connection lost\n"); } return connected_; }
bool PubSubClient::connect(const char *, const char *, const char *, const char *, uint8_t, bool, const char *)
{
    if (mqtt_down()) return false;
    connected_ = true;
    printf("MQTT: connected\n");
    return true;
}
bool PubSubClient::publish(const char *t, const char *p, bool retain)
{
    if (!connected()) return false;
    pthread_mutex_lock(&g_out);
    printf("PUB%s %s %s\n", retain ? "R" : "", t, p);
    pthread_mutex_unlock(&g_out);
    return true;
}
int PubSubClient::state() { return mqtt_down() ? -2 : 0; }
bool PubSubClient::loop() { return connected(); }

/* ------------------------------------------------------------------ entry point */
extern void setup();
extern void loop();
int main()
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    real_ms();
    setup();
    for (;;) loop();
}
