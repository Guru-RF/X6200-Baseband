#pragma once

#include <stdbool.h>
#include <stdint.h>

int     App_Periph_Init(void);
uint8_t App_Periph_HwRev(void);
bool    App_Periph_PcaOk(void);
bool    App_Periph_AdcOk(void);
