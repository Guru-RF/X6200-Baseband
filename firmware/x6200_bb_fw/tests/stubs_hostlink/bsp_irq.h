#pragma once
#include <stdint.h>
/* A test that sets this hears when the host link's interrupt is masked (1) and
 * let in again (0). Weak, so that a test without it links too. */
__attribute__((weak)) void (*g_test_irq_hook)(int masked);
static inline uint32_t Bsp_Irq_SaveLow(void)
{ if (g_test_irq_hook != 0) { g_test_irq_hook(1); } return 0u; }
static inline void Bsp_Irq_RestoreLow(uint32_t basepri)
{ (void)basepri; if (g_test_irq_hook != 0) { g_test_irq_hook(0); } }
static inline uint32_t Bsp_Irq_SaveAudio(void) { return 0u; }
static inline void Bsp_Irq_RestoreAudio(uint32_t basepri) { (void)basepri; }
