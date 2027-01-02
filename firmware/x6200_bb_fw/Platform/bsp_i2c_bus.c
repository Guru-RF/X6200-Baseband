#include "bsp_i2c_bus.h"

#include <stddef.h>

#include "bsp_irq.h"
#include "i2c.h"

/* Immediate refusal for a synchronous I2C2 transfer while the async path owns
 * the bus (or the reverse). Negative, like the other bus error codes. */
#define BSP_I2C_BUS2_BUSY (-4)

/* Async I2C2 state, shared between the TIM6 protection tick that starts a
 * transfer and the I2C2 event/error ISR that completes it. */
static struct {
    uint8_t      addr8;
    uint8_t     *rx;
    size_t       rx_len;
    BspI2cDoneFn done;
    void        *ctx;
    bool         busy;
} s_x2;

static I2C_HandleTypeDef *bus_handle(BspI2cBus bus) {
    switch (bus) {
    case BSP_I2C_BUS_1: return &hi2c1;
    case BSP_I2C_BUS_2: return &hi2c2;
    case BSP_I2C_BUS_3: return &hi2c3;
    case BSP_I2C_BUS_4: return &hi2c4;
    default:            return 0;
    }
}

/* True when a synchronous call must be refused: the async owner has a transfer
 * in flight on I2C2. */
static bool bus_busy_denied(BspI2cBus bus) {
    return bus == BSP_I2C_BUS_2 && s_x2.busy;
}

/* Clear the in-flight state and hand the result to the owner. The owner may
 * start the next transfer from the callback, so the state is cleared first. */
static void i2c2_finish(int status) {
    BspI2cDoneFn done = s_x2.done;
    void        *ctx  = s_x2.ctx;

    s_x2.busy = false;
    s_x2.done = 0;
    s_x2.ctx  = 0;
    if (done != 0) {
        done(status, ctx);
    }
}

int Bsp_I2c2_Start(uint8_t addr, const uint8_t *tx, size_t tx_len,
                   uint8_t *rx, size_t rx_len,
                   BspI2cDoneFn done, void *ctx) {
    if (s_x2.busy || (tx_len == 0u && rx_len == 0u)) {
        return -1;
    }
    s_x2.addr8  = (uint8_t)(addr << 1);
    s_x2.rx     = rx;
    s_x2.rx_len = rx_len;
    s_x2.done   = done;
    s_x2.ctx    = ctx;
    s_x2.busy   = true;

    if (tx_len != 0u) {
        if (HAL_I2C_Master_Transmit_IT(&hi2c2, s_x2.addr8, (uint8_t *)tx,
                                       (uint16_t)tx_len) != HAL_OK) {
            s_x2.busy = false;
            s_x2.done = 0;
            s_x2.ctx  = 0;
            return -2;
        }
        return 0;
    }
    if (HAL_I2C_Master_Receive_IT(&hi2c2, s_x2.addr8, rx,
                                  (uint16_t)rx_len) != HAL_OK) {
        s_x2.busy = false;
        s_x2.done = 0;
        s_x2.ctx  = 0;
        return -2;
    }
    return 0;
}

bool Bsp_I2c2_Busy(void) {
    return s_x2.busy;
}

void Bsp_I2c2_Abort(void) {
    if (!s_x2.busy) {
        return;
    }
    uint32_t basepri = Bsp_Irq_SaveAudio();
    s_x2.busy = false;
    s_x2.done = 0;
    s_x2.ctx  = 0;
    HAL_I2C_DeInit(&hi2c2);
    HAL_NVIC_ClearPendingIRQ(I2C2_EV_IRQn);
    HAL_NVIC_ClearPendingIRQ(I2C2_ER_IRQn);
    MX_I2C2_Init();
    Bsp_Irq_RestoreAudio(basepri);
}

/* Master IT completion: the pointer write finished, start the read phase (if
 * any) with a repeated start, or finish a pure write. */
void HAL_I2C_MasterTxCpltCallback(I2C_HandleTypeDef *hi2c) {
    if (hi2c->Instance != I2C2 || !s_x2.busy) {
        return;
    }
    if (s_x2.rx_len != 0u) {
        if (HAL_I2C_Master_Receive_IT(&hi2c2, s_x2.addr8, s_x2.rx,
                                      (uint16_t)s_x2.rx_len) != HAL_OK) {
            i2c2_finish(-2);
        }
        return;
    }
    i2c2_finish(0);
}

void HAL_I2C_MasterRxCpltCallback(I2C_HandleTypeDef *hi2c) {
    if (hi2c->Instance != I2C2 || !s_x2.busy) {
        return;
    }
    i2c2_finish(0);
}

/* Called from the shared HAL error callback (bsp_i2c_slave.c) when the faulted
 * instance is I2C2. */
void Bsp_I2c2_ErrorHandler(void) {
    if (s_x2.busy) {
        i2c2_finish(-3);
    }
}

int Bsp_I2c_Write(BspI2cBus bus, uint8_t addr, const uint8_t *data, size_t len) {
    I2C_HandleTypeDef *h = bus_handle(bus);
    if (h == 0) {
        return -1;
    }
    if (bus_busy_denied(bus)) {
        return BSP_I2C_BUS2_BUSY;
    }
    return HAL_I2C_Master_Transmit(h, (uint16_t)(addr << 1), (uint8_t *)data,
                                   (uint16_t)len, HAL_MAX_DELAY) == HAL_OK ? 0 : -2;
}

int Bsp_I2c_Read(BspI2cBus bus, uint8_t addr, uint8_t *data, size_t len) {
    I2C_HandleTypeDef *h = bus_handle(bus);
    if (h == 0) {
        return -1;
    }
    if (bus_busy_denied(bus)) {
        return BSP_I2C_BUS2_BUSY;
    }
    return HAL_I2C_Master_Receive(h, (uint16_t)(addr << 1), data,
                                  (uint16_t)len, HAL_MAX_DELAY) == HAL_OK ? 0 : -2;
}

int Bsp_I2c_WriteRead(BspI2cBus bus, uint8_t addr,
                      const uint8_t *tx, size_t tx_len,
                      uint8_t *rx, size_t rx_len) {
    I2C_HandleTypeDef *h = bus_handle(bus);
    if (h == 0) {
        return -1;
    }
    if (bus_busy_denied(bus)) {
        return BSP_I2C_BUS2_BUSY;
    }
    if (HAL_I2C_Master_Transmit(h, (uint16_t)(addr << 1), (uint8_t *)tx,
                                (uint16_t)tx_len, HAL_MAX_DELAY) != HAL_OK) {
        return -2;
    }
    if (rx_len == 0) {
        return 0;
    }
    return HAL_I2C_Master_Receive(h, (uint16_t)(addr << 1), rx,
                                  (uint16_t)rx_len,
                                  HAL_MAX_DELAY) == HAL_OK ? 0 : -3;
}

int Bsp_I2c_WriteTimeout(BspI2cBus bus, uint8_t addr, const uint8_t *data,
                         size_t len, uint32_t timeout_ms) {
    I2C_HandleTypeDef *h = bus_handle(bus);
    if (h == 0) {
        return -1;
    }
    if (bus_busy_denied(bus)) {
        return BSP_I2C_BUS2_BUSY;
    }
    return HAL_I2C_Master_Transmit(h, (uint16_t)(addr << 1), (uint8_t *)data,
                                   (uint16_t)len, timeout_ms) == HAL_OK ? 0 : -2;
}

int Bsp_I2c_WriteReadTimeout(BspI2cBus bus, uint8_t addr,
                             const uint8_t *tx, size_t tx_len,
                             uint8_t *rx, size_t rx_len,
                             uint32_t timeout_ms) {
    I2C_HandleTypeDef *h = bus_handle(bus);
    if (h == 0) {
        return -1;
    }
    if (bus_busy_denied(bus)) {
        return BSP_I2C_BUS2_BUSY;
    }
    if (HAL_I2C_Master_Transmit(h, (uint16_t)(addr << 1), (uint8_t *)tx,
                                (uint16_t)tx_len, timeout_ms) != HAL_OK) {
        return -2;
    }
    if (rx_len == 0) {
        return 0;
    }
    return HAL_I2C_Master_Receive(h, (uint16_t)(addr << 1), rx,
                                  (uint16_t)rx_len,
                                  timeout_ms) == HAL_OK ? 0 : -3;
}
