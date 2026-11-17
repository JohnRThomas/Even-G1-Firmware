/*
 * Declarations of ui_onboarding.c: the G1's binding tip (screen 14) and the page of the app's
 * onboarding (a G2's onboarding app 0x10, a hub page).
 */
#ifndef G1_UI_SCREENS_UI_ONBOARDING_H_
#define G1_UI_SCREENS_UI_ONBOARDING_H_

#include "ui/screens/ui.h"

extern uint8_t onboarding_shown_sub_step; /* onboarding sub-step shown (slave_display_thread) */
int init_onboarding_info(void);
void onboarding_request_redraw(void);
void onboarding_draw_static_page(int event);
void onboarding_draw_animated_page(int event);
int ui_onboarding_task(struct jbd_panel_context *panel, void *arg, int event);
int onboarding_sync_data(const uint8_t *data, uint32_t len);
void onboarding_deactivate(void);

/*
 * The app's onboarding page. The master runs it: the app's steps (svc_onboarding.c), the
 * wearer's gestures, its own timing; the page reaches the left lens as the hub's page, and
 * both lenses draw it from what that page carries.
 */
/* CONFIG of the app: processId (eOnboardingProcessId 1..4) and the touchProcess's
 * subProcessId (0: none). FINISH closes the page. Master, any thread. */
void onboarding_page_config(uint8_t process, uint8_t touch);
/* A gesture (ui/input.h) while the page is in front: true when the page took it (it takes
 * every gesture but the ten taps). Master, the input thread. */
bool onboarding_page_gesture(uint8_t event, uint8_t bar);
/* dashboard_g2.c, the page's backdrop: a value that changes with what the page shows, and the
 * picture (display thread, the hub's lock held). */
uint32_t onboarding_picture_now(void);
void onboarding_picture_draw(void);

#endif /* G1_UI_SCREENS_UI_ONBOARDING_H_ */
