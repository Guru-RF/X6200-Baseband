#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BSP_I2C_BUS_1 = 0,
    BSP_I2C_BUS_2,
    BSP_I2C_BUS_3,
    BSP_I2C_BUS_4,
    BSP_I2C_BUS_COUNT
} BspI2cBus;

int Bsp_I2c_Write(BspI2cBus bus, uint8_t addr, const uint8_t *data, size_t len);
int Bsp_I2c_Read(BspI2cBus bus, uint8_t addr, uint8_t *data, size_t len);
int Bsp_I2c_WriteRead(BspI2cBus bus, uint8_t addr,
                      const uint8_t *tx, size_t tx_len,
                      uint8_t *rx, size_t rx_len);

/* Timeout variants: identical to the calls above but with an explicit HAL
 * timeout in milliseconds instead of an unbounded wait. They exist so a
 * device driver can bound a transfer (and avoid a system hang if a slave
 * holds SCL) without changing the bus configuration. */
int Bsp_I2c_WriteTimeout(BspI2cBus bus, uint8_t addr,
                         const uint8_t *data, size_t len,
                         uint32_t timeout_ms);
int Bsp_I2c_WriteReadTimeout(BspI2cBus bus, uint8_t addr,
                             const uint8_t *tx, size_t tx_len,
                             uint8_t *rx, size_t rx_len,
                             uint32_t timeout_ms);

/*
 * Asynchronous register access on I2C2, owned by the protection path.
 *
 * The synchronous calls above block on the HAL; on I2C2 that stall cannot
 * survive a preemption by the deferred NR handler, because the I2C2 event ISR
 * is not serviced during the stall and the byte is lost. These calls instead
 * hand every byte to the I2C2 event ISR (priority above NR), so a transfer
 * completes regardless of what preempts the caller. Bsp_I2c2_Start() returns
 * immediately; the completion callback runs in the I2C2 event/error ISR.
 *
 * Only one transfer may be in flight; a second Start() is refused. The caller
 * owns the buffers until the callback runs. On an immediate Start() failure
 * (bus busy or HAL refused the request) the callback does not run and the
 * negative return must be handled by the caller.
 */
typedef void (*BspI2cDoneFn)(int status, void *ctx);

int  Bsp_I2c2_Start(uint8_t addr, const uint8_t *tx, size_t tx_len,
                    uint8_t *rx, size_t rx_len,
                    BspI2cDoneFn done, void *ctx);
bool Bsp_I2c2_Busy(void);

/* Release a stuck transfer (the HAL state machine dropped mid-flight). Used on
 * the power-off path, which then uses the synchronous calls above. */
void Bsp_I2c2_Abort(void);

/* Forwarded by the shared HAL error callback (see bsp_i2c_slave.c). */
void Bsp_I2c2_ErrorHandler(void);
