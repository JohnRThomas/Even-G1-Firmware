/*
 * The notes (service 0x12, svc_note.c): their starts on the glasses.
 */
#ifndef G2_SVC_NOTE_H_
#define G2_SVC_NOTE_H_

#include <stdbool.h>

/*
 * The key of QuickNote's voice draft (the pad with the QUICK_NOTE shortcut) pressed (down)
 * and let go. Any thread.
 */
void note_draft_key(bool down);

/*
 * The Note app (a G2's app 0x113): the menu's "QuickNote" row or the long press of the pad
 * with the NOTE shortcut. It comes up with the list of the app's notes, with a new draft when
 * there is none, or without the phone with "Bluetooth disconnected" (so this start does not
 * wait for the phone's link). Nothing happens while it runs. Any thread.
 */
void note_menu_start(void);

#endif /* G2_SVC_NOTE_H_ */
