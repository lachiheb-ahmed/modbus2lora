#pragma once
#include <stdint.h>
struct IWatchdogClass { void begin(uint32_t); void reload(); bool isReset(bool = false); };
extern IWatchdogClass IWatchdog;
