#pragma once
/* Copy to secrets.h (git-ignored) and fill in. */
#define WIFI_SSID   "your-ssid"
#define WIFI_PASS   "your-password"
#define MQTT_HOST   "192.168.1.10"      /* must match the name/IP given to backend/gen-certs.sh when TLS is on */
#define MQTT_PORT   1883                /* 8883 with TLS */
#define MQTT_USER   "gw01"              /* = gateway.id in config/devices.yaml (the broker ACL allows m2l/<user>/#) */
#define MQTT_PASS   "change-me"         /* MQTT_GATEWAY_PASSWORD from backend/.env */

/* Uncomment after running backend/gen-certs.sh (also switch MQTT_PORT to 8883): */
/* #define MQTT_TLS 1 */
