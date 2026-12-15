#pragma once

/* ALC/TX diagnostic logging probe, compiled in only when APP_ALC_PROBE is
 * enabled (see app_alc.h). It logs ramp-probe internals and regulation state at
 * INFO once per TX, for investigating power-delivery problems. Disabled it is a
 * no-op, registered the same way from App_Main. */
void App_AlcProbe_Init(void);
