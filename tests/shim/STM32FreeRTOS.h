#pragma once
#include "freertos_min.h"
void NVIC_SystemReset();
uint32_t HAL_GetUIDw0();
uint32_t HAL_GetUIDw1();
uint32_t HAL_GetUIDw2();
