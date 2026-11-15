/*
 * Phone protocol: the charging case (0x81, GlassesCaseDataPackage of the app's glasses_case).
 *
 * The app asks with {1 CASE_INFO, 2 magic, 3 {}} and the right lens answers with what it
 * knows of the case, GlassesCaseInfo {1 soc, 2 chargeStatus, 3 lidStatus, 4 inCaseStatus,
 * 5 errorCode}, fields at 0 left out. The same message is pushed, with the lens's own counter
 * as magic, whenever one of the values changes (the G2's case-sync / case-notify): the case
 * events of the monitor (in the case with the lid open or closed, the case's charging and
 * battery, out of the case again) come here through apps_event(). The case speaks to each
 * lens over NFC; the right lens reports its own view, also for an event of the left one.
 */
#include "comm/g2/service.h"
#include "services/power/charger_box.h"
#include "services/production_test/production_test.h"

#define CASE_INFO 1

/* GlassesCaseInfo fields 1..4 packed: soc in the low byte, then one bit each */
#define CASE_CHARGING BIT(8)
#define CASE_LID_SHUT BIT(9) /* lidStatus: 1 closed, 0 open (G2 DEV_BoxDetectMsgProcess 0x4c03ac) */
#define CASE_IN       BIT(10)

/* the state last pushed */
static uint32_t pushed;

/*
 * The case's battery and charging flag come with its last NFC message (bit 7 of the level
 * byte, case_nfc_protocol.md) and the battery is kept once the glasses are out; charging, lid
 * and place are only known while the glasses are in the case.
 */
static uint32_t case_state(void)
{
	uint32_t st = get_pt_level();

	if (is_in_box()) {
		st |= CASE_IN;
		st |= get_pt_level_flag() ? CASE_CHARGING : 0;
		st |= is_box_lid_closed() ? CASE_LID_SHUT : 0;
	}
	return st;
}

/* {1 CASE_INFO, 2 magic, 3 GlassesCaseInfo}; errorCode SUCCESS left out */
static void put_case_info(struct pb_writer *w, uint32_t magic, uint32_t st)
{
	const uint32_t val[] = {st & 0xff, !!(st & CASE_CHARGING), !!(st & CASE_LID_SHUT),
				!!(st & CASE_IN)};
	size_t mark;

	reply_begin(w, CASE_INFO, magic);
	mark = pb_sub_begin(w, 3);
	for (size_t i = 0; i < ARRAY_SIZE(val); i++) {
		if (val[i] != 0) {
			pb_put_varint(w, i + 1, val[i]);
		}
	}
	pb_sub_end(w, mark);
}

static void handle_case(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;

	if (cmd != CASE_INFO) {
		return;
	}
	put_case_info(&w, magic, case_state());
	reply_send(msg, &w);
}

static void case_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	struct pb_writer w;
	uint32_t st;

	switch (pkt[1]) {
	case 0x06: /* worn, out of the case */
	case 0x07: /* not worn, out of the case */
		/* only news once the glasses have left the case */
		if (!(pushed & CASE_IN)) {
			return;
		}
		break;
	case 0x08: /* in the case, lid open */
	case 0x0b: /* in the case, lid closed */
	case 0x0e: /* the case's charging */
	case 0x0f: /* the case's battery */
		break;
	default:
		return;
	}
	st = case_state();
	if (st == pushed) {
		return;
	}
	pushed = st;
	put_case_info(&w, link_next_seq(), st);
	if (!w.err) {
		link_notify(SID_CASE, w.buf, w.len);
	}
}

G2_SERVICE_DEFINE(glasses_case, .sid = SID_CASE, .handle = handle_case, .event = case_event);
