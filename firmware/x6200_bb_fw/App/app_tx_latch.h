#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Boot TX latch. It holds TX blocked while the boot subsystems initialize and
 * fails safe: every reason starts latched, each init step clears its reason on
 * success, and App_TxLatch_Seal() fixes the boot result. Success cannot clear
 * a reason after the seal; a failure always latches. Main-loop context only.
 */
#define APP_TX_LATCH_FAULT_CALIB        (1u << 0)
#define APP_TX_LATCH_FAULT_FPGA         (1u << 1)
#define APP_TX_LATCH_FAULT_PCA9535      (1u << 2)
#define APP_TX_LATCH_FAULT_ADC          (1u << 3)
#define APP_TX_LATCH_FAULT_PA_BIAS      (1u << 4)
#define APP_TX_LATCH_FAULT_PA_BIAS_REV  (1u << 5)
#define APP_TX_LATCH_FAULT_PROTECT      (1u << 6)
#define APP_TX_LATCH_FAULT_ALL       \
    (APP_TX_LATCH_FAULT_CALIB | APP_TX_LATCH_FAULT_FPGA |     \
     APP_TX_LATCH_FAULT_PCA9535 | APP_TX_LATCH_FAULT_ADC |    \
     APP_TX_LATCH_FAULT_PA_BIAS | APP_TX_LATCH_FAULT_PA_BIAS_REV | \
     APP_TX_LATCH_FAULT_PROTECT)

void     App_TxLatch_Init(void);
void     App_TxLatch_Report(uint32_t fault, bool ok);
void     App_TxLatch_Seal(void);
bool     App_TxLatch_IsBlocked(void);
uint32_t App_TxLatch_GetFaults(void);
