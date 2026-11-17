/*
 * The glasses' menu as a G2 draws it, and what a G2 shows over a running app (sys_menu.h):
 *
 * - the view: a G2's menu page (app 3, menu_page.c), built from hub containers: the frame, the
 *   visible rows' names as one text of five lines 50 px apart, and for the custom menus two
 *   narrow columns for the marks. The G1 has no menu icons: the launcher's rows keep the
 *   G2's place for them, the marks are glyphs of the G1's font (">", the check mark, "...").
 * - the feature menu over an app: "Display off", the app's entries (with one level of
 *   options under an entry), "Brightness", "Close" (menu_fill_custom_top_level 0x45f1e0,
 *   menu_inject_event 0x460698, what the menu does when it has closed: 0x464700).
 * - "Display off" (flag 0x20078485): a black box over the app's page, which goes on under it.
 * - the brightness page (app 0x111, brightness_page.c).
 * - the legal page over an app's page.
 *
 * All of them are overlays of the hub page they lie over (hub_overlay_open()); the menu's
 * view is also what the launcher's own page is made of (ui/sys_pages.c). Their events come on
 * the system work queue, the gestures on the input thread, the apps' calls on the BLE work
 * thread: `lock` guards the state, and is not held while an app's callback runs.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/ble/report.h"
#include "services/storage/file_storage.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

/* container ids no app uses (the close question's are 252, 253) */
enum {
	ID_HINT = 236, /* and 237 */
	ID_LEGAL_BG = 238,
	ID_LEGAL = 239,
	ID_BR_ROOT = 240,
	ID_BR_FRAME = 241,
	ID_BR_SUN = 242,
	ID_BR_BARS = 243,
	ID_OFF = 244,
	ID_ROOT = 245,
	ID_FRAME = 246,
	ID_LABELS = 247,
	ID_SUBS = 248,
	ID_CHECKS = 249,
};

#define VIEW_ROWS 5  /* visible rows (a list viewport of 250 px) */
#define ROW_H     50 /* ROM 0x7c8144 */
#define FG_LINE_H 29 /* line height of the menu's font (HUB_FONT_FG29) */
#define ROWS_TOP  30 /* y of the first row's label: frame pad 19 + border 1 + label y 10 */
#define EYE_DX    16 /* the frame's x on the left lens (role 2) */
/* options of an entry (menu_fill_items_from_nodes 0x45e58c takes 39; a language list has 20) */
#define SUB_ROWS  (SYS_MENU_ROWS_MAX - 1)

static K_MUTEX_DEFINE(lock);

/* ---- the view ---- */

static struct {
	const char *const *names;
	const uint8_t *marks;
	uint8_t n, sel;
	uint8_t owner; /* of the page the view's containers are on; 0: none */
	bool custom;
} mv;

/* first visible row: the focus stays on the third one where the list allows it
 * (calculate_scroll_position_for_item 0x46006c) */
static int view_top(void)
{
	return CLAMP(mv.sel - 2, 0, MAX(mv.n - VIEW_ROWS, 0));
}

/* the bytes of a name that are shown: SYS_MENU_NAME_MAX at most, whole characters */
static size_t name_len(const char *s)
{
	size_t len = 0;

	while (len <= SYS_MENU_NAME_MAX && s[len] != '\0') {
		len++;
	}
	if (len > SYS_MENU_NAME_MAX) {
		for (len = SYS_MENU_NAME_MAX; len && (s[len] & 0xc0) == 0x80; len--) {
		}
	}
	return len;
}

/*
 * One column of the visible rows as the text of its container: a line a row, each led by the
 * grey level of its row (white in focus, 0x444444 otherwise: FUN_004622b2). col 0: the names;
 * 1: the ">" of the rows that open a level; 2: the mark of an option.
 */
static size_t view_column(int col, char *out)
{
	static const char *const mark[] = {"", ">", "\xe2\x9c\x93", "..."};
	char *p = out;

	for (int k = 0, i = view_top(); k < VIEW_ROWS && i < mv.n; k++, i++) {
		uint8_t m = mv.marks != NULL ? mv.marks[i] : SYS_MENU_MARK_NONE;
		const char *s = mv.names[i] != NULL ? mv.names[i] : "";
		size_t len;

		if (col != 0) {
			s = (col == 1) == (m == SYS_MENU_MARK_SUB) ? mark[m] : "";
		}
		len = name_len(s);
		if (k) {
			*p++ = '\n';
		}
		*p++ = (char)(0x10 + (i == mv.sel ? 15 : HUB_LEVEL_DIM));
		for (size_t j = 0; j < len; j++) {
			/* a name from the phone must not set levels or break the line */
			*p++ = (uint8_t)s[j] < 0x20 ? ' ' : s[j];
		}
	}
	return p - out;
}

#define LABELS_CAP (VIEW_ROWS * (SYS_MENU_NAME_MAX + 2))
#define MARKS_CAP  (VIEW_ROWS * 5)

static void view_draw(void)
{
	char text[LABELS_CAP];
	size_t len = view_column(0, text);

	hub_set_text(mv.owner, ID_LABELS, text, len);
	if (mv.custom) {
		len = view_column(1, text);
		hub_set_text(mv.owner, ID_SUBS, text, len);
		len = view_column(2, text);
		hub_set_text(mv.owner, ID_CHECKS, text, len);
	}
}

/* the widest of n names in the menu's font */
static int names_width(const char *const *names, uint8_t n)
{
	int w = 0;

	for (int i = 0; i < n; i++) {
		if (names[i] != NULL) {
			w = MAX(w, hub_text_width(HUB_FONT_FG29, names[i], name_len(names[i])));
		}
	}
	return w;
}

/* text_w: the width the view is sized for (0: its own names'); page_flags: the HUB_PF_* of a
 * page of its own */
static int view_open(uint8_t owner, const char *const *names, const uint8_t *marks, uint8_t n,
		     uint8_t sel, bool custom, int text_w, uint32_t page_flags, hub_event_cb cb)
{
	char labels[LABELS_CAP], subs[MARKS_CAP], checks[MARKS_CAP];
	struct hub_container_def c[5] = {0};
	bool overlay = owner == HUB_OWNER_NONE;
	int frame_w, label_x, label_w, err;
	int k = 0;

	mv.names = names;
	mv.marks = marks;
	mv.n = MIN(n, SYS_MENU_ROWS_MAX);
	mv.sel = sel < mv.n ? sel : 0;
	mv.custom = custom;
	if (text_w == 0) {
		text_w = names_width(names, mv.n);
	}
	if (custom) {
		/* FUN_00463470: the text 142..205 wide, the list 84 more (even), the frame 2
		 * more; a label without an icon starts 24 px into its row, 10 px into the list */
		label_w = (CLAMP(text_w, 142, 205) + 1) & ~1;
		frame_w = label_w + 84 + 2;
		label_x = 1 + 10 + 14;
	} else {
		/* menu_build_level_objects 0x462f66: the box 96 px wider than the widest name
		 * (at most 272, even), the frame 16 less; the label after the icon's place */
		frame_w = ((MIN(text_w + 96, 272) + 1) & ~1) - 16;
		label_w = frame_w + 16 - 96;
		label_x = 63;
	}
	/* the page's root: black, 16 px wider than the frame, the same on both lenses; beside
	 * it the app's page or the dashboard under the menu shows, darkened */
	c[k++] = (struct hub_container_def){.kind = HUB_KIND_TEXT,
					    .id = ID_ROOT,
					    .flags = HUB_CF_OPAQUE | HUB_CF_DIM_UNDER,
					    .w = frame_w + 16,
					    .h = HUB_CANVAS_H};
	c[k++] = (struct hub_container_def){.kind = HUB_KIND_TEXT,
					    .id = ID_FRAME,
					    .border_width = 1,
					    .border_color = 15,
					    .border_radius = 6,
					    .eye_dx = EYE_DX,
					    .w = frame_w,
					    .h = HUB_CANVAS_H};
	/* the rows' names; the slides come as its SCROLL events (it never has to scroll) */
	c[k++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = ID_LABELS,
		.flags = HUB_CF_CAPTURE | HUB_CF_SLIDES | HUB_CF_LEVELS | HUB_CF_NOWRAP,
		.font = HUB_FONT_FG29,
		.line_space = ROW_H - FG_LINE_H,
		.eye_dx = EYE_DX,
		.x = label_x,
		.y = ROWS_TOP,
		.w = label_w,
		.h = (VIEW_ROWS - 1) * ROW_H + FG_LINE_H,
		.cap = LABELS_CAP,
		.text = {labels, view_column(0, labels)},
	};
	if (custom) {
		/* the chevron's 24 px box ends 34 px before the list's right edge, a mark's is
		 * the middle of the 40 px that end with the label (0x4636d0, FUN_00462488) */
		c[k] = c[k - 1];
		c[k].id = ID_SUBS;
		c[k].flags = HUB_CF_LEVELS | HUB_CF_NOWRAP | HUB_CF_CENTER;
		c[k].x = 1 + 10 + label_w + 84 - 24 - 34;
		c[k].w = 24;
		c[k].cap = MARKS_CAP;
		c[k].text = (struct hub_str){subs, view_column(1, subs)};
		k++;
		c[k] = c[k - 1];
		c[k].id = ID_CHECKS;
		c[k].x = label_x + label_w - 40;
		c[k].w = 40;
		c[k].text = (struct hub_str){checks, view_column(2, checks)};
		k++;
	}
	if (overlay) {
		err = hub_overlay_open(c, k, cb, 0);
		owner = hub_owner();
	} else {
		err = hub_open_containers(owner, c, k, page_flags, cb);
	}
	mv.owner = err ? HUB_OWNER_NONE : owner;
	return err;
}

int sys_menu_view_open(uint8_t owner, const char *const *names, const uint8_t *marks, uint8_t n,
		       uint8_t sel, bool custom, uint32_t page_flags, hub_event_cb cb)
{
	int err;

	k_mutex_lock(&lock, K_FOREVER);
	err = view_open(owner, names, marks, n, sel, custom, 0, page_flags, cb);
	k_mutex_unlock(&lock);
	return err;
}

int sys_menu_view_move(int step)
{
	int sel;

	k_mutex_lock(&lock, K_FOREVER);
	if (mv.n != 0) {
		/* "at first item, wrap to last" and the other way (0x4604a8) */
		mv.sel = (mv.sel + mv.n + step) % mv.n;
		view_draw();
	}
	sel = mv.sel;
	k_mutex_unlock(&lock);
	return sel;
}

int sys_menu_view_sel(void)
{
	return mv.sel;
}

/* ---- the feature menu ---- */

enum {
	ROW_FREE = 0xf0,       /* while the top level is laid out: no row yet */
	ROW_BACK = 0xf1,       /* the sub level's first row (action 0xff1) */
	ROW_DISPLAY_OFF = 0xf2,
	ROW_CLOSE = 0xf3,
	ROW_BRIGHTNESS = 0xf4,
};

/* what lies over the app's page */
enum {
	UP_NONE,
	UP_MENU,
	UP_OFF,
	UP_BRIGHTNESS,
	UP_LEGAL,
	UP_HINT,
	UP_QUESTION,
};

static struct {
	/* the app's entries (sys_menu_set_app_items()) */
	struct sys_menu_item *items;
	sys_menu_pick_cb cb;
	uint8_t owner;
	uint8_t n;
	uint8_t flags;
	/* the menu that is up */
	uint8_t up;
	uint8_t level;                  /* 0: the top rows, 1: an entry's options */
	uint8_t parent;                 /* level 1: the top level's row to go back to, */
	uint8_t item;                   /* and the entry whose options show */
	uint8_t row[SYS_MENU_ROWS_MAX]; /* each row: ROW_*, or the entry / option it is */
	const char *names[SYS_MENU_ROWS_MAX];
	uint8_t marks[SYS_MENU_ROWS_MAX];
	uint8_t rows;
	uint8_t step; /* the brightness page's */
	sys_menu_answer_cb answer; /* the question's */
	/* entries the app registered anew while its menu was up: the menu goes on showing the
	 * ones it opened with, and these are the ones the next opening shows (a G2's
	 * menu_set_custom 0x45ed92 does not rebuild an open menu: navigation's travel mode
	 * row is ticked in the open menu after the route's page gave way) */
	struct {
		struct sys_menu_item *items;
		sys_menu_pick_cb cb;
		uint8_t n;
		uint8_t flags;
		bool set;
	} next;
} fm;

static void menu_event(const struct hub_event *e);
static void off_event(const struct hub_event *e);
static void brightness_event(const struct hub_event *e);
static void legal_event(const struct hub_event *e);
static void hint_event(const struct hub_event *e);
static void question_event(const struct hub_event *e);
static void close_fn(struct k_work *work);
static void hint_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(close_work, close_fn);
static K_WORK_DELAYABLE_DEFINE(hint_work, hint_fn);

/* the entry of a top-level row, NULL for the fixed rows */
static struct sys_menu_item *item_of(uint8_t row)
{
	return row < fm.n ? &fm.items[row] : NULL;
}

/* the next row of the top level that nothing stands in yet becomes `row` */
static void put_row(uint8_t row)
{
	int k = 0;

	while (fm.row[k] != ROW_FREE) {
		k++;
	}
	fm.row[k] = row;
}

/*
 * The top level's rows (menu_fill_custom_top_level 0x45f1e0; firmware 2.3.2.14 0x45e6fc): an
 * entry that names its row stands there; "Display off", the other entries in their order,
 * "Brightness" and "Close" take the rows that are left, in that order. Entries that name the
 * same row or one beyond the menu: all in their order ("fallback to default order").
 */
static void fill_top(void)
{
	bool off = !(fm.flags & SYS_MENU_NO_DISPLAY_OFF);
	int n = MIN(fm.n, SYS_MENU_ROWS_MAX - 2 - off);
	int rows = n + 2 + off;
	bool placed = true;

	memset(fm.row, ROW_FREE, rows);
	for (int i = 0; i < n && placed; i++) {
		uint8_t pos = fm.items[i].pos;

		if (pos != 0 && (pos > rows || fm.row[pos - 1] != ROW_FREE)) {
			placed = false;
			memset(fm.row, ROW_FREE, rows);
		} else if (pos != 0) {
			fm.row[pos - 1] = i;
		}
	}
	if (off) {
		put_row(ROW_DISPLAY_OFF);
	}
	for (int i = 0; i < n; i++) {
		if (!placed || fm.items[i].pos == 0) {
			put_row(i);
		}
	}
	put_row(ROW_BRIGHTNESS);
	put_row(ROW_CLOSE);
	for (int k = 0; k < rows; k++) {
		const struct sys_menu_item *it = item_of(fm.row[k]);
		/* "Brightness" carries the chevron too (0x4636d0: action 0xff4) */
		bool sub = it != NULL ? it->options != NULL && it->option_count != 0
				      : fm.row[k] == ROW_BRIGHTNESS;

		fm.names[k] = it != NULL                         ? it->name
			      : fm.row[k] == ROW_DISPLAY_OFF ? "Display off"
			      : fm.row[k] == ROW_BRIGHTNESS  ? "Brightness"
							     : "Close";
		fm.marks[k] = sub ? SYS_MENU_MARK_SUB : SYS_MENU_MARK_NONE;
	}
	fm.rows = rows;
}

/* the rows of the level that is up, and the marks of its entries as they are now */
static void fill_rows(void)
{
	const struct sys_menu_item *it;
	int k = 0;

	if (fm.level == 0) {
		fill_top();
		return;
	}
	it = &fm.items[fm.item];
	/* menu_fill_items_from_nodes (0x45f070): the row that leads back, then the options. A
	 * G2 draws an arrow icon in it. */
	fm.names[k] = "<";
	fm.marks[k] = SYS_MENU_MARK_NONE;
	fm.row[k++] = ROW_BACK;
	for (int i = 0; i < MIN(it->option_count, SUB_ROWS); i++) {
		fm.names[k] = it->options[i];
		fm.marks[k] = i == it->pending ? SYS_MENU_MARK_BUSY
			      : (it->multi ? (it->checked >> i) & 1 : i == it->checked)
				      ? SYS_MENU_MARK_CHECK
				      : SYS_MENU_MARK_NONE;
		fm.row[k++] = i;
	}
	fm.rows = k;
}

/* the width a G2 sizes a custom menu for: the widest text of all its levels (FUN_00463470) */
static int menu_text_width(void)
{
	static const char *const fixed[] = {"Display off", "Brightness", "Close"};
	int w = names_width(fixed, ARRAY_SIZE(fixed));

	for (int i = 0; i < fm.n; i++) {
		const struct sys_menu_item *it = &fm.items[i];

		w = MAX(w, names_width(&it->name, 1));
		if (it->options != NULL) {
			w = MAX(w, names_width(it->options, MIN(it->option_count, SUB_ROWS)));
		}
	}
	return w;
}

/* shows a level of the menu that is up: its rows, the focus on `sel` */
static void show_level(uint8_t level, uint8_t sel)
{
	fm.level = level;
	fill_rows();
	mv.n = fm.rows;
	mv.sel = sel < fm.rows ? sel : 0;
	view_draw();
}

static void menu_open(void)
{
	fm.level = 0;
	fill_rows();
	if (view_open(HUB_OWNER_NONE, fm.names, fm.marks, fm.rows, 0, true, menu_text_width(), 0,
		      menu_event) == 0) {
		fm.up = UP_MENU;
	}
}

/*
 * The app the menu belongs to replaced its page's containers under it, which took the menu's
 * away. On a G2 the menu stays over the app whose page changes behind it (navigation's
 * "Switching travel mode" and its rerouting, the teleprompter's file list arriving): it is put
 * back as it was, the same level and row in focus, with the entries' marks as they are now.
 */
static void menu_gone(void);

static void menu_reopen(void)
{
	uint8_t sel = mv.sel;

	if (fm.level == 1 &&
	    (fm.items == NULL || fm.item >= fm.n || fm.items[fm.item].options == NULL)) {
		/* the entry whose options were up is not there any more */
		fm.level = 0;
		sel = 0;
	}
	fill_rows();
	if (view_open(HUB_OWNER_NONE, fm.names, fm.marks, fm.rows, sel < fm.rows ? sel : 0, true,
		      menu_text_width(), 0, menu_event) == 0) {
		fm.up = UP_MENU;
	} else {
		menu_gone();
	}
}

/* the app's entries from now on */
static void items_set(uint8_t owner, struct sys_menu_item *items, uint8_t n, uint8_t flags,
		      sys_menu_pick_cb cb)
{
	fm.owner = owner;
	fm.items = items;
	fm.n = items != NULL ? MIN(n, SYS_MENU_ROWS_MAX - 3) : 0;
	fm.flags = flags;
	fm.cb = cb;
	fm.next.set = false;
}

/* the menu has gone: what the app registered meanwhile is what it has now */
static void menu_gone(void)
{
	if (fm.next.set) {
		items_set(fm.owner, fm.next.items, fm.next.n, fm.next.flags, fm.next.cb);
	}
}

static void overlay_close(void)
{
	if (fm.up != UP_NONE) {
		fm.up = UP_NONE;
		mv.owner = HUB_OWNER_NONE;
		hub_overlay_close();
	}
	menu_gone();
}

/* whatever lies over the app's page goes, the launcher (ui/sys_pages.c) too */
static void overlay_clear(void)
{
	fm.up = UP_NONE;
	mv.owner = HUB_OWNER_NONE;
	hub_overlay_close();
	menu_gone();
}

/* "MENU: send system exit notify" 500 ms after the menu closed (0x464700): the app ends
 * itself, with its own notice and push */
static void close_fn(struct k_work *work)
{
	hub_exit_notify(fm.owner);
}

/* ---- "Display off" ---- */

static const struct hub_container_def off_c = {
	.kind = HUB_KIND_TEXT,
	.id = ID_OFF,
	.flags = HUB_CF_OPAQUE,
	.w = HUB_CANVAS_W,
	.h = HUB_CANVAS_H,
};

/* "MENU: display off now": the app's page goes on, unseen, and is told nothing */
static void display_off(void)
{
	if (hub_overlay_open(&off_c, 1, off_event, HUB_OVL_QUIET) == 0) {
		fm.up = UP_OFF;
	}
}

/* While the display is off a click, a slide and a long press do nothing ("menu is off, no
 * action", 0x44480a); a double click wakes it, which is all that every app's page does with
 * one then (0x4f7d5e, 0x5a3e6c, 0x5a7dc6 ...). */
static void off_event(const struct hub_event *e)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_OFF) {
		if (e->type == HUB_EVT_DOUBLE_CLICK) {
			overlay_close();
		} else if (e->type == HUB_EVT_SYSTEM_EXIT) {
			/* the page closed, or its owner put something over it */
			fm.up = UP_NONE;
		}
	}
	k_mutex_unlock(&lock);
}

void sys_menu_display_wake(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_OFF) {
		overlay_close();
	}
	k_mutex_unlock(&lock);
}

/* ---- the brightness page ---- */

#define BR_STEPS  10 /* 10, 20 ... 100 % (ROM 0x7c2b20) */
#define BR_BARS_W 18 /* the marker's width; the segments are 14 wide, 2 px in */
#define BR_BARS_H 82 /* from the marker's highest place to the lowest segment */
#define BR_SUN    0x23 /* the G1's sun icon (20 x 26), in the place of the G2's 24 x 24 one */

/* the panel's level 0..42 of a brightness in percent, as the settings service scales it */
static uint8_t panel_level(int percent)
{
	return (uint8_t)((percent * 42 + 50) / 100);
}

/* the step nearest to the brightness in force (FUN_005c6422) */
static uint8_t brightness_step(void)
{
	const struct jbd_panel_context *p = &get_dashboard_state()->panel;
	int percent = p->app_brightness != 0 &&
				      panel_level(p->app_brightness) == p->panel_brightness_level
			      ? p->app_brightness
			      : (p->panel_brightness_level * 100 + 21) / 42;

	return (uint8_t)CLAMP((percent + 5) / 10 - 1, 0, BR_STEPS - 1);
}

/*
 * The level's picture (FUN_005c6452), 18 x 82 from the frame's (3, 33): two grey segments of
 * 14 x 2 px, 4 px apart, for every step up to the level, and the white marker of 18 x 2 px
 * above them, 8 px higher with every step.
 */
static void brightness_draw(uint8_t owner)
{
	uint8_t row[(BR_BARS_W + 1) / 2];
	int marker = 72 - 8 * fm.step;

	if (hub_image_begin(owner, ID_BR_BARS, BR_BARS_W, BR_BARS_H) != 0) {
		return;
	}
	for (int y = 0; y < BR_BARS_H; y++) {
		int d = BR_BARS_H - 1 - y;

		memset(row, 0, sizeof(row));
		if (y == marker || y == marker + 1) {
			memset(row, 0xff, sizeof(row));
		} else if (d % 4 < 2 && d / 4 < 2 * (fm.step + 1)) {
			memset(&row[1], 0x77, sizeof(row) - 2);
		}
		hub_image_data(owner, ID_BR_BARS, y * sizeof(row), row, sizeof(row));
	}
	hub_image_end(owner, ID_BR_BARS);
}

/* brightness_apply_step (0x5c64ca): the level in force at once, and the app is told */
static void brightness_set(uint8_t owner, int step)
{
	struct GlassesState *gs = get_dashboard_state();
	int percent;

	step = CLAMP(step, 0, BR_STEPS - 1);
	if (step == fm.step) {
		return;
	}
	fm.step = (uint8_t)step;
	percent = (step + 1) * 10;
	gs->panel.app_brightness = (uint8_t)percent;
	gs->panel.set_brightness_cb(&gs->panel, panel_level(percent));
	report_event_to_phone(0x12);
	brightness_draw(owner);
}

/* "MENU: open brightness app": a small page at the left edge, over the app's (FUN_005c65e2) */
static void brightness_open(void)
{
	struct hub_container_def c[] = {
		/* the page's root, black; it takes the slides */
		{.kind = HUB_KIND_TEXT,
		 .id = ID_BR_ROOT,
		 .flags = HUB_CF_OPAQUE | HUB_CF_CAPTURE | HUB_CF_SLIDES,
		 .y = 85,
		 .w = 41,
		 .h = 121},
		{.kind = HUB_KIND_TEXT,
		 .id = ID_BR_FRAME,
		 .border_width = 1,
		 .border_color = 15,
		 .border_radius = 4,
		 .eye_dx = EYE_DX,
		 .y = 86,
		 .w = 24,
		 .h = 119},
		{.kind = HUB_KIND_IMAGE,
		 .id = ID_BR_SUN,
		 .eye_dx = EYE_DX,
		 .x = 2,
		 .y = 90,
		 .w = 20,
		 .h = 26},
		{.kind = HUB_KIND_IMAGE,
		 .id = ID_BR_BARS,
		 .eye_dx = EYE_DX,
		 .x = 3,
		 .y = 119,
		 .w = BR_BARS_W,
		 .h = BR_BARS_H},
	};
	const uint8_t *sun;
	int w = 0, h = 0;

	if (resource_manger_get(4, BR_SUN, &w, &h, &sun, NULL) == 0) {
		c[2].pixels = sun;
		c[2].img_w = (uint16_t)w;
		c[2].img_h = (uint16_t)h;
	}
	if (hub_overlay_open(c, ARRAY_SIZE(c), brightness_event, 0) != 0) {
		return;
	}
	fm.up = UP_BRIGHTNESS;
	fm.step = brightness_step();
	brightness_draw(hub_owner());
}

/* the page's input (0x5c67fc): a slide forward is a step down, a slide back a step up, a
 * double click closes the page, a click does nothing; the level is stored when it closes */
static void brightness_event(const struct hub_event *e)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_BRIGHTNESS) {
		switch (e->type) {
		case HUB_EVT_SCROLL_BOTTOM:
			brightness_set(e->owner, fm.step - 1);
			break;
		case HUB_EVT_SCROLL_TOP:
			brightness_set(e->owner, fm.step + 1);
			break;
		case HUB_EVT_DOUBLE_CLICK:
			overlay_close();
			__fallthrough;
		case HUB_EVT_SYSTEM_EXIT:
			/* "brightness DISPLAY_EXIT, save settings" */
			fm.up = UP_NONE;
			storage_commit_request(0, 0);
			break;
		default:
			break;
		}
	}
	k_mutex_unlock(&lock);
}

/* ---- the legal page over an app ---- */

void sys_menu_legal_over(const struct hub_container_def *def)
{
	struct hub_container_def c[2] = {
		{.kind = HUB_KIND_TEXT,
		 .id = ID_LEGAL_BG,
		 .flags = HUB_CF_OPAQUE,
		 .w = HUB_CANVAS_W,
		 .h = HUB_CANVAS_H},
		*def,
	};

	c[1].id = ID_LEGAL;
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_OFF || fm.up == UP_MENU || fm.up == UP_BRIGHTNESS) {
		overlay_close();
	}
	if (fm.up == UP_NONE && hub_overlay_open(c, ARRAY_SIZE(c), legal_event, 0) == 0) {
		fm.up = UP_LEGAL;
	}
	k_mutex_unlock(&lock);
}

static void legal_event(const struct hub_event *e)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_LEGAL) {
		if (e->type == HUB_EVT_DOUBLE_CLICK) {
			/* its input handler 0x5dc5fa: RequestDisplayStop(0x109) */
			overlay_close();
		} else if (e->type == HUB_EVT_SYSTEM_EXIT) {
			fm.up = UP_NONE;
		}
	}
	k_mutex_unlock(&lock);
}

/* ---- the system hint and a question over an app ---- */

/* our drawing in the place of the long-press hint's 24 x 24 icon: a list of three rows, 18 x 14
 * (two pixels a byte) */
#define HINT_ICON_W 18
#define HINT_ICON_H 14
#define HINT_ROW    {0xff, 0x00, 0x0f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}
static const uint8_t hint_icon[HINT_ICON_H][(HINT_ICON_W + 1) / 2] = {
	[0] = HINT_ROW,  [1] = HINT_ROW,  [6] = HINT_ROW,
	[7] = HINT_ROW,  [12] = HINT_ROW, [13] = HINT_ROW,
};

uint8_t sys_menu_hint_build(const char *text, struct hub_container_def c[3], uint8_t id, bool icon)
{
	size_t len = strlen(text);
	/* an icon takes 24 px and 12 more before the text (system_hint_render, 2.3.2.14
	 * 0x50003e) */
	int lead = icon ? 36 : 0;
	/* the text is cut ("...") beyond 474 px, the icon's 36 px included */
	int tw = MIN(hub_text_width(HUB_FONT_FG29, text, len) + 1, 474 - lead);
	int w = lead + tw + 2 * (1 + 12);

	/* the pill: as wide as its content, 12 px of padding beside and 6 above and below the
	 * line, in the middle of the top edge (LVGL's middle: 288 less half the width); the
	 * left lens's lies 16 px into a root that is 16 px wider */
	c[0] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id,
		/* it takes the input: a slide closes it as a click does */
		.flags = HUB_CF_OPAQUE | HUB_CF_CAPTURE | HUB_CF_SLIDES,
		.border_width = 1,
		.border_color = 15,
		.border_radius = 6,
		.eye_dx = 8,
		.x = HUB_CANVAS_W / 2 - w / 2,
		.w = w,
		.h = FG_LINE_H + 2 * (1 + 6),
	};
	c[1] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id + 1,
		.flags = HUB_CF_DOTS,
		.font = HUB_FONT_FG29,
		.eye_dx = 8,
		.x = c[0].x + 13 + lead,
		.y = 7,
		.w = tw,
		.h = FG_LINE_H,
		.text = {text, len},
	};
	if (!icon) {
		return 2;
	}
	/* in the middle of the icon's box at (13, 9) of the pill */
	c[2] = (struct hub_container_def){
		.kind = HUB_KIND_IMAGE,
		.id = id + 2,
		.eye_dx = 8,
		.x = c[0].x + 13 + (24 - HINT_ICON_W) / 2,
		.y = 9 + (24 - HINT_ICON_H) / 2,
		.w = HINT_ICON_W,
		.h = HINT_ICON_H,
		.img_w = HINT_ICON_W,
		.img_h = HINT_ICON_H,
		.pixels = &hint_icon[0][0],
	};
	return 3;
}

void sys_menu_hint(const char *text)
{
	struct hub_container_def c[3];

	k_mutex_lock(&lock, K_FOREVER);
	/* a page over the app's (the menu, the brightness page) closes for it */
	overlay_clear();
	if (hub_overlay_open(c, sys_menu_hint_build(text, c, ID_HINT, false), hint_event, 0) ==
	    0) {
		fm.up = UP_HINT;
		/* "hint timeout, auto exit" */
		k_work_reschedule(&hint_work, K_MSEC(4000));
	}
	k_mutex_unlock(&lock);
}

static void hint_fn(struct k_work *work)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_HINT) {
		overlay_close();
	}
	k_mutex_unlock(&lock);
}

/* a click, a double click or a slide closes the hint at once (0x4fef22); the pad's release
 * does not */
static void hint_event(const struct hub_event *e)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_HINT) {
		if (e->type == HUB_EVT_CLICK || e->type == HUB_EVT_DOUBLE_CLICK ||
		    e->type == HUB_EVT_SCROLL_TOP || e->type == HUB_EVT_SCROLL_BOTTOM) {
			overlay_close();
		} else if (e->type == HUB_EVT_SYSTEM_EXIT) {
			fm.up = UP_NONE;
		}
	}
	k_mutex_unlock(&lock);
}

bool sys_menu_question(const char *title, sys_menu_answer_cb answer)
{
	struct hub_container_def c[2];
	char opts[HUB_QUESTION_OPTS];
	bool up = false;

	k_mutex_lock(&lock, K_FOREVER);
	overlay_clear();
	if (hub_overlay_open(c, hub_question_build(title, c, opts), question_event, 0) == 0) {
		fm.up = UP_QUESTION;
		fm.answer = answer;
		up = true;
	}
	k_mutex_unlock(&lock);
	return up;
}

bool sys_menu_question_up(void)
{
	return fm.up == UP_QUESTION;
}

static void question_event(const struct hub_event *e)
{
	sys_menu_answer_cb answer = NULL;
	bool yes = false;

	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_QUESTION) {
		if (e->type == HUB_EVT_SYSTEM_EXIT) {
			fm.up = UP_NONE;
		} else {
			switch (hub_question_input(e->owner, e)) {
			case HUB_Q_YES:
				yes = true;
				__fallthrough;
			case HUB_Q_NO:
				answer = fm.answer;
				overlay_close();
				break;
			default:
				break;
			}
		}
	}
	k_mutex_unlock(&lock);
	if (answer != NULL) {
		answer(yes);
	}
}

/* ---- the menu's input ---- */

/* a click on the row in focus (menu_inject_event 0x460698, event 2). Returns the app's
 * callback to run, with its arguments, or NULL. */
static sys_menu_pick_cb menu_click(uint8_t *id, int *option)
{
	uint8_t row = fm.row[MIN(mv.sel, SYS_MENU_ROWS_MAX - 1)];
	struct sys_menu_item *it;

	if (mv.sel >= fm.rows) {
		return NULL;
	}
	if (fm.level == 1) {
		it = item_of(fm.item);
		if (row == ROW_BACK || it == NULL) {
			show_level(0, fm.parent);
			return NULL;
		}
		/* "item already checked, ignore single click"; one that waits for its answer
		 * is not asked for again */
		if ((!it->multi && row == it->checked) || it->pending != SYS_MENU_NONE) {
			return NULL;
		}
		*id = it->id;
		*option = row;
		return fm.cb;
	}
	switch (row) {
	case ROW_DISPLAY_OFF:
		/* "MENU: Display off selected": the menu closes, then the display */
		overlay_close();
		display_off();
		return NULL;
	case ROW_BRIGHTNESS:
		overlay_close();
		brightness_open();
		return NULL;
	case ROW_CLOSE:
		overlay_close();
		k_work_reschedule(&close_work, K_MSEC(500));
		return NULL;
	default:
		break;
	}
	it = item_of(row);
	if (it == NULL) {
		return NULL;
	}
	if (it->options != NULL && it->option_count != 0) {
		/* "enter submenu": the focus on the first option (0x463c30) */
		fm.parent = mv.sel;
		fm.item = row;
		show_level(1, 1);
		return NULL;
	}
	/* a leaf of the top level: the menu closes, the app acts */
	overlay_close();
	*id = it->id;
	*option = -1;
	return fm.cb;
}

static void menu_event(const struct hub_event *e)
{
	sys_menu_pick_cb cb = NULL;
	uint8_t id = 0;
	int option = -1;

	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_MENU) {
		switch (e->type) {
		case HUB_EVT_SCROLL_BOTTOM: /* the slide forward: MENU_EVENT_DOWN */
		case HUB_EVT_SCROLL_TOP:
			mv.sel = (mv.sel + mv.n + (e->type == HUB_EVT_SCROLL_TOP ? -1 : 1)) % mv.n;
			view_draw();
			break;
		case HUB_EVT_CLICK:
			cb = menu_click(&id, &option);
			break;
		case HUB_EVT_DOUBLE_CLICK:
			/* in an entry's options: back to the top level; else the menu closes
			 * (0x462b68, event 0x48) */
			if (fm.level == 1) {
				show_level(0, fm.parent);
			} else {
				overlay_close();
			}
			break;
		case HUB_EVT_SYSTEM_EXIT:
			/* the page under it closed, another app's took its place, or its own app
			 * rebuilt it: in that last case the menu comes back over it */
			fm.up = UP_NONE;
			mv.owner = HUB_OWNER_NONE;
			if (e->reason == HUB_EXIT_REPLACED && fm.owner != HUB_OWNER_NONE &&
			    hub_owner() == fm.owner && !hub_overlay_up()) {
				menu_reopen();
			} else {
				menu_gone();
			}
			break;
		default:
			break;
		}
	}
	k_mutex_unlock(&lock);
	if (cb != NULL) {
		cb(id, option);
	}
}

bool sys_menu_gesture(void)
{
	bool taken = true;

	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_OFF) {
		/* "menu is off, wake up screen": and then the gesture does what it does on a
		 * page that shows (0x44480a, event 0x11) */
		overlay_close();
	}
	if (fm.up != UP_NONE) {
		/* the menu in front closes; the brightness and the legal page give way to it
		 * on a G2: here they close too */
		overlay_close();
	} else if (hub_overlay_up()) {
		taken = false; /* the launcher's */
	} else if (fm.owner != HUB_OWNER_NONE && fm.owner == hub_owner()) {
		menu_open();
	} else {
		taken = false;
	}
	k_mutex_unlock(&lock);
	return taken;
}

/* ---- the apps' side ---- */

void sys_menu_set_app_items(uint8_t owner, struct sys_menu_item *items, uint8_t n, uint8_t flags,
			    sys_menu_pick_cb cb)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_MENU && fm.owner == owner) {
		/* its own menu is up: it stays as it is, these come with the next opening */
		fm.next.items = items;
		fm.next.n = n;
		fm.next.flags = flags;
		fm.next.cb = cb;
		fm.next.set = true;
		k_mutex_unlock(&lock);
		return;
	}
	if (fm.up == UP_MENU) {
		/* another app's entries: its rows are not this app's */
		overlay_close();
	}
	items_set(owner, items, n, flags, cb);
	k_mutex_unlock(&lock);
}

void sys_menu_clear_app_items(uint8_t owner)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.owner == owner) {
		if (fm.up == UP_MENU) {
			overlay_close();
		}
		fm.owner = HUB_OWNER_NONE;
		fm.n = 0;
		fm.cb = NULL;
		fm.next.set = false;
	}
	k_mutex_unlock(&lock);
}

void sys_menu_update(uint8_t owner)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (fm.up == UP_MENU && fm.owner == owner && hub_owner() == owner) {
		fill_rows();
		view_draw();
	}
	k_mutex_unlock(&lock);
}
