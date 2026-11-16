/*
 * Navigation's pictures: see nav_art.h. Every picture is a few strokes on a coarse grid: a
 * manoeuvre on 15 x 15 steps of 4 px with a pen of 4 px (the G2's arrows have 4 px strokes),
 * an icon on 12 x 12 steps of 2 px with a pen of 2 px.
 */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "comm/g2/nav_art.h"

#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

struct pic {
	uint8_t *px;   /* 4 bpp, w / 2 bytes a row (w is even) */
	uint8_t w;     /* px of a side */
	uint8_t pen;   /* px of a stroke, and of a step of the grid */
	uint8_t level; /* grey of the strokes */
	bool flip;     /* left and right swapped */
};

static void dot(const struct pic *p, int x, int y)
{
	uint8_t *b;

	if (x < 0 || y < 0 || x >= p->w || y >= p->w) {
		return;
	}
	b = &p->px[y * (p->w / 2) + x / 2];
	*b = x & 1 ? (*b & 0xf0) | p->level : (*b & 0x0f) | p->level << 4;
}

/* the pen with its top left corner at (x, y): a square, without its corners when it is wide */
static void pen(const struct pic *p, int x, int y)
{
	int n = p->pen;

	for (int j = 0; j < n; j++) {
		for (int i = 0; i < n; i++) {
			if (n < 3 || (i != 0 && i != n - 1) || (j != 0 && j != n - 1)) {
				dot(p, x + i, y + j);
			}
		}
	}
}

/* a stroke between two points of the grid */
static void line(const struct pic *p, int x0, int y0, int x1, int y1)
{
	int n = MAX(abs(x1 - x0), abs(y1 - y0)) * p->pen;

	for (int i = 0; i <= n; i++) {
		pen(p, x0 * p->pen + (x1 - x0) * i * p->pen / MAX(n, 1),
		    y0 * p->pen + (y1 - y0) * i * p->pen / MAX(n, 1));
	}
}

/* a ring about the middle of the grid's step (x, y), its radius r px */
static void ring(const struct pic *p, int x, int y, int r)
{
	int in = 2 * r - p->pen, out = 2 * r + p->pen;

	x = x * p->pen + p->pen / 2;
	y = y * p->pen + p->pen / 2;
	for (int j = -r - p->pen; j < r + p->pen; j++) {
		for (int i = -r - p->pen; i < r + p->pen; i++) {
			/* twice the distance of the pixel's middle from the ring's */
			int d = (2 * i + 1) * (2 * i + 1) + (2 * j + 1) * (2 * j + 1);

			if (d >= in * in && d <= out * out) {
				dot(p, x + i, y + j);
			}
		}
	}
}

/* an arrow's head at (x, y) for a stroke that came from (fx, fy): two strokes back from the
 * point, 45 degrees to either side */
static void head(const struct pic *p, int fx, int fy, int x, int y)
{
	int vx = (fx > x) - (fx < x), vy = (fy > y) - (fy < y);
	int k = vx != 0 && vy != 0 ? 2 : 3;

	line(p, x, y, x + k * (vx - vy), y + k * (vx + vy));
	line(p, x, y, x + k * (vx + vy), y + k * (vy - vx));
}

/* a shape: points of the grid joined by strokes, one byte each (x in the high nibble), and: */
#define P(x, y) ((x) << 4 | (y))
#define S_UP    0xf0 /* the pen is lifted: the next point starts a stroke */
#define S_HEAD  0xf1 /* an arrow's head at the last point */
#define S_RING  0xf2 /* a ring: its middle, its radius in px */
#define S_END   0xff

static void shape(const struct pic *p, const uint8_t *s)
{
	int steps = p->w / p->pen;
	int x = 0, y = 0, fx = 0, fy = 0;
	bool down = false;

	for (; *s != S_END; s++) {
		int nx = *s >> 4, ny = *s & 0x0f;

		if (*s == S_UP) {
			down = false;
		} else if (*s == S_HEAD) {
			head(p, fx, fy, x, y);
		} else if (*s == S_RING) {
			nx = s[1] >> 4;
			ring(p, p->flip ? steps - 1 - nx : nx, s[1] & 0x0f, s[2]);
			s += 2;
		} else {
			nx = p->flip ? steps - 1 - nx : nx;
			if (down) {
				line(p, x, y, nx, ny);
			}
			fx = x;
			fy = y;
			x = nx;
			y = ny;
			down = true;
		}
	}
}

/* ---- the manoeuvres ---- */

static const uint8_t s_depart[] = {S_RING, P(7, 12), 6, P(7, 8), P(7, 1), S_HEAD, S_END};
static const uint8_t s_straight[] = {P(7, 13), P(7, 1), S_HEAD, S_END};
static const uint8_t s_turn[] = {P(4, 13), P(4, 5), P(12, 5), S_HEAD, S_END};
static const uint8_t s_slight[] = {P(5, 13), P(5, 8), P(11, 2), S_HEAD, S_END};
static const uint8_t s_sharp[] = {P(4, 13), P(4, 3), P(11, 10), S_HEAD, S_END};
static const uint8_t s_uturn[] = {P(3, 13), P(3, 4),   P(5, 2), P(8, 2),
				  P(10, 4), P(10, 11), S_HEAD,  S_END};
/* a road from the left joins the one ahead */
static const uint8_t s_merge[] = {P(3, 13), P(3, 10), P(8, 5), S_UP,
				  P(8, 13), P(8, 1),  S_HEAD,  S_END};
/* the road parts: the arrow's branch and the other */
static const uint8_t s_fork[] = {P(7, 8), P(3, 3),  S_UP,   P(7, 13),
				 P(7, 8), P(11, 2), S_HEAD, S_END};

static const uint8_t *const turn_shapes[] = {s_depart, s_straight, s_turn,  s_slight,
					     s_sharp,  s_uturn,    s_merge, s_fork};

enum turn_kind {
	K_SHAPE = 0x00, /* turn_shapes[n] */
	K_ROUND = 0x10, /* a roundabout left in direction n (eighths of a turn from ahead,
			 * clockwise; 8: none shown) */
	K_LEAVE = 0x20, /* the same without the way in */
	K_FLIP = 0x80,  /* left and right swapped */
};

/* NavigateRoadSignType 1..35 (the app's names) */
static const uint8_t turns[] = {
	K_SHAPE | 0,          /* 1 DEPART */
	K_SHAPE | 1,          /* 2 STRAIGHT */
	K_SHAPE | 2,          /* 3 TURN_RIGHT */
	K_SHAPE | 2 | K_FLIP, /* 4 TURN_LEFT */
	K_SHAPE | 3,          /* 5 TURN_SLIGHT_RIGHT */
	K_SHAPE | 3 | K_FLIP, /* 6 TURN_SLIGHT_LEFT */
	K_SHAPE | 4,          /* 7 TURN_SHARP_RIGHT */
	K_SHAPE | 4 | K_FLIP, /* 8 TURN_SHARP_LEFT */
	K_SHAPE | 5,          /* 9 UTURN_CLOCKWISE */
	K_SHAPE | 5 | K_FLIP, /* 10 UTURN_COUNTERCLOCKWISE */
	K_ROUND | 3,          /* 11 ROUNDABOUT_SHARP_RIGHT_CW */
	K_ROUND | 2,          /* 12 ROUNDABOUT_RIGHT_CCW */
	K_ROUND | 2,          /* 13 ROUNDABOUT_RIGHT_CW */
	K_ROUND | 1,          /* 14 ROUNDABOUT_SLIGHT_RIGHT_CCW */
	K_ROUND | 1,          /* 15 ROUNDABOUT_SLIGHT_RIGHT_CW */
	K_ROUND | 0,          /* 16 ROUNDABOUT_STRAIGHT_CCW */
	K_ROUND | 0,          /* 17 ROUNDABOUT_STRAIGHT_CW */
	K_ROUND | 7,          /* 18 ROUNDABOUT_SLIGHT_LEFT_CCW */
	K_ROUND | 7,          /* 19 ROUNDABOUT_SLIGHT_LEFT_CW */
	K_ROUND | 6,          /* 20 ROUNDABOUT_LEFT_CCW */
	K_ROUND | 6,          /* 21 ROUNDABOUT_LEFT_CW */
	K_ROUND | 5,          /* 22 ROUNDABOUT_SHARP_LEFT_CCW */
	K_ROUND | 5,          /* 23 ROUNDABOUT_SHARP_LEFT_CW */
	K_LEAVE | 4,          /* 24 ROUNDABOUT_UTURN_CCW */
	K_LEAVE | 4,          /* 25 ROUNDABOUT_UTURN_CW */
	K_ROUND | 8,          /* 26 ROUNDABOUT_CCW */
	K_ROUND | 8,          /* 27 ROUNDABOUT_CW */
	K_LEAVE | 1,          /* 28 ROUNDABOUT_EXIT_CCW */
	K_LEAVE | 7,          /* 29 ROUNDABOUT_EXIT_CW */
	K_SHAPE | 6,          /* 30 MERGE_RIGHT */
	K_SHAPE | 6 | K_FLIP, /* 31 MERGE_LEFT */
	K_SHAPE | 7,          /* 32 FORK_RIGHT */
	K_SHAPE | 7 | K_FLIP, /* 33 FORK_LEFT */
	K_SHAPE | 6,          /* 34 MERGE_UNSPECIFIED */
	K_ROUND | 3,          /* 35 ROUNDABOUT_SHARP_RIGHT_CCW */
};

/* a roundabout: the ring, the way in from below and the way out as an arrow */
static void roundabout(const struct pic *p, int dir, bool way_in)
{
	static const int8_t dx[] = {0, 1, 1, 1, 0, -1, -1, -1};
	static const int8_t dy[] = {-1, -1, 0, 1, 1, 1, 0, -1};

	ring(p, 7, 7, 8);
	if (way_in) {
		line(p, 7, 14, 7, 10);
	}
	if (dir < (int)ARRAY_SIZE(dx)) {
		/* from the ring to the picture's edge */
		int a = dx[dir] != 0 && dy[dir] != 0 ? 2 : 3;
		int b = dx[dir] != 0 && dy[dir] != 0 ? 6 : 7;

		line(p, 7 + a * dx[dir], 7 + a * dy[dir], 7 + b * dx[dir], 7 + b * dy[dir]);
		head(p, 7, 7, 7 + b * dx[dir], 7 + b * dy[dir]);
	}
}

void nav_art_turn(uint8_t *px, uint32_t code)
{
	uint8_t t = turns[code >= 1 && code <= ARRAY_SIZE(turns) ? code - 1 : 0];
	struct pic p = {.px = px, .w = NAV_TURN_W, .pen = 4, .level = 15, .flip = t & K_FLIP};

	memset(px, 0, NAV_ART_MAX);
	if ((t & 0x70) == K_SHAPE) {
		shape(&p, turn_shapes[t & 0x0f]);
	} else {
		roundabout(&p, t & 0x0f, (t & 0x70) == K_ROUND);
	}
}

/* ---- the icons ---- */

static const uint8_t s_walk[] = {S_RING,  P(6, 1),  2,    P(6, 3), P(6, 7), P(4, 11), S_UP,
				 P(6, 7), P(8, 11), S_UP, P(3, 6), P(6, 4), P(9, 6),  S_END};
static const uint8_t s_bike[] = {S_RING,   P(2, 8), 4,       S_RING,  P(9, 8), 4,       P(2, 8),
				 P(5, 4),  P(8, 4), P(6, 8), P(5, 4), S_UP,    P(9, 8), P(8, 2),
				 P(10, 2), S_UP,    P(4, 3), P(6, 3), S_END};
static const uint8_t s_home[] = {P(0, 6),  P(6, 0),  P(11, 5), S_UP, P(2, 5),
				 P(2, 11), P(9, 11), P(9, 4),  S_END};
static const uint8_t s_work[] = {P(0, 3), P(11, 3), P(11, 10), P(0, 10), P(0, 3), S_UP,     P(4, 3),
				 P(4, 1), P(7, 1),  P(7, 3),   S_UP,     P(0, 6), P(11, 6), S_END};
static const uint8_t s_place[] = {S_RING, P(5, 4), 8, P(2, 7), P(5, 11), P(6, 11), P(9, 7), S_END};

static const uint8_t *const icon_shapes[] = {
	[NAV_ICON_WALK] = s_walk, [NAV_ICON_BIKE] = s_bike,   [NAV_ICON_HOME] = s_home,
	[NAV_ICON_WORK] = s_work, [NAV_ICON_PLACE] = s_place,
};

void nav_art_icon(uint8_t *px, enum nav_icon icon, uint8_t level)
{
	struct pic p = {.px = px, .w = NAV_ICON_W, .pen = 2, .level = level};

	memset(px, 0, NAV_ICON_LEN);
	shape(&p, icon_shapes[icon]);
}

/* ---- the mini map's marks ---- */

#define MARK_H   18 /* the wearer's arrow: 20 x 18 about the map's middle (a G2's: 0x564500) */
#define MARK_TOP 10 /* rows above the middle */
#define CORNER   6  /* the frame's corners: 6 x 6, a line of 2 px at grey 7 round a 2 px bend */

static void put(uint8_t *row, int x, uint8_t level)
{
	row[x / 2] = x & 1 ? (row[x / 2] & 0xf0) | level : (row[x / 2] & 0x0f) | level << 4;
}

void nav_art_map_marks(uint8_t *row, int y, int w)
{
	int r = y - (w / 2 - MARK_TOP);
	int cy = y < CORNER ? y : y >= w - CORNER ? w - 1 - y : -1;

	if (r >= 0 && r < MARK_H) {
		/* a pointed head that widens by a pixel a row, notched from below */
		int half = 1 + r / 2, notch = r > 12 ? 2 * (r - 12) - 1 : 0;

		for (int i = notch; i < half; i++) {
			put(row, w / 2 + i, 15);
			put(row, w / 2 - 1 - i, 15);
		}
	}
	for (int cx = 0; cy >= 0 && cx < CORNER; cx++) {
		uint8_t level = (cx < 2) != (cy < 2) ? 7 : 0;

		put(row, cx, level);
		put(row, w - 1 - cx, level);
	}
}
