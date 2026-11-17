/*
 * Phone protocol: onboarding (0x10, OnboardingDataPackage of the app), the on-glasses part of
 * a new user's first steps (the G2's pb_service_onboarding.c).
 *
 * {1 commandId, 2 magic, 3 OnboardingConfig {1 processId, 2 errorCode, 3 touchProcess} |
 * 4 OnboardingHeartbeat {1 errorCode} | 5 OnboardingEvent {1 event, 2 eventParam,
 * 3 errorCode}}; each command is answered with its id, the magic and its message, errorCode
 * SUCCESS left out. The onboarding runs from START_UP to FINISH; while it runs the glasses
 * push the wear state on their own, and the onboarding app is on the display (a G2's app 0x10,
 * started by a CONFIG other than FINISH and stopped by FINISH: the onboarding data handler
 * 0x46dfd8, 2.3.2.14); app sync reports it (16) as any app on the display. The page shows the
 * step the CONFIG names and runs the touch tutorial (ui/screens/ui_onboarding.c); at the
 * tutorial's end the glasses push a CONFIG of their own (0x4b9914).
 */
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_onboarding.h"
#include "system/monitor.h"
#include "ui/screens/ui_onboarding.h"

/* eOnboardingCommandId */
enum onboarding_cmd {
	OB_CONFIG = 1,
	OB_HEARTBEAT = 2,
	OB_EVENT = 3,
};

/* eOnboardingProcessId */
#define OB_FINISH 4

/* eOnboardingEvent */
#define OB_GLS_WEAR_STATUS 1

/* the monitor's last wear / case event: 6 = worn, out of the case; 0xff = none yet */
#define WEAR_EVENT_WORN 6
#define WEAR_EVENT_NONE 0xff

static struct {
	bool running; /* START_UP .. FINISH */
	uint8_t worn; /* the wear state last seen: 0, 1, or WEAR_EVENT_NONE before the first */
	bool tell; /* wear detection was switched on: the state is to be told */
	atomic_t push; /* a processId the glasses went on to, to be pushed; 0: none */
} ob;

bool onboarding_running(void)
{
	return ob.running;
}

/* {5 {1 GLS_WEAR_STATUS, 2 worn}}: eventParam 1 when worn, left out when not */
static void put_wear(struct pb_writer *w, uint32_t magic, bool worn)
{
	size_t mark;

	reply_begin(w, OB_EVENT, magic);
	mark = pb_sub_begin(w, 5);
	pb_put_varint(w, 1, OB_GLS_WEAR_STATUS);
	if (worn) {
		pb_put_varint(w, 2, 1);
	}
	pb_sub_end(w, mark);
}

static void handle_onboarding(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub, *touch;
	uint32_t sub_len, touch_len;
	uint32_t val;
	size_t mark, inner;

	if (!g2_header_fits(cmd, magic)) {
		return;
	}
	sub = pb_get_bytes(msg->payload, msg->len, cmd + 2, &sub_len);
	switch (cmd) {
	case OB_CONFIG:
		/* a step of the onboarding, or its end; the answer is the config as it came,
		 * its error code cleared: the process id and, if it has one, the touch process
		 * (APP_PbTxEncodeOnboardingConfig 0x4bbeac) */
		val = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		touch = pb_get_bytes(sub, sub_len, 3, &touch_len);
		ob.running = val != OB_FINISH;
		if (is_master() == 1) {
			/* the step on the page: its touchProcess's subProcessId says the route
			 * of the touch tutorial */
			onboarding_page_config(
				(uint8_t)MIN(val, UINT8_MAX),
				touch != NULL ? (uint8_t)pb_get_varint(touch, touch_len, 1, 0) : 0);
		}
		ob.worn = get_wear_state_event();
		if (ob.worn != WEAR_EVENT_NONE) {
			ob.worn = ob.worn == WEAR_EVENT_WORN;
		}
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 3);
		pb_put_varint(&w, 1, val);
		if (touch != NULL) {
			inner = pb_sub_begin(&w, 3);
			val = (uint32_t)pb_get_varint(touch, touch_len, 1, 0);
			if (val != 0) {
				pb_put_varint(&w, 1, val);
			}
			pb_sub_end(&w, inner);
		}
		pb_sub_end(&w, mark);
		break;
	case OB_HEARTBEAT:
		/* errorCode SUCCESS while the onboarding runs, NOT_SUPPORT otherwise */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		if (!ob.running) {
			pb_put_varint(&w, 1, RESULT_NOT_SUPPORT);
		}
		pb_sub_end(&w, mark);
		break;
	case OB_EVENT:
		/* GLS_WEAR_STATUS is answered with the wear state, other events are echoed */
		val = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (val == OB_GLS_WEAR_STATUS) {
			put_wear(&w, magic, get_wear_state_event() == WEAR_EVENT_WORN);
			break;
		}
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 5, sub, sub_len);
		break;
	default:
		return;
	}
	reply_send(msg, &w);
}

static void push_wear(bool worn)
{
	struct pb_writer w;

	put_wear(&w, link_next_seq(), worn);
	if (!w.err) {
		link_notify(SID_ONBOARDING, w.buf, w.len);
	}
}

/*
 * The monitor's wear and case events: a change of the wear state is pushed while the
 * onboarding runs and wear detection is on. With the switch off a G2 senses the wear state
 * all the same and tells the app nothing (WearDetect_HandleStatusChange 0x4ade02 calls
 * onboarding_notify_wear_status_to_app 0x487a36 only with the switch on).
 */
static void onboarding_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	uint8_t worn = pkt[1] == WEAR_EVENT_WORN;

	if (worn == ob.worn) {
		return;
	}
	ob.worn = worn;
	if (ob.running && get_dashboard_state()->check_mode) {
		push_wear(worn);
	}
}

/* Wear detection was switched on: a G2 applies the wear state it holds anew
 * (WearDetect_SetEnable 0x4add6a), which tells the app of a running onboarding. */
void onboarding_wear_detection_on(void)
{
	/* told on the next tick: the caller's reply is being written (one send buffer) */
	ob.tell = true;
}

void onboarding_progress(uint8_t process)
{
	if (process == OB_FINISH) {
		/* the onboarding is done (0x4bb5e2 marks it so); the page stops */
		ob.running = false;
	}
	atomic_set(&ob.push, process);
	link_kick();
}

/* {1 CONFIG, 2 own counter, 3 {1 processId}} (APP_PbNotifyEncodeOnboardingConfig 0x4b6c58,
 * errorCode SUCCESS left out as in the answers) */
static void push_progress(uint8_t process)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, OB_CONFIG, link_next_seq());
	mark = pb_sub_begin(&w, 3);
	pb_put_varint(&w, 1, process);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_ONBOARDING, w.buf, w.len);
	}
}

static void onboarding_tick(struct ble_context *ctx)
{
	uint8_t evt = get_wear_state_event();
	uint8_t process = (uint8_t)atomic_set(&ob.push, 0);

	if (process != 0 && is_master() == 1) {
		push_progress(process);
	}
	if (!ob.tell) {
		return;
	}
	ob.tell = false;
	if (!ob.running || evt == WEAR_EVENT_NONE || is_master() != 1 ||
	    !get_dashboard_state()->check_mode) {
		return;
	}
	ob.worn = evt == WEAR_EVENT_WORN;
	push_wear(ob.worn);
}

G2_SERVICE_DEFINE(onboarding, .sid = SID_ONBOARDING, .handle = handle_onboarding,
		  .event = onboarding_event, .tick = onboarding_tick);
