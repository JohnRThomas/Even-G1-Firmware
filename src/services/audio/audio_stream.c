/*
 * The microphone stream's start request to the main() loop.
 */
#include <zephyr/kernel.h>

#include "system/glasses_state.h"
#include "services/audio/audio_stream.h"

/*
 * Asks the main() loop to (re)start the DMIC stream: sets bit 2 of
 * GlassesState.pending and gives main_sem; main() answers that bit with
 * dmic_stream_start().  Always returns 0.
 */
int request_dmic_stream_start(void)
{
	if (!(get_dashboard_state()->pending & BIT(2))) {
		get_dashboard_state()->pending |= BIT(2);
		k_sem_give(&get_dashboard_state()->main_sem);
	}
	return 0;
}
