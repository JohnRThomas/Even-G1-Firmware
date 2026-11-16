/*
 * Touch input, as a G2 takes it (firmware 2.3.0.24; tests/reg/ref_g2/TOUCH.md).
 *
 * Each lens turns its touch bar's press and release into the G2's input events (touch thread:
 * the part of a G2's touch controller and of process_gesture_data 0x51c074) and reports them,
 * each with the time it happened, to the master: the right lens's own go into the master's
 * queue, the left lens's come over the lens bus. Only the master decides (input thread,
 * INPM_EventRecvHandler 0x4df68e), in this order: the both-bars hold that switches silent
 * mode, the arbitration between the bars, nothing while both bars are down, what blocks
 * input, and then what the event does on the screen that is up (screen_gesture(),
 * ui/screen_task.c).
 *
 * The G1's bars sense taps and holds, no movement. For the two page events a G2 makes of its
 * slides the G1 has stand-ins (ui/input.h): the left bar's tap is the slide forward (0x44) on
 * a page that has something to slide through, and three taps on either bar, a count a G2
 * does nothing with, are the slide back (0x45). Because of the triple tap a double click is
 * known only when its run of taps is over, TAP_GAP_MS after the second release.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include "ui/input.h"
#include "system/logging.h"
#include "system/monitor.h"
#include "main.h"
#include "comm/esb/lens_bus.h"
#include "comm/g2/svc_onboarding.h"
#include "drivers/gpio/board_gpio.h"
#include "drivers/touch/aw9320x.h"
#include "services/power/charger_box.h"
#include "services/production_test/production_test.h"
#include "services/production_test/pt_touch.h"
#include "ui/screen_task.h"

/* a tap sequence ends this long after its last release; a touch that begins sooner after a
 * tap belongs to it (the G2 touch controller's window, about 300 ms) */
#define TAP_GAP_MS     300
/* the G2's long-press threshold, written to its touch controller at every start (0x52ee58) */
#define LONG_PRESS_MS  800
#define DECA_TAPS      10
/* a first touch that the sensor's signal does not bear out in this time is not one */
#define TOUCH_PROVE_MS 450
#define TOUCH_POLL_MS  50
#define IDLE_POLL_MS   250
/* a release that never came (its interrupt lost) is made up after this long: past the 60 s
 * a dictation may last (Terminal's VOICE_STOP_TIMEOUT) */
#define HOLD_MAX_MS    65000
/* |signal| of a bar that is touched */
#define TOUCH_DIFF_MIN 20000

/* the both-bars hold (INPM_BothLongPressEventProcess 0x4df3a6, ..Check 0x4df2f8): the presses
 * at most 2000 ms apart, both still down 1000 ms after the later one */
#define BOTH_APART_MS  2000
#define BOTH_HOLD_MS   1000
/* the master waits this much longer before it takes the hold as kept: a release of the left
 * bar made before the 1000 ms were over may still be on the radio (a timeslot is 50 ms) */
#define BOTH_GRACE_MS  150
/* a bar keeps the input for this long after its last event (0x4df68e: < 1001 ms) */
#define ARBITRATION_MS 1001
/* a report of the left lens later than this is taken as made when it arrived */
#define PEER_DELAY_MAX 500

#define BAR_NONE 0xff

/* one report of a bar; `ms` is the master's uptime when it happened */
struct input_msg {
	uint8_t bar;   /* enum input_bar */
	uint8_t event; /* enum input_event */
	uint32_t ms;
};

/* the left lens's report on the lens bus: event, then its uptime (ms, little endian) */
#define PEER_REPORT_LEN 5

/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(input_q, sizeof(struct input_msg), 16, 4);

static K_THREAD_STACK_DEFINE(touch_stack, 0x400);
/* the menu and the system pages open from here: a hub page's records take most of 1 KB */
static K_THREAD_STACK_DEFINE(input_stack, 0xc00);
static struct k_thread touch_thread_data;
static struct k_thread input_thread_data;
static int sw0_low_count;

/* ---- each lens: the bar's touches as input events ---- */

static struct {
	uint32_t press_ms;   /* the touch that is down */
	uint32_t release_ms; /* the end of the sequence's last tap */
	uint8_t taps;        /* taps of the sequence so far */
	bool down;
	bool held;           /* the touch that is down was reported as a long press */
} bar;

static void input_post(uint8_t which, uint8_t event, uint32_t ms)
{
	struct input_msg m = {.bar = which, .event = event, .ms = ms};

	if (k_msgq_put(&input_q, &m, K_NO_WAIT) != 0) {
		G1_LOG_WRN("input: event %d of bar %d lost\n", event, which);
	}
}

/* INPM_EventSend (0x4df264): to the master, whose own bar is the right one */
static void bar_report(uint8_t event, uint32_t ms)
{
	uint8_t rec[PEER_REPORT_LEN];

	if (is_master() == 1) {
		input_post(INPUT_BAR_RIGHT, event, ms);
		return;
	}
	rec[0] = event;
	sys_put_le32(ms, &rec[1]);
	lens_bus_send(LENS_BUS_INPUT, NULL, 0, rec, sizeof(rec));
}

/* the bar was let go; `tap`: a touch that counts for the sequence */
static void bar_released(uint32_t now, bool tap)
{
	bar_report(INPUT_RELEASE, now);
	bar.down = false;
	if (bar.held || !tap) {
		bar.taps = 0;
	} else {
		bar.release_ms = now;
		if (bar.taps < UINT8_MAX) {
			bar.taps++;
		}
	}
	bar.held = false;
}

/*
 * What a run of taps is once no further tap followed it. A G2's controller reports the double
 * click at the second release and of the taps up to the ninth nothing more (0x51c074): here
 * the run of three is the G1's triple click, the stand-in for the slide back a G1 bar cannot
 * sense, so the double click has to wait for the run's end too.
 */
static uint8_t taps_event(uint8_t taps)
{
	if (taps == 1) {
		return INPUT_SINGLE_CLICK;
	}
	if (taps == 3) {
		return INPUT_TRIPLE_CLICK;
	}
	return taps >= DECA_TAPS ? INPUT_DECA_CLICK : INPUT_DOUBLE_CLICK;
}

static void touch_thread(void *p1, void *p2, void *p3)
{
	struct GlassesState *state = p1;
	aw9320x_WEARING touch;
	uint32_t now;
	int32_t wait;

	for (;;) {
		wait = IDLE_POLL_MS;
		now = k_uptime_get_32();
		if (bar.down && !bar.held) {
			wait = CLAMP((int32_t)(bar.press_ms + LONG_PRESS_MS - now), 0,
				     TOUCH_POLL_MS);
		} else if (!bar.down && bar.taps) {
			wait = MAX((int32_t)(bar.release_ms + TAP_GAP_MS - now), 0);
		}
		k_sem_take(&state->touch_sem, K_MSEC(wait));
		if (state->work_mode == 1 || get_dashboard_state()->work_mode == 8) {
			k_msleep(5000);
			continue;
		}
		if (touch_irq_pending) {
			aw9320x_get_irq_stat();
			touch_irq_pending = 0;
		}
		if (!(state->module_mask & BIT(0))) {
			continue;
		}
		now = k_uptime_get_32();
		touch = aw9320x_wearing;
		aw9320x_wearing = UNKNOWN;

		/* the sequence is over */
		if (!bar.down && bar.taps && now - bar.release_ms >= TAP_GAP_MS) {
			bar_report(taps_event(bar.taps), now);
			bar.taps = 0;
		}
		if (touch == IN_EAR) {
			if (bar.down) {
				/* the release in between was not seen */
				bar_released(now, true);
			}
			bar_report(INPUT_PRESS, now);
			bar.down = true;
			bar.press_ms = now;
		} else if (touch == OUT_EAR && bar.down) {
			bar_released(now, true);
		}
		if (!bar.down) {
			continue;
		}
		if (bar.held) {
			if (now - bar.press_ms > HOLD_MAX_MS) {
				bar_released(now, false);
			}
		} else if (now - bar.press_ms >= LONG_PRESS_MS) {
			/* the hold report of a G2's controller carries the tap count: 2, a tap
			 * and this hold, is the click then long press (0x51c074); after more
			 * taps their double click, which a G2 has reported by now, comes first */
			if (bar.taps >= 2) {
				bar_report(INPUT_DOUBLE_CLICK, now);
			}
			bar_report(bar.taps == 1 ? INPUT_CLICK_THEN_LONG_PRESS : INPUT_LONG_PRESS,
				   now);
			bar.held = true;
			bar.taps = 0;
		} else if (bar.taps == 0 && now - bar.press_ms < TOUCH_PROVE_MS) {
			aw9320x_diff_get(&state->aw_diff);
			if (state->aw_diff > -TOUCH_DIFF_MIN && state->aw_diff < TOUCH_DIFF_MIN) {
				bar_released(now, false);
			}
		}
	}
}

/* ---- master: the input manager ---- */

static struct {
	uint32_t press_ms[2]; /* each bar's PRESS, 0 = up (g_left_/g_right_press_tick) */
	uint32_t check_ms;    /* both down: when the hold has lasted BOTH_HOLD_MS; 0 = none */
	uint32_t cur_ms;      /* the last event that passed the arbitration */
	uint8_t cur_bar;      /* the bar that has the input */
} inpm = {.cur_bar = BAR_NONE};

/*
 * Master, lens bus thread: a report of the left lens. It carries the left lens's uptime; the
 * smallest difference to the master's seen so far is taken as the offset of the two clocks
 * (a report cannot arrive before it was made), let grow by 1/8192 for what the crystals may
 * drift apart. A report the radio held up so keeps the time it was made at, and the windows
 * of the both-bars hold are measured between the touches, not between their arrivals.
 */
static void peer_report(const uint8_t *data, size_t len)
{
	static int32_t off;
	static uint32_t off_ms;
	static bool off_valid;
	uint32_t now = k_uptime_get_32();
	int32_t d, est;

	if (len != PEER_REPORT_LEN || is_master() != 1) {
		return;
	}
	d = (int32_t)(now - sys_get_le32(&data[1]));
	est = off + (int32_t)((now - off_ms) >> 13);
	if (!off_valid || d < est || d - est > PEER_DELAY_MAX) {
		off = d;
		off_ms = now;
		off_valid = true;
		est = d;
	}
	input_post(INPUT_BAR_LEFT, data[0], now - (uint32_t)(d - est));
}

bool input_allowed(void)
{
	const struct GlassesState *gs = get_dashboard_state();

	/* "OTA is going"; "wear detect input not enabled" (the switch on and the glasses not
	 * worn); "glasses in box" (a G2 asks for both lenses in the case: here the master's
	 * own state, the slave's is not known to it); "silent mode" */
	return gs->work_mode != 1 && gs->work_mode != 8 &&
	       (!gs->check_mode || get_wearing_state()) && !is_in_box() &&
	       gs->display_mode != DISPLAY_MODE_SILENT;
}

enum page_gesture input_page_gesture(uint8_t event, uint8_t which, bool slides)
{
	switch (event) {
	case INPUT_SINGLE_CLICK:
		return which == INPUT_BAR_LEFT && slides ? PAGE_NEXT : PAGE_CLICK;
	case INPUT_TRIPLE_CLICK:
		return PAGE_PREV;
	case INPUT_DOUBLE_CLICK:
		return PAGE_BACK;
	case INPUT_LONG_PRESS:
		return PAGE_LONG_PRESS;
	case INPUT_RELEASE:
		return PAGE_RELEASE;
	default:
		return PAGE_NONE;
	}
}

/* INPM_BothLongPressEventProcess (0x4df3a6): the bookkeeping of the both-bars hold */
static void both_bars_track(const struct input_msg *m)
{
	uint32_t *p = inpm.press_ms;

	if (onboarding_running()) {
		/* "onboarding is running, not process both long press event" */
		p[0] = 0;
		p[1] = 0;
		inpm.check_ms = 0;
		return;
	}
	if (m->event == INPUT_PRESS) {
		p[m->bar] = m->ms ? m->ms : 1;
		inpm.check_ms = 0;
		if (p[0] && p[1]) {
			int32_t apart = (int32_t)(p[0] - p[1]);
			uint32_t later = apart > 0 ? p[0] : p[1];

			if (apart <= BOTH_APART_MS && apart >= -BOTH_APART_MS) {
				inpm.check_ms = later + BOTH_HOLD_MS;
				inpm.check_ms += inpm.check_ms == 0;
			}
		}
	} else if (m->event == INPUT_RELEASE) {
		/* let go after the hold was complete (the report came within the grace time):
		 * the check's result stands; any earlier release ends the hold */
		if (inpm.check_ms && (int32_t)(m->ms - inpm.check_ms) >= 0) {
			silent_mode_toggle();
		}
		p[m->bar] = 0;
		inpm.check_ms = 0;
	}
}

/* INPM_EventRecvHandler (0x4df68e) */
static void input_event(const struct input_msg *m)
{
	if (m->bar > INPUT_BAR_RIGHT) {
		return;
	}
	G1_LOG_INF("input: bar %d event %d\n", m->bar, m->event);
	/* a bar is not down for longer than its lens lets it be: its release was lost on the
	 * way (the lens bus gives a message up when the link is down) */
	for (int i = 0; i < 2; i++) {
		if (inpm.press_ms[i] &&
		    (int32_t)(m->ms - inpm.press_ms[i]) > HOLD_MAX_MS + 1000) {
			inpm.press_ms[i] = 0;
		}
	}
	both_bars_track(m);
	/* the bar that delivered the last event keeps the input for a second, unless it was
	 * a release ("other device is using, not inject to UI layer") */
	if (inpm.cur_bar != BAR_NONE && inpm.cur_bar != m->bar &&
	    (int32_t)(m->ms - inpm.cur_ms) < ARBITRATION_MS) {
		return;
	}
	inpm.cur_ms = m->ms;
	inpm.cur_bar = m->event == INPUT_RELEASE ? BAR_NONE : m->bar;
	/* "both long press event, reject other event to inject to UI layer" */
	if (inpm.press_ms[0] && inpm.press_ms[1]) {
		return;
	}
	if (!input_allowed()) {
		return;
	}
	screen_gesture(m->event, m->bar);
}

static void input_thread(void *p1, void *p2, void *p3)
{
	struct input_msg m;
	k_timeout_t wait;
	int32_t left;

	for (;;) {
		wait = K_FOREVER;
		if (inpm.check_ms) {
			left = (int32_t)(inpm.check_ms + BOTH_GRACE_MS - k_uptime_get_32());
			wait = K_MSEC(MAX(left, 0));
		}
		if (k_msgq_get(&input_q, &m, wait) == 0) {
			input_event(&m);
		} else if (inpm.check_ms) {
			/* INPM_BothLongPressEventCheck (0x4df2f8): both still down */
			inpm.check_ms = 0;
			silent_mode_toggle();
		}
	}
}

void check_sw0_status(void)
{
	if (!get_sw0_irq_level()) {
		G1_LOG_WRN("interrupt line low!!!\n");
		if (++sw0_low_count > 3) {
			G1_LOG_WRN("interrupt line abnormal, now reset\n");
			aw93203_init();
		}
	} else {
		sw0_low_count = 0;
	}
}

void input_start(struct GlassesState *state)
{
	if (get_pt_test_mode() == 1) {
		k_thread_create(&touch_thread_data, touch_stack, K_THREAD_STACK_SIZEOF(touch_stack),
				product_test_touch_key_thread, state, NULL, NULL, -14, 0,
				K_NO_WAIT);
		return;
	}
	k_thread_create(&touch_thread_data, touch_stack, K_THREAD_STACK_SIZEOF(touch_stack),
			touch_thread, state, NULL, NULL, -14, 0, K_NO_WAIT);
	if (state->is_master == 1) {
		lens_bus_register(LENS_BUS_INPUT, peer_report);
		k_thread_create(&input_thread_data, input_stack, K_THREAD_STACK_SIZEOF(input_stack),
				input_thread, state, NULL, NULL, -13, 0, K_NO_WAIT);
	}
}
