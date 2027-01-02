#include "app_tx_latch.h"

static uint32_t s_faults;
static bool     s_sealed;

void App_TxLatch_Init(void) {
    s_faults = APP_TX_LATCH_FAULT_ALL;
    s_sealed = false;
}

void App_TxLatch_Report(uint32_t fault, bool ok) {
    if (!ok) {
        s_faults |= fault;
        return;
    }
    if (!s_sealed) {
        s_faults &= ~fault;
    }
}

void App_TxLatch_Seal(void) {
    s_sealed = true;
}

bool App_TxLatch_IsBlocked(void) {
    return !s_sealed || s_faults != 0u;
}

uint32_t App_TxLatch_GetFaults(void) {
    return s_faults;
}
