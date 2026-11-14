/*
 * Screen ids: GlassesState.dashboard_mode (the same byte as sync.screen_id), the task ids of
 * the task status (services/tasks) and the cases of ui_task_handler() and the screen loops.
 */
#ifndef G1_UI_SCREEN_IDS_H_
#define G1_UI_SCREEN_IDS_H_

enum screen_id {
	SCREEN_IDLE = 0,
	SCREEN_WAIT_HEAD_DOWN = 1,
	SCREEN_COUNTDOWN = 2,
	SCREEN_DEMO_IMAGE = 3,
	SCREEN_NOTIFICATION = 4,
	SCREEN_NEW_MESSAGE = 5,
	SCREEN_DASHBOARD = 6,
	SCREEN_DO_NOT_DISTURB = 7,
	SCREEN_SCHEDULE = 8,
	SCREEN_TELEPROMPTER = 9,
	SCREEN_NAVIGATION = 10,
	SCREEN_TRANSLATE = 11,
	SCREEN_QUICKNOTE = 12,
	SCREEN_GYRO_DEBUG = 13,
	SCREEN_ONBOARDING = 14,
	SCREEN_RASTER_HEIGHT = 15,
	SCREEN_EVEN_AI = 16,
	SCREEN_SET_IMU_PITCH = 17,
	SCREEN_PROMPT_INFO = 18,
	SCREEN_TRANSCRIBE = 19,
	SCREEN_EVEN_AI_V2 = 20,
	SCREEN_HUB = 21, /* a page of the hub (ui/hub/hub.h) */
};

#endif /* G1_UI_SCREEN_IDS_H_ */
