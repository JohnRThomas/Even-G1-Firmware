/*
 * UI page: onboarding.
 *
 * - The binding tip shown while the glasses are worn and not bound to a phone
 *   (system/monitor.c): the request to pair, cycling through five languages (screen 14).
 * - The page of the app's onboarding: what a G2 shows while the app sets it up (its
 *   onboarding app 0x10, firmware 2.3.2.14 app\gui\onboarding\*; the steps, pages and
 *   gestures are written down in ai_helpers/fw2/g2fw/notes/pages_onboarding_2_3_2_14.md).
 */
#include <zephyr/sys/crc.h>
#include "ui/screens/ui.h"
#include "ui/screens/ui_onboarding.h"
#include "comm/ble/ble_link.h"
#include "comm/g2/svc_onboarding.h"
#include "drivers/display/panel.h"
#include "comm/esb/esb.h"
#include "drivers/display/jbd_panel_flush.h"
#include "ui/hub/hub.h"
#include "ui/input.h"
#include "ui/screens/dashboard_g2.h"

static uint8_t page_redraw;
uint8_t onboarding_shown_sub_step;

static int8_t last_action = -1;
static uint8_t onboarding_languages[5] = {2, 6, 5, 7, 14};

static int fade_step;

int init_onboarding_info(void)
{
	memset(get_dashboard_state()->onboarding, 0, sizeof(struct onboarding_ctx));
	page_redraw = 1;
	return 0;
}

void onboarding_request_redraw(void)
{
	page_redraw = 1;
	last_action = get_dashboard_state()->onboarding->action;
}

void onboarding_draw_static_page(int event)
{
	if (!page_redraw) {
		return;
	}
	page_redraw = 0;
	gui_screen_clear();

	if (get_dashboard_state()->onboarding->action == 0) {
		static const uint8_t fade_levels[8] = {1, 3, 5, 7, 7, 7, 7, 7};

		clear_showing_notification_on_gui();
		for (fade_step = 0; fade_step < 8; fade_step++) {
			gui_bmp_bitmap_draw(0x16, X0, Y0 + 0x38, 0, 0, 0);
			gui_utf_draw_middle(
				0,
				get_string_in_language(
					onboarding_languages[onboarding_shown_sub_step], 1),
				0, X0 + 0x24, Y0 + 0x37, X0 + 0x21c, Y0 + 0x88, 4, 0, 0, NULL, 0);
			gui_fade_rows(fade_levels[fade_step]);
			gui_fade_flush();
		}
		set_showing_notification_on_gui();
	}
}

void onboarding_draw_animated_page(int event)
{
	if (get_dashboard_state()->onboarding->action == 0 &&
	    k_uptime_get() - get_dashboard_state()->onboarding->ts > 4000) {
		get_dashboard_state()->onboarding->sub_step++;
		if (get_dashboard_state()->onboarding->sub_step >= 5) {
			get_dashboard_state()->onboarding->sub_step = 0;
		}
	}
}

int ui_onboarding_task(struct jbd_panel_context *panel, void *arg, int event)
{
	set_frame_buffer(panel->panel_buffer);
	set_showing_notification_on_gui();

	if (event == UI_EVT_EXIT) {
		get_dashboard_state()->onboarding->active = 0;
		get_dashboard_state()->panel.panel_brightness_level =
			get_dashboard_state()->onboarding->saved_brightness;
		gui_screen_clear();
		return 0;
	}

	if (get_dashboard_state()->onboarding->action != last_action ||
	    get_dashboard_state()->onboarding->sub_step != onboarding_shown_sub_step) {
		if (get_dashboard_state()->is_master == 1) {
			onboarding_shown_sub_step = get_dashboard_state()->onboarding->sub_step;

			uint8_t data[3] = {get_dashboard_state()->onboarding->action,
					   onboarding_shown_sub_step, 0};

			G1_LOG_INF("SYNC onboarding action_cmd %d and sub_step %d to slave\n",
				   get_dashboard_state()->onboarding->action,
				   get_dashboard_state()->onboarding->sub_step);
			onboarding_sync_data(data, 3);
			gui_dynamic_bitmap_reset_thunk();
			onboarding_request_redraw();
			get_dashboard_state()->onboarding->ts = k_uptime_get();
			get_dashboard_state()->esb_down_id =
				get_dashboard_state()->onboarding->sub_step;
		}
	} else {
		onboarding_draw_static_page(event);
		onboarding_draw_animated_page(event);
	}
	return 0;
}

int onboarding_sync_data(const uint8_t *data, uint32_t len)
{
	if (data == NULL) {
		return -1;
	}
	if (get_dashboard_state()->is_master == 1) {
		uint8_t buf[4] = {4};

		if (len > 3) {
			len = 3;
		}
		if (len) {
			memcpy(&buf[1], data, len);
		}
		if (sync_to_slave(get_dashboard_state(), 6, buf, (uint8_t)(len + 1)) >= 5000) {
			G1_LOG_ERR("onboarding sync to Slave failed...\n");
			return -1;
		}
	} else {
		uint8_t buf[2] = {4};

		if (len) {
			len = 1;
			buf[1] = data[0];
		}
		if (sync_to_master(get_dashboard_state(), 0xe, buf, (uint8_t)(len + 1)) >= 2000) {
			G1_LOG_ERR("onboarding sync to master failed...\n");
			return -1;
		}
	}
	return 0;
}

void onboarding_deactivate(void)
{
	if (get_dashboard_state()->onboarding->active) {
		get_dashboard_state()->onboarding->active = 0;
	}
}

/* ==== the app's onboarding page ==== */

/*
 * A G2 shows its onboarding app (0x10) from the app's first CONFIG to FINISH: the step the app
 * set (processId: START_UP "Setting up…", TOUCH the touch tutorial, HEAD_UP the look up), or
 * "Please reconnect to finish onboarding..." while the phone is away. The touch tutorial is
 * twenty pages (Onboarding_ShowTouchTips 0x4bb7c0): on an even page a tip asks for a gesture,
 * which leads to the next page (the gesture filter 0x4b9e80, the handler 0x4ba9a6); an odd
 * page shows what the gesture did and goes on by itself (the page's tick 0x4baf6c). The
 * pages are drawn on a mock dashboard with the G2's demo data, its menu and its Translate.
 *
 * Here the master keeps the state and puts it into the hub page it opens for the onboarding
 * (the name of its one container), which reaches the left lens as any hub page does; both
 * lenses draw the page from that name, as the backdrop of the hub page (dashboard_g2.c). A G2
 * fades or slides each change in 250 ms; this page shows the end of it at once.
 */

/* eOnboardingProcessId; 0: no step of the app's yet (a G2's connect screen) */
enum ob_process {
	OB_NONE,
	OB_START_UP,
	OB_TOUCH,
	OB_HEAD_UP,
	OB_FINISH,
};

#define OB_LAST     19 /* the touch tutorial's last page */
#define OB_STEP_MS  1500 /* a page that only shows something: the next one after this (0x4baf6c) */
#define OB_SLIDE_MS 250 /* page 17: the menu slides out, then page 18 (0x4b9a58) */
#define OB_END_MS   3750 /* page 19: 3.5 s, then its 250-ms fade out, then the end (0x4b9914) */
#define OB_POLL_MS  100
#define OB_DIM      0x4c /* the opacity of what lies under a tip (templates ROM 0x7ecff4 ...) */
#define OB_HALF     0x7f
#define OB_GREY     8 /* the tip's frame: 0x808080 */
#define OB_ITEM     5 /* a menu entry out of focus: 0x555554 */
#define OB_LH       29 /* line height of the tips' and the menu's font */
#define OB_ROW_Y    247 /* the label of the bottom row ("Setting up…"): 576 x 53 at y 235 */
/* the pages that go on by themselves after OB_STEP_MS (0x4baf6c: 1, 3, 5, 7, 9, 11, 12, 13,
 * 15, 18) */
#define OB_AUTO                                                                                    \
	(BIT(1) | BIT(3) | BIT(5) | BIT(7) | BIT(9) | BIT(11) | BIT(12) | BIT(13) | BIT(15) |     \
	 BIT(18))

/* the page as both lenses draw it */
struct ob_view {
	uint8_t process;
	uint8_t sub;       /* TOUCH: the page 0..19 */
	uint8_t tile;      /* the mock dashboard's tile in front: 0 news, 1 stocks */
	uint8_t sel;       /* the feature menu's entry in focus (page 16) */
	uint8_t looked;    /* HEAD_UP: the head came up, the mock dashboard shows (0x4bbbd8) */
	uint8_t reconnect; /* the phone is away (onboarding_ble_status_callback 0x46e60c) */
};

/* ---- what is drawn ---- */

/*
 * The page's texts are containers of its hub page (laid out on the G2 font's advances, as every
 * hub text: lines break where a G2's do); the rest is drawn under them as the page's backdrop
 * (onboarding_picture_draw()): the mock dashboard, the stock widget's page, the menu's box,
 * the marks.
 */
enum ob_cont {
	C_STATE = 1, /* no box: its name carries the page's state */
	C_TIP_BOX,   /* the tip's black box */
	C_TIP_FRAME,
	C_TIP_GLYPH,
	C_TEXT,      /* the tip's text, the bottom row's, the last page's */
	C_MENU,      /* the menu's labels */
	C_MENU_SUBS, /* the feature menu's chevrons */
	C_PAIR,      /* Translate: the language pair */
	C_DEMO,      /* Translate: the demo text */
	C_COUNT,
};

/*
 * The tips (i18n ID_ONBOARDING_*). A G2's swipes are a tap on the left bar here (ui/input.h):
 * the two tips that ask for one say so (REAL-G2-DIFFERENCES.md, Onboarding).
 */
enum ob_tip {
	TIP_NONE,
	TIP_WAKE,
	TIP_SWITCH,
	TIP_EXPAND,
	TIP_RETURN,
	TIP_MENU,
	TIP_SELECT,
	TIP_FEATURE_MENU,
	TIP_CLOSE,
	TIP_LEARNED,
};

static const char *const tip_text[] = {
	[TIP_WAKE] = "Double tap to wake the dashboard",
	[TIP_SWITCH] = "Tap the left side to switch widgets",
	[TIP_EXPAND] = "Single tap to expand the widget",
	[TIP_RETURN] = "Double tap to return to the Dashboard",
	[TIP_MENU] = "Tap then long-press to access the menu",
	[TIP_SELECT] = "Single tap to select a feature",
	[TIP_FEATURE_MENU] = "Tap then long-press to access the feature menu",
	[TIP_CLOSE] = "Tap the left side to select \xe2\x80\x9c"
		      "Close\xe2\x80\x9d, then tap the right side to exit the feature",
	[TIP_LEARNED] = "You've learned the basics.\nReturn to your phone to continue.",
};

/* the gesture a tip's 24 x 24 picture shows (the G2's animation phases 0..3 of
 * onboarding_animation_show_for_substep 0x53013c), our own drawings: rows of 16 px */
enum ob_glyph {
	GLYPH_DOUBLE,
	GLYPH_LEFT,
	GLYPH_TAP,
	GLYPH_HOLD,
};

#define GLYPH_ROWS 14
static const uint16_t glyphs[][GLYPH_ROWS] = {
	/* a fingertip in two rings: tapped twice */
	[GLYPH_DOUBLE] = {0x07e0, 0x1818, 0x2004, 0x43c2, 0x4422, 0x8811, 0x8991, 0x8991, 0x8811,
			  0x4422, 0x43c2, 0x2004, 0x1818, 0x07e0},
	/* a fingertip beside an arrow to the left: the left bar */
	[GLYPH_LEFT] = {0x0100, 0x0300, 0x0700, 0x0f00, 0x1f3c, 0x3f7e, 0x7f7e, 0x7f7e, 0x3f7e,
			0x1f3c, 0x0f00, 0x0700, 0x0300, 0x0100},
	/* a fingertip in a ring: one tap */
	[GLYPH_TAP] = {0x07e0, 0x1818, 0x2004, 0x4002, 0x4182, 0x83c1, 0x87e1, 0x87e1, 0x83c1,
		       0x4182, 0x4002, 0x2004, 0x1818, 0x07e0},
	/* a tap over a bar held: tap, then hold */
	[GLYPH_HOLD] = {0x07e0, 0x1818, 0x2184, 0x23c4, 0x23c4, 0x2184, 0x1818, 0x07e0, 0x0000,
			0x0000, 0xffff, 0xffff, 0x0000, 0x0000},
};

/*
 * What each page of the tutorial shows when its fade or slide is over (Onboarding_ShowTouchTips
 * 0x4bb7c0 with the visibility templates ROM 0x7ecfd0..0x7ed09c, FUN_004b9150): the tip, and
 * the opacity of the mock dashboard, the stock widget's page, the menu (1: the menu, 2: the
 * feature menu) and Translate's page; 0: not shown.
 */
static const struct ob_page {
	uint8_t tip;
	uint8_t glyph;
	uint8_t dash;
	uint8_t stock;
	uint8_t menu;
	uint8_t menu_opa;
	uint8_t feature;
} ob_pages[OB_LAST + 1] = {
	[0] = {.tip = TIP_WAKE, .glyph = GLYPH_DOUBLE},
	[1] = {.dash = 255},
	[2] = {.tip = TIP_SWITCH, .glyph = GLYPH_LEFT, .dash = OB_DIM},
	[3] = {.dash = 255},
	[4] = {.tip = TIP_EXPAND, .glyph = GLYPH_TAP, .dash = OB_DIM},
	[5] = {.stock = 255},
	[6] = {.tip = TIP_RETURN, .glyph = GLYPH_DOUBLE, .stock = OB_HALF},
	[7] = {.dash = 255},
	[8] = {.tip = TIP_MENU, .glyph = GLYPH_HOLD, .dash = OB_DIM},
	[9] = {.dash = OB_DIM, .menu = 1, .menu_opa = 255},
	[10] = {.tip = TIP_SELECT, .glyph = GLYPH_TAP, .dash = OB_DIM, .menu = 1, .menu_opa = OB_HALF},
	[11] = {.dash = 255},
	[12] = {0},
	[13] = {.feature = 255},
	[14] = {.tip = TIP_FEATURE_MENU, .glyph = GLYPH_HOLD, .feature = OB_DIM},
	[15] = {.menu = 2, .menu_opa = 255, .feature = OB_DIM},
	[16] = {.tip = TIP_CLOSE, .glyph = GLYPH_LEFT, .menu = 2, .menu_opa = 255, .feature = OB_DIM},
	[17] = {.feature = OB_DIM},
	[18] = {0},
	[19] = {.tip = TIP_LEARNED},
};

/* the mock dashboard's demo (0x4bc27c, ui_onboarding_news_page.c, ui_onboarding_stock_page.c) */
static const struct dg_demo_row demo_news[] = {
	{"Meridian Wire", "14:41",
	 "AI Chip Exports Face New Compliance Requirements as Trade Tensions Reshape Supply..."},
	{"Stratic Daily", "16:17",
	 "Cloud Spending Rebounds in Q1 as Enterprises Double Down on AI Infrastructure"},
};

static const struct dg_demo_row demo_stocks[] = {
	{"TCHN", "172.49", "TechNova Inc.", "0.33%", 1},
	{"VNEL", "257.65", "Vantrel Energy", "0.12%", 1},
	{"CLTT", "98.37", "Calyra Therapeutics", "0.80%", 1},
};

/* the mock menus (0x52a368: eight entries, five shown; 0x52a472: the feature menu of
 * Translate, the second and third open a level) */
static const char *const menu_names[] = {"Notifications", "Conversate", "Teleprompt",
					 "Translate",     "Navigate",   "Even AI",
					 "Dashboard",     "Silent Mode"};
static const char *const feature_names[] = {"Display off", "Translate from", "Brightness",
					    "End session", "Close"};
#define MENU_SHOWN     5
#define MENU_TRANSLATE 3 /* the menu's entry in focus */
#define FEATURE_SUBS   (BIT(1) | BIT(2))
#define FEATURE_CLOSE  4
#define MENU_PITCH     50
#define MENU_LABEL_Y   30 /* the first label: padding 19, border 1, label y 10 */

static const char translate_demo[] =
	"We explore human experiences at the intersection of digital and physical realities. "
	"Our goal is to help people enjoy life beyond screens while staying connected.";

/* the grey of white at a G2 opacity */
static uint8_t level_of(uint8_t opa, uint8_t g)
{
	return (uint8_t)((g * opa + 127) / 255);
}

/* the side of the canvas a G2 moves its boxes to on this lens: the right lens's (role 1)
 * keep 16 px of padding on their right, the left lens's on their left */
static bool right_lens(void)
{
	return get_dashboard_state()->is_master == 1;
}

/* the width of the widest of n names in the menu's font */
static int names_w(const char *const *names, int n)
{
	int w = 0;

	for (int i = 0; i < n; i++) {
		w = MAX(w, hub_text_width(HUB_FONT_FG29, names[i], strlen(names[i])));
	}
	return w;
}

/* an entry of the menu (FUN_0052a20c): the widest name, clamped, 85 px more, even; the box
 * is 18 px wider, the frame 2 */
static int menu_entry_w(uint8_t level)
{
	int w = level == 1 ? MIN(names_w(menu_names, ARRAY_SIZE(menu_names)), 176)
			   : CLAMP(names_w(feature_names, ARRAY_SIZE(feature_names)), 142, 205);

	return (w + 85) & ~1;
}

/* the menu's box and frame: black, at x 0 on the right lens, 16 on the left one */
static void draw_menu(uint8_t level, uint8_t opa)
{
	int entry = menu_entry_w(level);
	int fx = right_lens() ? 0 : 16;

	dg_opacity(255);
	dg_fill(0, 0, entry + 17, HUB_CANVAS_H - 1, 0);
	dg_opacity(opa);
	dg_frame(fx, 0, fx + entry + 1, HUB_CANVAS_H - 1, DG_WHITE);
}

/* the listening mark of Translate's page at (0, 166) (svc_speech.c's) */
static void draw_feature(uint8_t opa)
{
	static const uint8_t mark[][2] = {{2, 3}, {8, 11}, {16, 17}};

	dg_opacity(opa);
	for (int i = 0; i < ARRAY_SIZE(mark); i++) {
		dg_fill(mark[i][0], 166 + 9, mark[i][1], 166 + 10, DG_WHITE);
	}
}

/* the stock widget's page (onboarding_stock_ext_Widget_init 0x52e890): the tile widened to the
 * canvas, its rows as on the tile, 1 px lower, from x 21 to the tile's right edge */
static void draw_stock_page(uint8_t opa)
{
	dg_opacity(opa);
	dg_frame(0, 0, HUB_CANVAS_W - 1, HUB_CANVAS_H - 1, DG_WHITE);
	for (int s = 0; s < ARRAY_SIZE(demo_stocks); s++) {
		const struct dg_demo_row *r = &demo_stocks[s];
		int y = 19 + 96 * s;

		dg_icon(BMP_UP, 21, y + 3, DG_WHITE);
		dg_label(r->a, 53, y, 156, DG_WHITE);
		dg_label_right(r->b, 560 - 126, y, 126, DG_WHITE);
		dg_label(r->c, 21, y + 34, 400, DG_WHITE);
		dg_label_right(r->d, 560 - 80, y + 34, 80, DG_WHITE);
	}
}

/* the mock dashboard (0x4bc27c) with its two tile dots, 6 x 6 at (206, 114 + 16 i), the other
 * one 0x222222, or 0x444444 under a tip (FUN_004b9074) */
static void draw_dashboard(uint8_t tile, uint8_t opa)
{
	const struct dg_demo demo = {
		.date = "Sun 13",
		.hour = "09",
		.minute = "53",
		.temp = "21\xc2\xb0"
			"C",
		.unread = "10",
		.battery = 60,
		.weather = 16,
		.widget = tile,
		.n = tile ? ARRAY_SIZE(demo_stocks) : ARRAY_SIZE(demo_news),
		.row = tile ? demo_stocks : demo_news,
	};

	dashboard_demo_draw(&demo, opa);
	dg_opacity(opa);
	for (int i = 0; i < 2; i++) {
		dg_fill(206, 114 + 16 * i, 211, 119 + 16 * i,
			i == tile ? DG_WHITE : opa == 255 ? 2 : DG_DIM);
	}
}

/* the bottom row's icon (0x200782d4, 24 x 24 at (12, 249)): our drawing of a list, the G2's
 * ROM 0x7c5d68 */
static void draw_row_icon(void)
{
	dg_opacity(255);
	for (int r = 0; r < 3; r++) {
		int y = OB_ROW_Y + 2 + 6 + 5 * r;

		dg_fill(12 + 4, y, 12 + 7, y + 1, DG_WHITE);
		dg_fill(12 + 10, y, 12 + 19, y + 1, DG_WHITE);
	}
}

/* the page's backdrop: what lies under its texts */
static void draw_view(const struct ob_view *v)
{
	const struct ob_page *p;

	if (v->reconnect || v->process == OB_NONE || v->process == OB_START_UP) {
		draw_row_icon();
		return;
	}
	if (v->process == OB_HEAD_UP) {
		/* the look up shows the dashboard as it is when it comes up (0x4bbb40) */
		if (v->looked) {
			draw_dashboard(0, 255);
		}
		return;
	}
	if (v->process != OB_TOUCH || v->sub > OB_LAST) {
		return;
	}
	p = &ob_pages[v->sub];
	if (p->dash) {
		draw_dashboard(v->tile, p->dash);
	}
	if (p->stock) {
		draw_stock_page(p->stock);
	}
	if (p->feature) {
		draw_feature(p->feature);
	}
	if (p->menu) {
		draw_menu(p->menu, p->menu_opa);
	}
}

/* the state the page's container carries: "PSSTsLR" */
static bool view_of_page(struct ob_view *v)
{
	char s[HUB_NAME_MAX + 1];

	if (hub_get_name(SID_ONBOARDING, C_STATE, s, sizeof(s)) != 7) {
		return false;
	}
	for (int i = 0; i < 7; i++) {
		s[i] -= '0';
	}
	*v = (struct ob_view){.process = s[0],
			      .sub = s[1] * 10 + s[2],
			      .tile = s[3],
			      .sel = s[4],
			      .looked = s[5],
			      .reconnect = s[6]};
	return true;
}

uint32_t onboarding_picture_now(void)
{
	struct ob_view v;

	if (!view_of_page(&v)) {
		return 1;
	}
	return crc32_ieee((const uint8_t *)&v, sizeof(v)) | 1;
}

void onboarding_picture_draw(void)
{
	struct ob_view v;

	if (view_of_page(&v)) {
		draw_view(&v);
	}
	dg_opacity(255);
}

/* ---- the page's containers (the master) ---- */

/* what publish() builds the page of: the hub copies it */
static struct {
	struct hub_container_def c[C_COUNT];
	char name[HUB_NAME_MAX];
	char menu[MENU_SHOWN * 24];
	char subs[MENU_SHOWN * 4];
	uint8_t glyph[24 / 2 * 24];
	uint8_t n;
} pc;

static struct hub_container_def *add(uint8_t id)
{
	struct hub_container_def *c = &pc.c[pc.n++];

	*c = (struct hub_container_def){.kind = HUB_KIND_TEXT, .id = id};
	return c;
}

/* a text of the menu's font (FG29) at (x, y), w x h */
static struct hub_container_def *add_text(uint8_t id, const char *s, size_t len, int x, int y,
					   int w, int h)
{
	struct hub_container_def *c = add(id);

	c->font = HUB_FONT_FG29;
	c->x = x;
	c->y = y;
	c->w = w;
	c->h = h;
	c->text = (struct hub_str){s, len};
	return c;
}

/*
 * A tip (FUN_004bbf64, FUN_004bc144): its text in a frame (1 px, 0x808080, radius 6, padding
 * 12) after the gesture's picture, at most 472 px wide, in a black box with 16 px more on one
 * side, 16 px above the bottom, in the middle; beside the menu (pages 10 and 16) at the right,
 * 8 px in, the text at most 471 px less the menu's box. The last page's text has no frame: it
 * stands in the middle of the canvas, its lines centred, 512 px wide.
 */
static void add_tip(const struct ob_page *p)
{
	const char *s = tip_text[p->tip];
	size_t len = strlen(s);
	int max_w = p->menu ? 471 - (menu_entry_w(p->menu) + 18) : 472;
	uint16_t ends[6];
	int n, w = 0, fw, fh, x0, y0;
	struct hub_container_def *c;

	if (p->tip == TIP_LEARNED) {
		c = add_text(C_TEXT, s, len, HUB_CANVAS_W / 2 - (512 + 16) / 2, 115, 512, 2 * OB_LH);
		c->flags = HUB_CF_CENTER;
		c->eye_dx = 16;
		return;
	}
	n = MIN(hub_text_wrap(HUB_FONT_FG29, s, len, max_w, 0, ends, ARRAY_SIZE(ends)),
		ARRAY_SIZE(ends));
	for (int i = 0, at = 0; i < n; at = ends[i++]) {
		int end = ends[i];

		while (end > at && (s[end - 1] == ' ' || s[end - 1] == '\n')) {
			end--;
		}
		w = MAX(w, hub_text_width(HUB_FONT_FG29, s + at, end - at));
	}
	fw = 1 + 12 + 36 + w + 12 + 1;
	fh = 1 + 12 + n * OB_LH + 12 + 1;
	y0 = HUB_CANVAS_H - 16 - fh;
	x0 = p->menu ? HUB_CANVAS_W - 8 - (fw + 16) : HUB_CANVAS_W / 2 - (fw + 16) / 2;
	c = add(C_TIP_BOX);
	c->flags = HUB_CF_OPAQUE;
	c->x = x0;
	c->y = y0;
	c->w = fw + 16;
	c->h = fh;
	c = add(C_TIP_FRAME);
	c->border_width = 1;
	c->border_color = OB_GREY;
	c->border_radius = 6;
	c->eye_dx = 16;
	c->x = x0;
	c->y = y0;
	c->w = fw;
	c->h = fh;
	memset(pc.glyph, 0, sizeof(pc.glyph));
	for (int r = 0; r < GLYPH_ROWS; r++) {
		for (int k = 0; k < 16; k++) {
			int x = 4 + k, y = (24 - GLYPH_ROWS) / 2 + r;

			if (glyphs[p->glyph][r] & BIT(15 - k)) {
				pc.glyph[y * 12 + x / 2] |= x & 1 ? 0x0f : 0xf0;
			}
		}
	}
	c = add(C_TIP_GLYPH);
	c->kind = HUB_KIND_IMAGE;
	c->eye_dx = 16;
	c->x = x0 + 13;
	c->y = y0 + 13 + (n * OB_LH - 24) / 2;
	c->w = c->img_w = 24;
	c->h = c->img_h = 24;
	c->pixels = pc.glyph;
	c = add_text(C_TEXT, s, len, x0 + 13 + 36, y0 + 13, w, n * OB_LH);
	c->item_w = max_w;
	c->eye_dx = 16;
}

/* the menu's labels (0x52a2ba: white in focus, 0x555554 otherwise, at the menu's opacity), 60
 * px into an entry after the icon's place (the G1 has no menu icons) or 24 px in the feature
 * menu, whose second and third entries carry a chevron (the G1's ">") 24 px from the right */
static void add_menu(uint8_t level, uint8_t sel, uint8_t opa)
{
	const char *const *names = level == 1 ? menu_names : feature_names;
	int entry = menu_entry_w(level);
	int lx = 1 + (level == 1 ? 60 : 24);
	char *m = pc.menu, *s = pc.subs;
	struct hub_container_def *c;

	for (int i = 0; i < MENU_SHOWN; i++) {
		uint8_t g = level_of(opa, i == sel ? DG_WHITE : OB_ITEM);

		m += sprintf(m, "%s%c%s", i ? "\n" : "", 0x10 + g, names[i]);
		s += sprintf(s, "%s%c%s", i ? "\n" : "", 0x10 + g,
			     level == 2 && (FEATURE_SUBS & BIT(i)) ? ">" : "");
	}
	c = add_text(C_MENU, pc.menu, m - pc.menu, lx, MENU_LABEL_Y, entry - lx,
		     (MENU_SHOWN - 1) * MENU_PITCH + OB_LH);
	c->flags = HUB_CF_LEVELS | HUB_CF_NOWRAP;
	c->line_space = MENU_PITCH - OB_LH;
	c->eye_dx = 16;
	if (level == 2) {
		c = add_text(C_MENU_SUBS, pc.subs, s - pc.subs, 1 + entry - 48, MENU_LABEL_Y, 24,
			     (MENU_SHOWN - 1) * MENU_PITCH + OB_LH);
		c->flags = HUB_CF_LEVELS | HUB_CF_NOWRAP | HUB_CF_CENTER;
		c->line_space = MENU_PITCH - OB_LH;
		c->eye_dx = 16;
	}
}

/* Translate's texts, as its real page has them (svc_speech.c): the pair 16 px right of the
 * mark at y 166, the demo text in three lines 28 px apart at the bottom */
static void add_feature(uint8_t opa)
{
	struct hub_container_def *c;

	c = add_text(C_PAIR, "ZH>EN", 5, 36, 166 - 5, HUB_CANVAS_W - 36, 27);
	c->font = HUB_FONT_BG27;
	c->flags = HUB_CF_NOWRAP;
	c->level = level_of(opa, DG_WHITE);
	c = add_text(C_DEMO, translate_demo, sizeof(translate_demo) - 1, 0, HUB_CANVAS_H - 3 * 28,
		     HUB_CANVAS_W, 3 * 28);
	c->font = HUB_FONT_BG27;
	c->line_space = 28 - 27;
	c->level = level_of(opa, DG_WHITE);
}

/* the containers of a state */
static void build(const struct ob_view *v)
{
	const char *row = NULL;

	pc.n = 0;
	add(C_STATE)->name = (struct hub_str){
		pc.name, snprintf(pc.name, sizeof(pc.name), "%u%02u%u%u%u%u", v->process, v->sub,
				  v->tile, v->sel, v->looked, v->reconnect)};
	if (v->reconnect) {
		row = "Please reconnect to finish onboarding...";
	} else if (v->process == OB_NONE) {
		row = "Setup your glasses using the Even Realities app.";
	} else if (v->process == OB_START_UP) {
		row = "Setting up\xe2\x80\xa6";
	}
	if (row != NULL) {
		/* the bottom row (0x200782d0: 576 px wide at the bottom, padding 12): the text 36
		 * px right of its icon */
		add_text(C_TEXT, row, strlen(row), 48, OB_ROW_Y, 516, OB_LH)->flags =
			HUB_CF_NOWRAP;
	} else if (v->process == OB_TOUCH && v->sub <= OB_LAST) {
		const struct ob_page *p = &ob_pages[v->sub];

		if (p->feature) {
			add_feature(p->feature);
		}
		if (p->menu) {
			add_menu(p->menu, p->menu == 1 ? MENU_TRANSLATE : v->sel, p->menu_opa);
		}
		if (p->tip) {
			add_tip(p);
		}
	}
}

/* ---- the master's state ---- */

static struct {
	struct ob_view v;
	uint8_t route; /* the touchProcess whose route of pages runs (5, 9); 0: none */
	bool open;     /* the page is the hub's */
	bool head;     /* the head was up at the last look */
	int64_t since; /* the page shown since */
} pg;

static K_MUTEX_DEFINE(pg_lock);
static void pg_poll(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(pg_work, pg_poll);

static void page_event(const struct hub_event *e)
{
	/* another page took the display (an event that comes after the page was opened again
	 * is an old one) */
	if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		k_mutex_lock(&pg_lock, K_FOREVER);
		if (hub_owner() != SID_ONBOARDING) {
			pg.open = false;
		}
		k_mutex_unlock(&pg_lock);
	}
}

/* the page as the state is now, opened or rebuilt (pg_lock held) */
static void publish(void)
{
	int err;

	build(&pg.v);
	if (pg.open && hub_owner() == SID_ONBOARDING) {
		err = hub_rebuild(SID_ONBOARDING, pc.c, pc.n);
	} else {
		err = hub_open_containers(SID_ONBOARDING, pc.c, pc.n, HUB_PF_BACKDROP,
					  page_event);
	}
	pg.open = err == 0;
	pg.since = k_uptime_get();
	if (pg.open) {
		k_work_reschedule(&pg_work, K_MSEC(OB_POLL_MS));
	}
}

/* the tutorial's next page (Onboarding_ProcessNext 0x4bb4a8: both routes run page by page to
 * the last one) */
static void next_page(void)
{
	if (pg.v.sub < OB_LAST) {
		pg.v.sub++;
		/* page 15: the feature menu comes with its first entry in focus (FUN_0052a9f6) */
		pg.v.sel = 0;
		publish();
	}
}

/*
 * The last page has gone (0x4b9914): with a route the onboarding is done, the glasses tell
 * the app (a CONFIG push, processId FINISH), mark it done and stop the page; without one they
 * go on to the head-up step and tell the app that.
 */
static void tutorial_end(void)
{
	if (pg.route != 0) {
		pg.route = 0;
		pg.v.process = OB_FINISH;
		onboarding_progress(OB_FINISH);
		hub_close(SID_ONBOARDING);
		pg.open = false;
		return;
	}
	pg.v.process = OB_HEAD_UP;
	pg.v.sub = 0;
	pg.v.looked = 0;
	onboarding_progress(OB_HEAD_UP);
	publish();
}

static void pg_poll(struct k_work *work)
{
	struct GlassesState *gs = get_dashboard_state();
	bool up = gs->imu.mode == 2;
	bool away = !link_active();
	int64_t age;

	k_mutex_lock(&pg_lock, K_FOREVER);
	if (!pg.open || hub_owner() != SID_ONBOARDING) {
		pg.open = false;
		k_mutex_unlock(&pg_lock);
		return;
	}
	/* the phone went away or came back: the reminder, then the step again (0x4bb6fc,
	 * Onboarding_ProcessStart); the tutorial waits meanwhile */
	if (away != pg.v.reconnect) {
		pg.v.reconnect = away;
		publish();
	}
	age = k_uptime_get() - pg.since;
	if (!pg.v.reconnect && pg.v.process == OB_TOUCH) {
		if ((OB_AUTO & BIT(pg.v.sub)) && age >= OB_STEP_MS) {
			next_page();
		} else if (pg.v.sub == 17 && age >= OB_SLIDE_MS) {
			next_page();
		} else if (pg.v.sub == OB_LAST && age >= OB_END_MS) {
			tutorial_end();
		}
	} else if (!pg.v.reconnect && pg.v.process == OB_HEAD_UP && up && !pg.head &&
		   !pg.v.looked) {
		/* the look up (page event 0x4b, taken once: 0x4b9e80) */
		pg.v.looked = 1;
		publish();
	}
	pg.head = up;
	if (pg.open) {
		k_work_reschedule(&pg_work, K_MSEC(OB_POLL_MS));
	}
	k_mutex_unlock(&pg_lock);
}

void onboarding_page_config(uint8_t process, uint8_t touch)
{
	/* the route of pages a touchProcess has (APP_DecodePbRxOnboardingInfo 0x4883ae, ROM
	 * 0x7d74a4): TOUCH_FULL_TUTORIAL from page 0, TOUCH_ACCESS_MENU from page 7 with the
	 * stock widget in front (0x4b951c); both to page 19. Another sub-step has none: the
	 * pages from 0, and the head-up step after them. */
	int first = process != OB_TOUCH ? -1 : touch == 9 ? 0 : touch == 5 ? 7 : -1;

	k_mutex_lock(&pg_lock, K_FOREVER);
	if (process == OB_FINISH) {
		/* the data handler 0x46dfd8: FINISH stops the page */
		pg.v.process = OB_FINISH;
		pg.route = 0;
		if (pg.open) {
			hub_close(SID_ONBOARDING);
			pg.open = false;
		}
		k_mutex_unlock(&pg_lock);
		return;
	}
	if (!pg.open || hub_owner() != SID_ONBOARDING) {
		/* the page starts (its INIT 0x4bc8f8): the first tile, nothing held */
		pg.v = (struct ob_view){.process = OB_NONE};
		pg.route = 0;
		pg.head = get_dashboard_state()->imu.mode == 2;
	}
	if (first >= 0) {
		pg.route = touch;
		pg.v.sub = first;
		if (touch == 5) {
			pg.v.tile = 1;
		}
	} else if (process != pg.v.process) {
		/* another step: from its start (the route stays with TOUCH only) */
		pg.v.sub = 0;
		if (process != OB_TOUCH) {
			pg.route = 0;
		}
	}
	pg.v.process = process;
	pg.v.sel = 0;
	pg.v.looked = 0;
	pg.v.reconnect = !link_active();
	publish();
	k_mutex_unlock(&pg_lock);
}

bool onboarding_page_gesture(uint8_t event, uint8_t bar)
{
	bool took;

	k_mutex_lock(&pg_lock, K_FOREVER);
	/* the page takes every gesture while it is in front; "long press function is
	 * disabled!" there, and the menu's gesture too (inputEventDataHandler 0x44480a) */
	took = pg.open && hub_owner() == SID_ONBOARDING && hub_shown() &&
	       event != INPUT_DECA_CLICK;
	if (took && pg.v.process == OB_TOUCH && !pg.v.reconnect) {
		uint8_t s = pg.v.sub;
		/* what slides: the tiles at page 2, the feature menu at page 16 */
		enum page_gesture g = input_page_gesture(event, bar, s == 2 || s == 16);
		bool hold = event == INPUT_CLICK_THEN_LONG_PRESS;

		/* each page's gesture (0x4b9e80, 0x4ba9a6, the stock page's 0x52e594) */
		switch (s) {
		case 0:
		case 6:
			if (g == PAGE_BACK) {
				next_page();
			}
			break;
		case 2:
			if (g == PAGE_NEXT) {
				/* the next tile: the stocks (FUN_004b9c28) */
				pg.v.tile = 1;
				next_page();
			}
			break;
		case 4:
		case 10:
			if (g == PAGE_CLICK) {
				next_page();
			}
			break;
		case 8:
		case 14:
			if (hold) {
				next_page();
			}
			break;
		case 16:
			/* the feature menu's focus moves round (FUN_0052aa4a); a click on "Close"
			 * ends the feature */
			if (g == PAGE_NEXT || g == PAGE_PREV) {
				pg.v.sel = (pg.v.sel + (g == PAGE_NEXT ? 1 : ARRAY_SIZE(feature_names) - 1)) %
					   ARRAY_SIZE(feature_names);
				publish();
			} else if (g == PAGE_CLICK && pg.v.sel == FEATURE_CLOSE) {
				next_page();
			}
			break;
		default:
			break;
		}
	}
	k_mutex_unlock(&pg_lock);
	return took;
}
