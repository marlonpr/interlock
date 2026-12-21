#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Shows moving SIGA/ALTO from the interlock's two contacts, or, with
// CONFIG_SIGA_ALTO_INPUT_BUTTON, from a push button on IN1 that swaps the
// faces on each press. CONFIG_SIGA_ALTO_ENABLE_DEMOS (interlock input only)
// adds the BOOT button's bench modes.
// Never returns. Call from the drawing task after refresh_task() is running.
void run_siga_alto_interlock(void);

#ifdef __cplusplus
}
#endif
