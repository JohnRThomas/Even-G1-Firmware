/*
 * Translate (service 0x05) and Conversate (0x0B), svc_speech.c: their start on the glasses.
 */
#ifndef G2_SVC_SPEECH_H_
#define G2_SVC_SPEECH_H_

#include <stdint.h>

/*
 * Translate (sid SID_TRANSLATE) or Conversate (SID_CONVERSATE) starts without a session of
 * the app, as a G2's AsyncRequestDisplayStartUp(5 / 0x0B, 500): the app's entry of the
 * glasses' menu, or the long press of the pad that has it as its shortcut. Translate comes up
 * black and asks the app to open it; Conversate asks the app for its prep notes and shows
 * them to choose from. Without the phone the notice that the connection is lost (so this
 * start does not wait for the phone's link, as the glasses' events do). Nothing happens while
 * that app's page is up. Any thread.
 */
void speech_menu_start(uint8_t sid);

#endif /* G2_SVC_SPEECH_H_ */
