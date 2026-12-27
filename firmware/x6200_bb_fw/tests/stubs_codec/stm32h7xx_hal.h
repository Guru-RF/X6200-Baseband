#pragma once

/* Host stand-in for the HAL types Devices/drv_codec.c names. */

#include <stdint.h>

#define __STATIC_FORCEINLINE static inline

typedef struct {
    volatile uint32_t CYCCNT;
} DWT_Type;

extern DWT_Type *DWT;

typedef struct {
    uint32_t unused;
} GPIO_TypeDef;

typedef enum { GPIO_PIN_RESET = 0, GPIO_PIN_SET } GPIO_PinState;
typedef enum { HAL_OK = 0, HAL_ERROR } HAL_StatusTypeDef;

typedef struct {
    volatile uint32_t NDTR;
} DMA_Stream_TypeDef;

typedef struct {
    void *Instance;
} DMA_HandleTypeDef;

typedef struct {
    DMA_HandleTypeDef *hdmatx;
    uint32_t           ErrorCode;
} I2S_HandleTypeDef;

HAL_StatusTypeDef HAL_I2SEx_TransmitReceive_DMA(I2S_HandleTypeDef *hi2s,
                                                const uint16_t *tx,
                                                uint16_t *rx, uint16_t size);
HAL_StatusTypeDef HAL_I2S_DMAStop(I2S_HandleTypeDef *hi2s);
