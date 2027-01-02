#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Power domain: PMIC rail bring-up and the software power-off sequence.
 * The button scan, the auto-off countdown and the shutdown timing run in the
 * 10 ms TIM6 protection tick (App_Power_Tick). The blocking phase 0 runs in the
 * main loop through a scheduler event, with a TIM6 timeout fallback so
 * power-off stays reachable when the main loop is stuck.
 */

int App_Power_Init(void);

/*
 * Request a software power-off. Sources: power-button long press
 * (BOARD_POWER_KEY_OFF_MS), the auto-off countdown (host-link idle or
 * battery warning) and host command 0x8009 on that link. One-shot: later
 * calls are ignored once the sequence has started. May be called from the
 * main loop or an ISR; the TIM6 tick starts the sequence and hands blocking
 * phase 0 to the main loop.
 */
void App_PowerOff_Request(void);

/* 10 ms tick from the TIM6 protection callback (ISR context). */
void App_Power_Tick(void);

/* Host-link activity ("host alive"): re-arms the host-idle timer and clears
 * the host-lost indication. Called from the per-frame handler of the I2C host
 * protocol. */
void App_Power_NotifyHostFrame(void);

/* True while no host frame arrived for BOARD_HOST_IDLE_MS; cleared by the
 * next App_Power_NotifyHostFrame(). */
bool App_Power_IsHostIdle(void);

/* Remaining auto-off countdown in seconds (0..BOARD_AUTO_OFF_COUNTDOWN_S);
 * reads the counter driven by auto_off_tick. */
uint16_t App_Power_GetCountdownS(void);

/* True while the auto-off arming condition holds (host idle for
 * BOARD_HOST_IDLE_MS or the battery warning), including the grace phase.
 * False once the power-off sequence has started. */
bool App_Power_IsAutoOffActive(void);

/* True once the power-off sequence has started (phase 0 pending or running,
 * including the settle window before the final cut). */
bool App_Power_IsShuttingDown(void);
