/*
 * Phone protocol: onboarding (0x10), what the rest of the firmware asks of it.
 */
#ifndef G2_SVC_ONBOARDING_H_
#define G2_SVC_ONBOARDING_H_

#include <stdbool.h>
#include <stdint.h>

/* The app's onboarding runs (START_UP .. FINISH): the G2's test 0x46d4a8, which keeps the
 * both-bars hold and the menu gesture off. Any thread. */
bool onboarding_running(void);

/* Wear detection went from off to on: the app of a running onboarding is told the wear
 * state. The phone link's thread. */
void onboarding_wear_detection_on(void);

/* The glasses went on to another step by themselves at the end of the touch tutorial
 * (ui/screens/ui_onboarding.c): the app is told with a CONFIG push of that processId; FINISH
 * also ends the onboarding. Master, any thread. */
void onboarding_progress(uint8_t process);

#endif /* G2_SVC_ONBOARDING_H_ */
