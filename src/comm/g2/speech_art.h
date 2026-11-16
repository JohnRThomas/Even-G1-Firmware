/*
 * The pictures of Translate and Conversate (svc_speech.c): the mark of the listening
 * microphone, the pause mark and the icons of Conversate's buttons. A G2 shows images of its
 * ROM in these places; these are this firmware's own drawings of the same things, in the G2's
 * sizes.
 */
#ifndef G2_SPEECH_ART_H_
#define G2_SPEECH_ART_H_

#include <stdbool.h>
#include <stdint.h>

#define SPEECH_MARK_W   20 /* the listening / pause mark: 20 x 20 */
#define SPEECH_MARK_LEN (SPEECH_MARK_W / 2 * SPEECH_MARK_W) /* bytes, 4 bpp */
#define SPEECH_ICON_W   24 /* a button's icon: 24 x 24 */
#define SPEECH_ICON_LEN (SPEECH_ICON_W / 2 * SPEECH_ICON_W)

enum speech_icon {
	SPEECH_ICON_NOTE, /* the prepared note, a note of the list */
	SPEECH_ICON_SKIP, /* "Skip & Start" */
	SPEECH_ICON_CUE,  /* a cue of ConversateTagType 1; types 2..4 follow */
	SPEECH_ICONS = SPEECH_ICON_CUE + 4,
};

/*
 * The mark into px (SPEECH_MARK_W x SPEECH_MARK_W at 4 bpp) at grey `level`. Listening: a line
 * of 2 px in the middle rows, a bar of 4 px in the middle and a dot at either end (the G2
 * plays six frames of such a line spreading from the middle, 0x7c6c10); paused: two bars of
 * 4 px over the whole height (0x7caa4c).
 */
void speech_art_mark(uint8_t *px, bool paused, uint8_t level);
/* An icon into px (SPEECH_ICON_W x SPEECH_ICON_W at 4 bpp) at grey `level`. */
void speech_art_icon(uint8_t *px, enum speech_icon icon, uint8_t level);

#endif /* G2_SPEECH_ART_H_ */
