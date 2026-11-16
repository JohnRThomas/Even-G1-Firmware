/*
 * The Terminal (service 0x30, svc_terminal.c): its start on the glasses.
 */
#ifndef G2_SVC_TERMINAL_H_
#define G2_SVC_TERMINAL_H_

/*
 * Terminal starts on the glasses, as a G2's RequestDisplayStartUp(0x30) without the app's
 * OPEN (terminal_ui_action_menu_start 0x61b56c): the "Terminal" entry of the glasses' menu, or
 * the long press of the pad that has it as its shortcut. "Connecting to host" comes up and
 * the app is asked for its sessions (TERMINAL_START_REQUEST); without the phone the notice
 * that the connection is lost (so this start does not wait for the phone's link, as the
 * glasses' events do). Nothing happens while a Terminal page is up. Any thread.
 */
void terminal_menu_start(void);

#endif /* G2_SVC_TERMINAL_H_ */
