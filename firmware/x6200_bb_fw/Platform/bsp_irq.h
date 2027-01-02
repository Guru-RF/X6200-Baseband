#pragma once

#include <stdint.h>

#include "stm32h7xx_hal.h"

static inline uint32_t Bsp_Irq_Save(void) {
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    return primask;
}

static inline void Bsp_Irq_Restore(uint32_t primask) {
    __set_PRIMASK(primask);
}

/*
 * Lower-priority critical section. Masks every interrupt with preemption
 * priority >= 1 and leaves priority 0 running. The FPGA tick (PE10/EXTI15_10)
 * is priority 0; priority 1 handlers (ADC monitor DMA1_Stream7, TIM7, TIM4,
 * EXTI3/4, I2C3 EV/ER) are masked here. A PE10 edge is still serviced while
 * this section is held. Use it for data shared with a priority 1 handler; keep
 * Bsp_Irq_Save() for state shared with the FPGA ISR itself.
 *
 * HAL initialises NVIC_PRIORITYGROUP_4 and __NVIC_PRIO_BITS is 4, so the
 * BASEPRI encoding of priority level 1 is 1 << 4 = 0x10. Priority levels
 * numerically >= 0x10 are masked; level 0 (0x00) stays enabled.
 */
#define BSP_IRQ_LOW_BASEPRI (1u << (8u - __NVIC_PRIO_BITS))

static inline uint32_t Bsp_Irq_SaveLow(void) {
    uint32_t basepri = __get_BASEPRI();
    __set_BASEPRI(BSP_IRQ_LOW_BASEPRI);
    __DSB();
    __ISB();
    return basepri;
}

static inline void Bsp_Irq_RestoreLow(uint32_t basepri) {
    __set_BASEPRI(basepri);
    __DSB();
    __ISB();
}

/*
 * Audio critical section. Masks interrupts with preemption priority >= 2 and
 * leaves priority 0/1 running: FPGA tick (PE10/EXTI15_10, priority 0), ADC
 * monitor DMA1_Stream7, TIM7 (TX guard/CW key), TIM4 (hand-mic key) and
 * EXTI3/4 (CW paddle) at priority 1. Audio DMA1_Stream0/5 (priority 2) and
 * peripheral handlers below it are masked.
 *
 * Use it only for state touched by audio ISRs and handlers of priority >= 2.
 * State read or written by a priority 0/1 handler must stay under
 * Bsp_Irq_SaveLow() or Bsp_Irq_Save().
 */
#define BSP_IRQ_AUDIO_BASEPRI (2u << (8u - __NVIC_PRIO_BITS))

static inline uint32_t Bsp_Irq_SaveAudio(void) {
    uint32_t basepri = __get_BASEPRI();
    __set_BASEPRI(BSP_IRQ_AUDIO_BASEPRI);
    __DSB();
    __ISB();
    return basepri;
}

static inline void Bsp_Irq_RestoreAudio(uint32_t basepri) {
    __set_BASEPRI(basepri);
    __DSB();
    __ISB();
}
