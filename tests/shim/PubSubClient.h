#pragma once
#include "WiFi.h"
class PubSubClient {
public:
    explicit PubSubClient(WiFiClient &);
    PubSubClient &setServer(const char *, uint16_t);
    bool setBufferSize(uint16_t);
    PubSubClient &setSocketTimeout(uint16_t);
    bool connected();
    bool connect(const char *, const char *, const char *, const char *, uint8_t, bool, const char *);
    bool publish(const char *, const char *, bool = false);
    int state();
    bool loop();
private:
    bool connected_ = false;
};
