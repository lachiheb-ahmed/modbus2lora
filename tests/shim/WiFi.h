#pragma once
#include "Arduino.h"
enum { WL_CONNECTED = 3 };
enum { WIFI_STA = 1 };
class WiFiClient : public Stream {
public:
    int available() override;
    int read() override;
    size_t write(uint8_t) override;
};
struct WiFiClass {
    void mode(int);
    void begin(const char *, const char *);
    void setAutoReconnect(bool);
    int status();
    int RSSI();
};
extern WiFiClass WiFi;
struct EspClass { uint64_t getEfuseMac(); uint32_t getFreeHeap(); void restart(); };
extern EspClass ESP;
