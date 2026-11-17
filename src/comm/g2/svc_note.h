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

#endif /* G2_SVC_NOTE_H_ */
