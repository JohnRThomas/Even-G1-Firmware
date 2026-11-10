/* 0x1F tutorial control. */
#include <string.h>
#include <zephyr/ztest.h>

#include "harness.h"
#include "fakes_display.h"
#include "ble/ble_proto.h"
#include "features.h"

#define MAX_CALLS 8

static struct {
	int count;
	uint8_t action[MAX_CALLS];
	uint8_t arg[MAX_CALLS];
	uint16_t len[MAX_CALLS];
	uint8_t cmd[MAX_CALLS];
	struct GlassesState *gs[MAX_CALLS];
} calls;

static int reply_len; /* -1: build the 4-byte reply */

/* copies fields: FFF keeps only pointers into the shared rx buffer */
static int onboarding_record(struct GlassesState *gs, const struct ble_req_hdr *hdr,
			     const uint8_t *req, uint8_t *rsp)
{
	if (calls.count < MAX_CALLS) {
		calls.gs[calls.count] = gs;
		calls.cmd[calls.count] = hdr->cmd;
		calls.len[calls.count] = hdr->len;
		calls.action[calls.count] = req[1];
		calls.arg[calls.count] = req[2];
		calls.count++;
	}
	rsp[0] = req[0];
	rsp[1] = req[1];
	rsp[2] = 0xc9;
	rsp[3] = req[2];
	return reply_len < 0 ? 4 : reply_len;
}

static void setup(int len)
{
	memset(&calls, 0, sizeof(calls));
	reply_len = len;
	onboarding_ble_process_fake.custom_fake = onboarding_record;
}

ZTEST(features, test_0x1f_requests_reach_onboarding_in_arrival_order)
{
	static const uint8_t action[] = {0x12, 0x12, 0x01, 0x12};
	static const uint8_t arg[] = {0x00, 0x02, 0x01, 0x03};

	setup(-1);
	g1_send_hex("1f 12 00");
	g1_send_hex("1f 12 02");
	g1_send_vector("0x1f_onboarding_start");
	g1_send_hex("1f 12 03");

	zassert_equal(calls.count, 4);
	for (int i = 0; i < 4; i++) {
		zassert_equal(calls.action[i], action[i], "call %d: action 0x%02x", i,
			      calls.action[i]);
		zassert_equal(calls.arg[i], arg[i], "call %d: argument 0x%02x", i, calls.arg[i]);
	}
}

ZTEST(features, test_0x1f_replies_follow_the_request_order)
{
	setup(-1);
	g1_send_hex("1f 12 00");
	g1_send_hex("1f 12 02");
	g1_send_vector("0x1f_onboarding_start");
	g1_send_hex("1f 12 03");

	expect_frame("1f 12 c9 00");
	expect_frame("1f 12 c9 02");
	expect_frame("1f 01 c9 01");
	expect_frame("1f 12 c9 03");
	expect_no_frame();
}

ZTEST(features, test_0x1f_onboarding_gets_the_state_and_the_request_header)
{
	setup(-1);
	g1_send_vector("0x1f_onboarding_start");

	zassert_equal(onboarding_ble_process_fake.call_count, 1);
	zassert_equal_ptr(calls.gs[0], g1_state());
	zassert_equal(calls.cmd[0], 0x1f);
	zassert_equal(calls.len[0], 3);
}

ZTEST(features, test_0x1f_reply_has_the_length_onboarding_returns)
{
	setup(3);
	g1_send_hex("1f 05");

	expect_frame("1f 05 c9");
	expect_no_frame();
}

ZTEST(features, test_0x1f_no_reply_when_onboarding_returns_0)
{
	setup(0);
	g1_send_hex("1f 12 04 00");

	zassert_equal(calls.count, 1);
	expect_no_frame();
}
