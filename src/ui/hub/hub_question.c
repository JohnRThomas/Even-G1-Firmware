/*
 * The G2's close question over an app's hub page (hub_question.h), laid out as the G2's
 * systemClose.c lays it out (panel 0x4ee186, options 0x4eeae0, positions 0x4ee2c4, selection
 * 0x4ee534): a box 40 px wider than the title and 156 high in the middle of the canvas, 1 px
 * white, radius 10; the title 16 px under its top; "No" and "Yes" under each other in its
 * middle, the one in focus white with a ">" to its left, the other grey; all 16 px further
 * right on the left lens. The arrow is the font's ">" (a G2 draws an 18 px icon). The
 * shortcut's question (a title of two lines) is laid out the same way in a box of its own
 * height.
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include "ui/hub/hub_question.h"

/* the hub's ids of the question's containers: none of an app's */
#define Q_BOX  252
#define Q_OPTS HUB_QUESTION_OPTS_ID

#define BOX_H     156 /* ROM 0x7c82a0 */
#define TITLE_TOP 16  /* 0x7c8290 */
#define SIDE_PAD  20  /* 0x7c8294 */
#define TITLE_GAP 20  /* 0x7c8298 */
#define OPT_GAP   12  /* 0x7c829c */
#define EYE_DX    16  /* 0x7c82a4 */
#define LINE_H    29  /* HUB_FONT_FG29 */
/* The question with a title of two lines is the shortcut's ("Close A / and open B?", app 0x118,
 * scf_rebuild_content, firmware 2.3.2.14 0x615b14): its box is as high as its content, the
 * title, 20, "No", 12, "Yes", and 32 for what is above and below: 180 for two lines; its
 * corners have radius 6. */
#define SCF_REST  (TITLE_GAP + LINE_H + OPT_GAP + LINE_H + 32)

static uint8_t q_sel; /* the option in focus: 0 "No", 1 "Yes" */

/*
 * The two options as the text of their container: each line centred, the arrow before the
 * option in focus white, the other's black, and the same again in black after each option so
 * that the option itself stays in the middle.
 */
static size_t opts_text(char *out)
{
	static const char *const name[] = {"No", "Yes"};
	char *p = out;

	for (int i = 0; i < 2; i++) {
		size_t len = strlen(name[i]);

		*p++ = (char)(i == q_sel ? 0x1f : 0x10);
		*p++ = '>';
		*p++ = ' ';
		*p++ = (char)(0x10 + (i == q_sel ? 15 : HUB_LEVEL_DIM));
		memcpy(p, name[i], len);
		p += len;
		*p++ = 0x10;
		*p++ = ' ';
		*p++ = '>';
		if (i == 0) {
			*p++ = '\n';
		}
	}
	return p - out;
}

uint8_t hub_question_build(const char *title, struct hub_container_def c[2],
			   char opts[HUB_QUESTION_OPTS])
{
	size_t len = strlen(title);
	int w = 0, lines = 0, h;
	bool shortcut;

	/* the box follows its title: as wide as its longest line, higher for a further one */
	for (const char *l = title, *end; l != NULL; l = end != NULL ? end + 1 : NULL) {
		end = strchr(l, '\n');
		w = MAX(w, hub_text_width(HUB_FONT_FG29, l, end != NULL ? end - l : strlen(l)));
		lines++;
	}
	shortcut = lines > 1;
	w += 2 * SIDE_PAD;
	h = shortcut ? lines * LINE_H + SCF_REST : BOX_H;
	q_sel = 0;
	c[0] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = Q_BOX,
		/* the page shows around the box, darkened (page event 0x42) */
		.flags = HUB_CF_CENTER | HUB_CF_OPAQUE | HUB_CF_DIM_UNDER,
		.border_width = 1,
		.border_color = 15,
		.border_radius = shortcut ? 6 : 10,
		.padding = TITLE_TOP,
		.font = HUB_FONT_FG29,
		.eye_dx = EYE_DX,
		/* the panel is the box and the 16 px beside it; the shortcut's box stands 8 px
		 * left or right of the middle */
		.x = shortcut ? HUB_CANVAS_W / 2 - w / 2 - EYE_DX / 2
			      : (HUB_CANVAS_W - w - EYE_DX) / 2,
		.y = (HUB_CANVAS_H - h) / 2,
		.w = w,
		.h = h,
		.text = {title, len},
	};
	c[1] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = Q_OPTS,
		.flags = HUB_CF_CAPTURE | HUB_CF_SLIDES | HUB_CF_CENTER | HUB_CF_LEVELS |
			 HUB_CF_NOWRAP,
		.font = HUB_FONT_FG29,
		.line_space = OPT_GAP,
		.eye_dx = EYE_DX,
		.x = c[0].x + 1,
		.y = c[0].y + 1 + TITLE_TOP + lines * LINE_H + TITLE_GAP,
		.w = w - 2,
		.h = 2 * LINE_H + OPT_GAP,
		.cap = HUB_QUESTION_OPTS,
		.text = {opts, opts_text(opts)},
	};
	return 2;
}

void hub_question_slide(uint8_t owner, int step)
{
	char opts[HUB_QUESTION_OPTS];
	uint8_t sel = q_sel;

	/* the focus moves, not beyond the ends (system_close_update_selection 0x4ee534) */
	q_sel = step > 0;
	if (q_sel != sel) {
		hub_set_text(owner, Q_OPTS, opts, opts_text(opts));
	}
}

enum hub_question_answer hub_question_input(uint8_t owner, const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
		return q_sel == 1 ? HUB_Q_YES : HUB_Q_NO;
	case HUB_EVT_DOUBLE_CLICK:
		return HUB_Q_NO;
	case HUB_EVT_SCROLL_BOTTOM:
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_LONG_PRESS:
	case HUB_EVT_LONG_PRESS_RELEASE:
		return HUB_Q_TAKEN;
	default:
		/* the page's own: it appears, is covered or ends */
		return HUB_Q_NONE;
	}
}

bool hub_question_up(uint8_t owner)
{
	char name[1];

	return hub_get_name(owner, Q_OPTS, name, sizeof(name)) >= 0;
}

/* ID_GENERAL_CONFIRMATION_POPUP as firmware 2.3.2.14 words it (2.3.0.24: "End this feature?") */
#define CLOSE_TITLE "Close this feature?"

int hub_question_open(uint8_t owner)
{
	struct hub_container_def c[2];
	char opts[HUB_QUESTION_OPTS];

	if (hub_question_up(owner)) {
		return 0;
	}
	return hub_append(owner, c, hub_question_build(CLOSE_TITLE, c, opts));
}

int hub_question_reopen(uint8_t owner)
{
	struct hub_container_def c[2];
	char opts[HUB_QUESTION_OPTS];
	uint8_t sel = q_sel;

	if (hub_question_up(owner)) {
		return 0;
	}
	hub_question_build(CLOSE_TITLE, c, opts);
	q_sel = sel;
	c[1].text = (struct hub_str){opts, opts_text(opts)};
	return hub_append(owner, c, 2);
}

void hub_question_close(uint8_t owner)
{
	if (hub_question_up(owner)) {
		hub_trim(owner, 2);
	}
}

/* system_close_handle_click 0x4ee840, 0x4eece0: "No" or a double tap takes it away, "Yes"
 * ends the app */
enum hub_question_answer hub_question_event(uint8_t owner, const struct hub_event *e)
{
	enum hub_question_answer a;

	if (e->type == HUB_EVT_EXIT_NOTIFY) {
		/* the feature menu's "Close": the YES without the question */
		hub_question_close(owner);
		return HUB_Q_YES;
	}
	if (!hub_question_up(owner)) {
		return HUB_Q_NONE;
	}
	a = hub_question_input(owner, e);
	if (a == HUB_Q_YES || a == HUB_Q_NO) {
		hub_question_close(owner);
	}
	return a;
}
