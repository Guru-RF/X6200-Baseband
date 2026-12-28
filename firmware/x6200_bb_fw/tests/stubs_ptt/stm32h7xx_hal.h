#pragma once

/* Host stand-in for the HAL names App/app_ptt.c and App/app_radio.c use.
 * BASEPRI and PRIMASK are variables, so the real bsp_irq.h runs and the test is
 * told each time interrupts may be let in again. */

#include <stdint.h>

#ifndef __STATIC_FORCEINLINE
#define __STATIC_FORCEINLINE static inline
#endif

typedef struct {
    volatile uint32_t CYCCNT;
} DWT_Type;

extern DWT_Type *DWT;

typedef struct {
    uint32_t unused;
} GPIO_TypeDef;

typedef enum { GPIO_PIN_RESET = 0, GPIO_PIN_SET } GPIO_PinState;

extern GPIO_TypeDef g_test_gpio;

#define GPIOB       (&g_test_gpio)
#define GPIOG       (&g_test_gpio)
#define GPIOH       (&g_test_gpio)
#define GPIO_PIN_5  ((uint16_t)0x0020u)
#define GPIO_PIN_6  ((uint16_t)0x0040u)
#define GPIO_PIN_12 ((uint16_t)0x1000u)
#define GPIO_PIN_13 ((uint16_t)0x2000u)
#define GPIO_PIN_15 ((uint16_t)0x8000u)

#define __NVIC_PRIO_BITS 4u

extern uint32_t g_test_basepri;
extern uint32_t g_test_primask;
void test_irq_mask_changed(void);

static inline uint32_t __get_BASEPRI(void) { return g_test_basepri; }
static inline uint32_t __get_PRIMASK(void) { return g_test_primask; }
static inline void __disable_irq(void) { g_test_primask = 1u; }
static inline void __DSB(void) {}
static inline void __ISB(void) {}

static inline void __set_BASEPRI(uint32_t value) {
    g_test_basepri = value;
    test_irq_mask_changed();
}

static inline void __set_PRIMASK(uint32_t value) {
    g_test_primask = value;
    test_irq_mask_changed();
}
