/*
 * Screen ids: GlassesState.dashboard_mode (the same byte as sync.screen_id), the task ids of
 * the task status (services/tasks) and the cases of ui_task_handler() and the screen loops.
 * The numbers of the screens the hub replaced are not used again (2 countdown, 8 schedule,
 * 9 teleprompter, 10 navigation, 11 translate, 12 QuickNote, 13 gyro debug, 16 Even AI,
 * 18 prompt info, 19 transcribe, 20 Even AI v2).
 */
#ifndef G1_UI_SCREEN_IDS_H_
#define G1_UI_SCREEN_IDS_H_

enum screen_id {
	SCREEN_IDLE = 0,
	SCREEN_WAIT_HEAD_DOWN = 1,
	SCREEN_DEMO_IMAGE = 3,
	SCREEN_NOTIFICATION = 4,
	SCREEN_NEW_MESSAGE = 5,
	SCREEN_DASHBOARD = 6,
	SCREEN_DO_NOT_DISTURB = 7,
	SCREEN_QUICKNOTE = 12,
	SCREEN_ONBOARDING = 14,
	SCREEN_RASTER_HEIGHT = 15,
	SCREEN_SET_IMU_PITCH = 17,
	SCREEN_HUB = 21, /* a page of the hub (ui/hub/hub.h) */
};

#endif /* G1_UI_SCREEN_IDS_H_ */
