/*
 * Phone protocol: onboarding (0x10), what the rest of the firmware asks of it.
 */
#ifndef G2_SVC_ONBOARDING_H_
#define G2_SVC_ONBOARDING_H_

#include <stdbool.h>

/* The app's onboarding runs (START_UP .. FINISH): the G2's test 0x46d4a8, which keeps the
 * both-bars hold and the menu gesture off. Any thread. */
bool onboarding_running(void);

#endif /* G2_SVC_ONBOARDING_H_ */
