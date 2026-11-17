/*
 * The notes (service 0x12, svc_note.c): their starts on the glasses.
 */
#ifndef G2_SVC_NOTE_H_
#define G2_SVC_NOTE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

/*
 * The dashboard's Note tile (firmware 2.3.2.14, NoteWidget_init_Reflash 0x57cd96): it shows the
 * notes the glasses keep for it, the five the app pushes unasked (the G2's widget cache), and
 * never asks the app itself. Both lenses hold them: the right one gives the left one its copy.
 */
#define NOTE_TIME    24 /* bytes of a displayTime kept with its NUL (23 characters) */
#define NOTE_TITLE   40 /* ... of a title (a G2 keeps 128): one line is shown */
#define NOTE_SUMMARY 96 /* ... of a summary (256): two lines are shown */
#define NOTE_CARDS   5
struct note_card {
	bool pinned;
	char time[NOTE_TIME];
	char title[NOTE_TITLE];
	char summary[NOTE_SUMMARY];
};
/* Copies the notes, newest first, into out (at most max); returns how many. Any thread. */
int note_cards(struct note_card *out, int max);
/* The tile in front was clicked (the right lens): the notes open on the dashboard, a list of
 * them and a note's text as the Note app shows them, without its "Create new note" row
 * (0x501a14 -> 0x57cb12). Any thread. */
void note_dashboard_open(void);
/* A record of the right lens's notes (svc_dashboard.c, DASH_PEER_NOTES); the left lens, on
 * the lens bus thread. */
void note_peer_rx(const uint8_t *data, size_t len);
/* The right lens gives the left one its notes again (the dashboard has opened). Any thread. */
void note_peer_sync(void);

#endif /* G2_SVC_NOTE_H_ */
