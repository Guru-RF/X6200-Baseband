#include "bsp_log.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "bsp_irq.h"
#include "bsp_uart.h"

#define BSP_LOG_RING_SIZE      4096u
#define BSP_LOG_RING_MASK      (BSP_LOG_RING_SIZE - 1u)
#define BSP_LOG_LINE_MAX       256u
#define BSP_LOG_RETAINED_MAGIC 0x4C4F4731u

/* The ring lives in RAM_D2, which startup does not zero and a warm reset keeps
 * intact, so the tail of the previous boot can be drained before logging
 * resumes. A magic pair distinguishes it from first-boot garbage. */
typedef struct {
    uint8_t           ring[BSP_LOG_RING_SIZE];
    volatile uint16_t head;
    volatile uint16_t tail;
    uint32_t          magic;
    uint32_t          magic_inv;
} BspLogRetained;

static BspLogRetained s_log
    __attribute__((section(".dma_d2"), aligned(32)));

static volatile uint16_t s_tx_len;
static volatile int      s_tx_active;
static volatile bool     s_flushing;
static volatile size_t   s_dropped;

static void log_pump(void);

static int log_emit_sync(const char *data, size_t len) {
    return Bsp_Uart_Write(BSP_UART_DEBUG, (const uint8_t *)data, len);
}

static void log_dump_previous(uint16_t tail, uint16_t head) {
    static const char header[] = "\r\n--- previous boot log ---\r\n";
    static const char footer[] = "\r\n--- end previous boot log ---\r\n";

    (void)log_emit_sync(header, sizeof(header) - 1u);
    while (tail != head) {
        uint16_t chunk = (head > tail) ? (uint16_t)(head - tail)
                                       : (uint16_t)(BSP_LOG_RING_SIZE - tail);
        (void)log_emit_sync((const char *)&s_log.ring[tail], chunk);
        tail = (uint16_t)((tail + chunk) & BSP_LOG_RING_MASK);
    }
    (void)log_emit_sync(footer, sizeof(footer) - 1u);
}

static void log_tx_done(int status, void *ctx) {
    (void)ctx;
    uint32_t irq = Bsp_Irq_SaveLow();
    if (status != 0) {
        s_dropped += s_tx_len;
    }
    s_log.tail = (uint16_t)((s_log.tail + s_tx_len) & BSP_LOG_RING_MASK);
    s_tx_len = 0;
    s_tx_active = 0;
    Bsp_Irq_RestoreLow(irq);
    log_pump();
}

static void log_pump(void) {
    uint32_t irq = Bsp_Irq_SaveLow();
    if (s_flushing || s_tx_active || s_log.head == s_log.tail) {
        Bsp_Irq_RestoreLow(irq);
        return;
    }
    uint16_t tail = s_log.tail;
    uint16_t chunk = (s_log.head > tail) ? (uint16_t)(s_log.head - tail)
                                         : (uint16_t)(BSP_LOG_RING_SIZE - tail);
    s_tx_len = chunk;
    s_tx_active = 1;
    Bsp_Irq_RestoreLow(irq);

    if (Bsp_Uart_WriteAsync(BSP_UART_DEBUG, &s_log.ring[tail], chunk,
                            log_tx_done, 0) != 0) {
        uint32_t irq2 = Bsp_Irq_SaveLow();
        s_tx_len = 0;
        s_tx_active = 0;
        Bsp_Irq_RestoreLow(irq2);
    }
}

static void log_push(const char *data, size_t len) {
    uint32_t irq  = Bsp_Irq_SaveLow();
    uint16_t head = s_log.head;
    uint16_t tail = s_log.tail;
    uint16_t free = (uint16_t)((tail - head - 1u) & BSP_LOG_RING_MASK);
    size_t   take = len < free ? len : free;

    if (len > take) {
        s_dropped += len - take;
    }
    if (take != 0u) {
        uint16_t first = (uint16_t)(BSP_LOG_RING_SIZE - head);

        if (first > take) {
            first = (uint16_t)take;
        }
        memcpy(&s_log.ring[head], data, first);
        if (take > first) {
            memcpy(s_log.ring, data + first, take - first);
        }
        s_log.head = (uint16_t)((head + take) & BSP_LOG_RING_MASK);
    }
    Bsp_Irq_RestoreLow(irq);
    log_pump();
}

int Bsp_Log_Init(void) {
    bool     have_prev = s_log.magic == BSP_LOG_RETAINED_MAGIC &&
                         s_log.magic_inv == ~BSP_LOG_RETAINED_MAGIC;
    uint16_t prev_head = s_log.head;
    uint16_t prev_tail = s_log.tail;

    if (have_prev && prev_head < BSP_LOG_RING_SIZE &&
        prev_tail < BSP_LOG_RING_SIZE && prev_head != prev_tail) {
        log_dump_previous(prev_tail, prev_head);
    }

    uint32_t irq = Bsp_Irq_SaveLow();
    s_log.head = 0;
    s_log.tail = 0;
    s_tx_len = 0;
    s_tx_active = 0;
    s_flushing = false;
    s_dropped = 0;
    s_log.magic_inv = ~BSP_LOG_RETAINED_MAGIC;
    s_log.magic = BSP_LOG_RETAINED_MAGIC;
    Bsp_Irq_RestoreLow(irq);
    return 0;
}

void Bsp_Log_Flush(void) {
    uint32_t irq = Bsp_Irq_SaveLow();
    uint16_t tail = s_log.tail;
    bool     had_tx = s_tx_active != 0;

    s_flushing = true;
    s_tx_active = 0;
    s_tx_len = 0;
    Bsp_Irq_RestoreLow(irq);

    if (had_tx) {
        (void)Bsp_Uart_AbortTx(BSP_UART_DEBUG);
    }

    for (;;) {
        irq = Bsp_Irq_SaveLow();
        uint16_t head = s_log.head;
        Bsp_Irq_RestoreLow(irq);
        if (tail == head) {
            break;
        }
        uint16_t chunk = (head > tail) ? (uint16_t)(head - tail)
                                       : (uint16_t)(BSP_LOG_RING_SIZE - tail);
        if (log_emit_sync((const char *)&s_log.ring[tail], chunk) != 0) {
            break;
        }
        tail = (uint16_t)((tail + chunk) & BSP_LOG_RING_MASK);
        irq = Bsp_Irq_SaveLow();
        s_log.tail = tail;
        Bsp_Irq_RestoreLow(irq);
    }

    irq = Bsp_Irq_SaveLow();
    s_log.tail = s_log.head;
    s_flushing = false;
    s_tx_active = 0;
    Bsp_Irq_RestoreLow(irq);
}

int Bsp_Log_Write(const char *data, size_t len) {
    if (data == 0 || len == 0) {
        return -1;
    }
    log_push(data, len);
    return 0;
}

int Bsp_Log_WriteStr(const char *str) {
    if (str == 0) {
        return -1;
    }
    size_t len = 0;
    while (str[len] != '\0') {
        len++;
    }
    log_push(str, len);
    return 0;
}

int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...) {
    char        line[BSP_LOG_LINE_MAX];
    const char *t;
    char        lc;
    va_list     ap;
    int         n;
    int         m;
    size_t      used;

    if (fmt == 0) {
        return -1;
    }

    switch (level) {
    case BSP_LOG_ERROR: lc = 'E'; break;
    case BSP_LOG_WARN:  lc = 'W'; break;
    case BSP_LOG_INFO:  lc = 'I'; break;
    case BSP_LOG_DEBUG: lc = 'D'; break;
    case BSP_LOG_TRACE: lc = 'T'; break;
    default:            return -1;
    }

    t = (tag != 0 && tag[0] != '\0') ? tag : "?";

    n = snprintf(line, sizeof(line), "[%c][%s] ", lc, t);
    if (n < 0) {
        return -1;
    }
    if ((size_t)n >= sizeof(line)) {
        n = (int)(sizeof(line) - 1u);
    }

    va_start(ap, fmt);
    m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    if (m < 0) {
        return -1;
    }

    used = (size_t)n;
    if ((size_t)m < sizeof(line) - used) {
        used += (size_t)m;
    } else {
        used = sizeof(line) - 1u;
    }

    if (used + 2u <= sizeof(line)) {
        line[used++] = '\r';
        line[used++] = '\n';
    }

    log_push(line, used);
    return 0;
}

size_t Bsp_Log_Dropped(void) {
    return s_dropped;
}
