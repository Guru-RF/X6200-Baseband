#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "app_tx_latch.h"

static int s_failures;

static void check(bool cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        s_failures++;
    }
}

int main(void) {
    App_TxLatch_Init();
    check(App_TxLatch_IsBlocked(), "not ready before seal");
    check(App_TxLatch_GetFaults() == APP_TX_LATCH_FAULT_ALL,
          "all reasons latched at start");

    App_TxLatch_Report(APP_TX_LATCH_FAULT_CALIB, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_FPGA, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PCA9535, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_ADC, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS_REV, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PROTECT, true);
    check(App_TxLatch_IsBlocked(), "not ready before seal even with no faults");
    check(App_TxLatch_GetFaults() == 0u, "all reasons cleared by success");

    App_TxLatch_Seal();
    check(!App_TxLatch_IsBlocked(), "ready after seal with no faults");

    App_TxLatch_Init();
    App_TxLatch_Report(APP_TX_LATCH_FAULT_CALIB, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_FPGA, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PCA9535, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_ADC, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS_REV, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PROTECT, false);
    App_TxLatch_Seal();
    check(App_TxLatch_IsBlocked(), "failed reason blocks ready");
    check(App_TxLatch_GetFaults() == APP_TX_LATCH_FAULT_PROTECT,
          "failed reason is reported");

    App_TxLatch_Report(APP_TX_LATCH_FAULT_PROTECT, true);
    check(App_TxLatch_IsBlocked(),
          "success after seal does not clear a latched reason");

    App_TxLatch_Report(APP_TX_LATCH_FAULT_FPGA, false);
    check((App_TxLatch_GetFaults() &
           APP_TX_LATCH_FAULT_FPGA) != 0u,
          "failure after seal still latches");

    return s_failures == 0 ? 0 : 1;
}
