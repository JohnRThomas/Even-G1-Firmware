/*
 * The G2's close question over an app's hub page (hub_question.h). Its layout is the G2's
 * systemClose.c: a box of 199 x 156 at (180, 66), the title in the foreground font, the
 * options at y 132 and 173, all 16 px further right on the left lens.
 */
#include <zephyr/sys/util.h>
#include "ui/hub/hub_question.h"

/* the hub's ids of the question's containers: none of an app's */
#define Q_BOX  252
#define Q_LIST 253

static const struct hub_str q_items[] = {HUB_S("No"), HUB_S("Yes")};
static const struct hub_container_def q_containers[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = Q_BOX,
	 .flags = HUB_CF_CENTER | HUB_CF_OPAQUE,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 10,
	 .padding = 16,
	 .font = HUB_FONT_FG29,
	 .eye_dx = 16,
	 .x = 180,
	 .y = 66,
	 .w = 199,
	 .h = 156,
	 .text = HUB_S("End this feature?")},
	{.kind = HUB_KIND_LIST,
	 .id = Q_LIST,
	 .flags = HUB_CF_CAPTURE,
	 .font = HUB_FONT_FG29,
	 .item_h = 41,
	 .eye_dx = 16,
	 .x = 255,
	 .y = 126,
	 .w = 110,
	 .h = 82,
	 .items = q_items,
	 .item_count = ARRAY_SIZE(q_items)},
};

bool hub_question_up(uint8_t owner)
{
	return hub_selected(owner, Q_LIST) >= 0;
}

int hub_question_open(uint8_t owner)
{
	if (hub_question_up(owner)) {
		return 0;
	}
	return hub_append(owner, q_containers, ARRAY_SIZE(q_containers));
}

void hub_question_close(uint8_t owner)
{
	if (hub_question_up(owner)) {
		hub_trim(owner, ARRAY_SIZE(q_containers));
	}
}

/* system_close_handle_click 0x4ee840, 0x4eece0: "No" or a double tap takes it away, "Yes"
 * ends the app */
enum hub_question_answer hub_question_event(uint8_t owner, const struct hub_event *e)
{
	if (e->type == HUB_EVT_EXIT_NOTIFY) {
		/* the feature menu's "Close": the YES without the question */
		hub_question_close(owner);
		return HUB_Q_YES;
	}
	if (!hub_question_up(owner)) {
		return HUB_Q_NONE;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		hub_question_close(owner);
		return e->id == Q_LIST && e->index == 1 ? HUB_Q_YES : HUB_Q_NO;
	case HUB_EVT_DOUBLE_CLICK:
		hub_question_close(owner);
		return HUB_Q_NO;
	case HUB_EVT_LONG_PRESS:
	case HUB_EVT_LONG_PRESS_RELEASE:
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_SCROLL_BOTTOM:
		return HUB_Q_TAKEN;
	default:
		/* the page's own: it appears, is covered or ends */
		return HUB_Q_NONE;
	}
}
