#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Extended host-protocol page on top of the I2C3 slave transport, carrying the
 * command set the base register map does not support. It sits outside the base
 * ranges so the two do not collide.
 *
 * Register map:
 *   write 0x4000..0x4007  magic "R2RFE_FW" (exactly 8 bytes), opens the page
 *   write 0x4100..0x41FF  command block, auto-increment, word at idx*4
 *   read  0x4008..0x4013  info block: 3 x 32-bit little-endian
 *   read  0x4200..0x421B  RDS report, 28 bytes little-endian
 *
 * The page opens when the 8-byte magic is received and stays open; partial
 * magic writes are rejected. Command writes while the page is closed are
 * ignored and not remembered. The info block and the RDS report are readable
 * without the magic, so a host can discover support before opening the page. A
 * 0xFFFFFFFF word is the "not sent" sentinel: it is ignored and not stored.
 *
 * Info block words:
 *   idx 0, 0x4008  layout version, read-only
 *   idx 1, 0x400C  host audio sample rate in Hz
 *   idx 2, 0x4010  host audio samples per frame
 *
 * RDS report: what the decoder in wide FM receive (sdr_rds.h) has from the tuned
 * station. Read the first byte alone, and the report only when it is 1: a base
 * without it has a single zero byte there, and a read of more bytes than the base
 * has hangs the link. Then read all of it in one transaction, so that it is of one
 * moment. Empty in any other mode and after a retune; a field is zero while it is
 * not known.
 *   0x4200  u8   report layout, 1
 *   0x4201  u8   bit 0 = clock time known, bit 1 = programme name known
 *   0x4202  u16  PI code, the station's identification
 *   0x4204  u32  complete RDS groups received since the station was tuned
 *   0x4208  u32  ms since the clock time was true: it is now UTC plus this
 *   0x420C  u16  UTC year
 *   0x420E  u8   month, 1..12
 *   0x420F  u8   day, 1..31
 *   0x4210  u8   hour
 *   0x4211  u8   minute, at its start (second 0)
 *   0x4212  s8   the station's local time minus UTC, in half hours
 *   0x4213  u8   clock times received since the station was tuned, to 255
 *   0x4214  8 B  programme name as sent, padded with spaces, not terminated
 *
 * Command block words:
 *   idx 0, 0x4100  TX filter: bits 31..16 = HPF edge, bits 15..0 = LPF edge
 *                  (same packing as the base-block RX filter)
 *   idx 1, 0x4104  CESSB: bit0 = enable, bits 8..15 = level in 0.1 dB
 *                  (0..60, clamped)
 *   idx 2, 0x4108  CW peak: bit0 = enable, bits 8..15 = Q in 0.1
 *                  (10..100, clamped).  Default: enabled, Q = 4.
 *   idx 3, 0x410C  stream mode: bits 0..7, 0 = default framing, 1 = custom
 *   idx 4, 0x4110  stream audio routes: bit0 DEMOD, bit1 PLAY, bit2 MIC,
 *                  bit3 TXIN (0 = off)
 *   idx 5, 0x4114  demod stream tap: bits 0..7, 0 = raw demodulated,
 *                  1 = processed audio
 *   idx 6, 0x4118  telemetry profile: bits 0..7, 0 = OEM (default),
 *                  1 = new format. Profile 1 requires custom framing; the
 *                  stream/profile pair may be sent in one transaction. An
 *                  invalid pair (profile 1 with default framing) is held until
 *                  a valid pair arrives.
 *   idx 7, 0x411C  AGC: bits 0..7 = noise threshold delta in dB (0..50,
 *                  clamped); other bits reserved for future AGC settings
 */

int App_HostLinkExt_Init(void);

/*
 * Called from the I2C3 ISR write hook. Returns true when reg belongs to the
 * extended page and was captured; false leaves the address to the base map.
 */
bool App_HostLinkExt_Write(uint16_t reg, const uint8_t *data, size_t len);

/*
 * Called from the I2C3 ISR read hook. Fills dst with the bytes of the info block
 * or the RDS report from reg on and returns the count, or returns 0 when reg is
 * outside both so the base map can answer. Available with the page closed.
 */
size_t App_HostLinkExt_Read(uint16_t reg, uint8_t *dst, size_t cap);
