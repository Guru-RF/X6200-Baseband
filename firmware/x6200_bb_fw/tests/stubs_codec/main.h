#pragma once

#include "stm32h7xx_hal.h"

extern GPIO_TypeDef g_test_gpiob;

#define CODEC_RESET_Pin       ((uint16_t)0x0400u)
#define CODEC_RESET_GPIO_Port (&g_test_gpiob)
