/*
 * The teleprompter (service 0x06, svc_teleprompter.c): its start on the glasses.
 */
#ifndef G2_SVC_TELEPROMPTER_H_
#define G2_SVC_TELEPROMPTER_H_

/*
 * The teleprompter starts without a script of the app, as a G2's RequestDisplayStartUp(6):
 * the "Teleprompt" entry of the glasses' menu, or the long press of the pad that has it as
 * its shortcut. Its file list comes up and asks the app for the scripts; without the phone
 * the notice that the connection is lost (so this start does not wait for the phone's link,
 * as the glasses' events do). Nothing happens while a teleprompter page is up. Any thread.
 */
void teleprompter_menu_start(void);

#endif /* G2_SVC_TELEPROMPTER_H_ */
