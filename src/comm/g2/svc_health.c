/*
 * Phone protocol: health (0x0E), the day's numbers the app has from the phone and
 * the ring. HealthDataPackage {1 commandId, 2 magicRandom, oneof 3 singleData,
 * 4 multData, 5 singleHighlight, 6 multHighlight}: command n carries field n + 2.
 *
 * As the G2 does (APP_PbRxHealthFrameDataProcess 0x578218, health_data_manager.c):
 *   1 SINGLE_DATA      HealthSingleData {1 dataType, 2 goal, 3 value, 4 avgValue, 5 duration,
 *                      6 errorCode, 7 trend}: a metric of type 2..9 is kept and answered with
 *                      its fields 1-5 and 7; another type is neither kept nor answered
 *   2 MULT_DATA        HealthMultData {1 dataType, 2 the metrics (up to 8)}: those of a type
 *                      2..9 are kept; always answered, with the dataType only
 *   3 SINGLE_HIGHLIGHT HealthSingleHighlight {1 dataType, 2 text, 3 errorCode}: answered
 *                      with the dataType; a type 0 or 1 is not answered
 *   4 MULT_HIGHLIGHT   HealthMultHighlight {1 the highlights, 2 errorCode, 3 status}:
 *                      answered with the dataType and errorCode of up to three highlights
 *                      and the status
 * its own errorCode SUCCESS and, like every 0 field, left out. Any other command is not
 * answered. The metrics are what the dashboard's health widget shows
 * (ui/screens/dashboard_g2.c, dashboard_pages.c); a kept metric redraws a dashboard that is up
 * (0x517e7e). The highlights are the insight lines of the widget's second page: a single one
 * replaces the list (health_data_save_single_highlight 0x518d74, status HL_HAS_ITEMS), a
 * HealthMultHighlight replaces it with its first three of a type from 2 on and takes the
 * message's status, HL_HAS_ITEMS once one was kept (health_data_save_mult_highlight
 * 0x518fc0).
 * The left lens gets the same messages and keeps the same numbers.
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "system/glasses_state.h"
#include "ui/display_thread.h"
#include "ui/screen_ids.h"

/* eHealthCommandId */
enum health_cmd {
	HEALTH_SINGLE_DATA = 1,
	HEALTH_MULT_DATA = 2,
	HEALTH_SINGLE_HIGHLIGHT = 3,
	HEALTH_MULT_HIGHLIGHT = 4,
};

/* HealthMultData holds eight metrics, HealthMultHighlight three highlights (the G2's
 * message definitions): a snapshot with more metrics does not decode there, of more
 * highlights the first three are taken */
#define MULT_DATA_MAX      8
#define MULT_HIGHLIGHT_MAX 3

/* the fields of the request's sub-message copied into the answer (bit n: field n) */
static const uint8_t echo_fields[] = {
	[HEALTH_SINGLE_DATA] = BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(7),
	[HEALTH_MULT_DATA] = BIT(1),
	[HEALTH_SINGLE_HIGHLIGHT] = BIT(1),
	/* the highlights (each copied with HIGHLIGHT_FIELDS) and the status */
	[HEALTH_MULT_HIGHLIGHT] = BIT(1) | BIT(3),
};

/* HealthSingleHighlight {1 dataType, 3 errorCode}; not its text */
#define HIGHLIGHT_FIELDS (BIT(1) | BIT(3))

static struct health_metric metrics[HEALTH_PRODUCTIVITY - HEALTH_STEPS + 1];

static struct {
	uint8_t n;
	uint8_t status; /* eHealthHighlightStatus */
	struct {
		uint8_t type;
		char text[HEALTH_INSIGHT_TEXT];
	} item[MULT_HIGHLIGHT_MAX];
} insights;

const struct health_metric *health_metric(enum health_type type)
{
	return &metrics[type - HEALTH_STEPS];
}

uint8_t health_insights(uint8_t *status)
{
	*status = insights.status;
	return insights.n;
}

const char *health_insight(uint8_t i, uint8_t *type)
{
	*type = insights.item[i].type;
	return insights.item[i].text;
}

/* One HealthSingleHighlight {1 dataType, 2 text} into the list; not of a type 0 or 1. */
static bool store_insight(const uint8_t *m, uint32_t len)
{
	uint32_t type = (uint32_t)pb_get_varint(m, len, 1, 0);

	if (type <= 1 || insights.n >= MULT_HIGHLIGHT_MAX) {
		return false;
	}
	insights.item[insights.n].type = (uint8_t)type;
	pb_get_string(m, len, 2, insights.item[insights.n].text, HEALTH_INSIGHT_TEXT);
	insights.n++;
	insights.status = HEALTH_HL_HAS_ITEMS;
	return true;
}

static void store_insights(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t seen = 0;

	insights.n = 0;
	insights.status = (uint8_t)pb_get_varint(m, len, 3, 0);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num == 1 && f.wire == PB_WIRE_BYTES && seen++ < MULT_HIGHLIGHT_MAX) {
			store_insight(f.data, f.len);
		}
	}
}

/* One HealthSingleData into its slot; false for a type the glasses keep no metric of. */
static bool store_metric(const uint8_t *m, uint32_t len)
{
	uint32_t type = (uint32_t)pb_get_varint(m, len, 1, 0);
	struct health_metric *h;
	struct pb_reader r;
	struct pb_field f;
	uint32_t bits;

	if (type < HEALTH_STEPS || type > HEALTH_PRODUCTIVITY) {
		return false;
	}
	h = &metrics[type - HEALTH_STEPS];
	memset(h, 0, sizeof(*h));
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		bits = (uint32_t)f.varint;
		if (f.num == 2 && f.wire == PB_WIRE_VARINT) {
			h->goal = bits;
		} else if (f.num == 3 && f.wire == PB_WIRE_FIXED32) {
			memcpy(&h->value, &bits, sizeof(bits));
		} else if (f.num == 4 && f.wire == PB_WIRE_FIXED32) {
			memcpy(&h->avg, &bits, sizeof(bits));
		} else if (f.num == 5 && f.wire == PB_WIRE_VARINT) {
			h->duration = bits;
		} else if (f.num == 7 && f.wire == PB_WIRE_VARINT) {
			h->trend = (uint8_t)bits;
		}
	}
	return true;
}

/* The metrics of a HealthMultData; false when there are more than the message holds. */
static bool store_snapshot(const uint8_t *m, uint32_t len, bool *stored)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t n = 0;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		n += f.num == 2 && f.wire == PB_WIRE_BYTES;
	}
	if (n > MULT_DATA_MAX) {
		return false;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num == 2 && f.wire == PB_WIRE_BYTES && store_metric(f.data, f.len)) {
			*stored = true;
		}
	}
	return true;
}

/*
 * Copies the fields of `in` named in `mask`, numbers that are 0 left out; a
 * sub-message among them is copied with the fields named in `sub_mask` (the first
 * MULT_HIGHLIGHT_MAX of them), and none below that.
 */
static void copy_fields(struct pb_writer *w, const uint8_t *in, uint32_t len, uint32_t mask,
			uint32_t sub_mask)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t subs = 0;
	size_t mark;

	if (in == NULL) {
		return;
	}
	pb_reader_init(&r, in, len);
	while (pb_next(&r, &f)) {
		if (f.num >= 32 || !(mask & BIT(f.num))) {
			continue;
		}
		if (f.wire == PB_WIRE_VARINT && f.varint != 0) {
			pb_put_varint(w, f.num, f.varint);
		} else if (f.wire == PB_WIRE_FIXED32 && f.varint != 0) {
			pb_put_fixed32(w, f.num, (uint32_t)f.varint);
		} else if (f.wire == PB_WIRE_BYTES && sub_mask != 0 &&
			   subs++ < MULT_HIGHLIGHT_MAX) {
			mark = pb_sub_begin(w, f.num);
			copy_fields(w, f.data, f.len, sub_mask, 0);
			pb_sub_end(w, mark);
		}
	}
}

static void handle_health(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			  uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	struct pb_writer w;
	bool stored = false;
	size_t mark;

	if (cmd == 0 || cmd >= ARRAY_SIZE(echo_fields)) {
		return;
	}
	sub = pb_get_bytes(msg->payload, msg->len, cmd + 2, &sub_len);
	switch (cmd) {
	case HEALTH_SINGLE_DATA:
		/* health_data_save_single (0x51881c): "Invalid data type", no answer */
		stored = store_metric(sub, sub_len);
		if (!stored) {
			return;
		}
		break;
	case HEALTH_MULT_DATA:
		if (!store_snapshot(sub, sub_len, &stored)) {
			return;
		}
		break;
	case HEALTH_SINGLE_HIGHLIGHT:
		/* health_data_save_single_highlight (0x518d74): types 0 and 1 are refused */
		if (pb_get_varint(sub, sub_len, 1, 0) <= 1) {
			return;
		}
		insights.n = 0;
		stored = store_insight(sub, sub_len);
		break;
	default:
		if (sub != NULL) {
			store_insights(sub, sub_len);
			stored = true;
		}
		break;
	}
	/* the health widget of a dashboard that is up shows the new numbers, on each lens */
	if (stored) {
		dashboard_data_changed();
	}
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, cmd + 2);
	copy_fields(&w, sub, sub_len, echo_fields[cmd],
		    cmd == HEALTH_MULT_HIGHLIGHT ? HIGHLIGHT_FIELDS : 0);
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

G2_SERVICE_DEFINE(health, .sid = SID_HEALTH, .handle = handle_health);
