/*
 * Navigation's pictures (svc_navigation.c): the manoeuvre arrows, the travel modes, the places
 * of the location list and the marks on the mini map, drawn here from strokes. A G2 shows
 * images of its ROM in these places; these are this firmware's own drawings of the same
 * things, in the G2's sizes.
 */
#ifndef G2_NAV_ART_H_
#define G2_NAV_ART_H_

#include <stdint.h>

#define NAV_TURN_W   60 /* the manoeuvre: 60 x 60 */
#define NAV_ICON_W   24 /* a travel mode, a place: 24 x 24 */
#define NAV_ART_MAX  (NAV_TURN_W / 2 * NAV_TURN_W) /* bytes of the largest, 4 bpp */
#define NAV_ICON_LEN (NAV_ICON_W / 2 * NAV_ICON_W)

enum nav_icon {
	NAV_ICON_WALK,
	NAV_ICON_BIKE,
	NAV_ICON_HOME,
	NAV_ICON_WORK,
	NAV_ICON_PLACE,
};

/* The manoeuvre of basic_info.directionSignIndex (NavigateRoadSignType 1..35; any other
 * value is 1, as on a G2: 0x5a6be0) into px: NAV_TURN_W x NAV_TURN_W at 4 bpp, white on black. */
void nav_art_turn(uint8_t *px, uint32_t code);
/* An icon into px: NAV_ICON_W x NAV_ICON_W at 4 bpp, at grey `level`. */
void nav_art_icon(uint8_t *px, enum nav_icon icon, uint8_t level);
/*
 * The marks over the mini map (its side `w` px), put into row `y` of it (4 bpp, w / 2 bytes):
 * the wearer's arrow in the middle, pointing up, and the four corners of the frame.
 */
void nav_art_map_marks(uint8_t *row, int y, int w);

#endif /* G2_NAV_ART_H_ */
