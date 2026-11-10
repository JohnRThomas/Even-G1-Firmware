/*
 * Phone packet routing: PUT 0x01..0x27, GET 0x29..0x45, POST 0x47..0x56, report 0xF1..0xF6, else
 * "NN".
 */
#include <string.h>
#include <zephyr/ztest.h>

#include "harness.h"
#include "dispatch.h"
#include "fakes_audio.h"
#include "fakes_bt.h"
#include "fakes_misc.h"

ZTEST_SUITE(proto_dispatch, NULL, NULL, NULL, NULL, NULL);

static void send_byte(uint8_t id)
{
	g1_send(&id, 1);
}

ZTEST(proto_dispatch, test_put_range_starts_at_0x01)
{
	g1_send_vector("0x01_brightness");

	expect_frame_padded("01 c9", 20);
	expect_no_frame();
	zassert_equal(g1_fake_panel_set_brightness_fake.call_count, 1);
	zassert_equal(g1_fake_panel_set_brightness_fake.arg1_val, 0x2a);
}

ZTEST(proto_dispatch, test_put_range_ends_at_0x27)
{
	g1_send_vector("0x27_wear_detection_on");

	expect_frame_padded("27 c9", 20);
	expect_no_frame();
	zassert_equal(g1_state()->check_mode, 1);
}

/* 0x11 has no case in ble_process_put_req. */
ZTEST(proto_dispatch, test_unknown_ids_inside_the_put_range_get_the_put_error)
{
	static const uint8_t ids[] = {0x0c, 0x11, 0x12, 0x13, 0x19, 0x1a, 0x1b, 0x1d, 0x21};

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		send_byte(ids[i]);
		expect_error_reply(ids[i], "error put req.");
	}
	expect_no_frame();
}

ZTEST(proto_dispatch, test_get_range_starts_at_0x29)
{
	g1_state()->panel.panel_brightness_level = 0x13;
	g1_state()->opt3007_context.auto_brightness = 1;

	g1_send_vector("0x29_brightness_get");

	expect_frame_padded("29 65 13 01", 20);
	expect_no_frame();
}

ZTEST(proto_dispatch, test_get_range_ends_at_0x45)
{
	send_byte(0x45);

	expect_error_reply(0x45, "error get req.");
	expect_no_frame();
}

ZTEST(proto_dispatch, test_unknown_ids_inside_the_get_range_get_the_get_error)
{
	static const uint8_t ids[] = {0x2f, 0x30, 0x31, 0x40, 0x41, 0x42, 0x43, 0x44};

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		send_byte(ids[i]);
		expect_error_reply(ids[i], "error get req.");
	}
	expect_no_frame();
}

ZTEST(proto_dispatch, test_post_range_starts_at_0x47)
{
	g1_send_vector("0x47_unpair");

	expect_frame_padded("47 c9", 20);
	expect_no_frame();
	zassert_equal(bt_unpair_fake.call_count, 1);
}

ZTEST(proto_dispatch, test_post_range_ends_at_0x56)
{
	g1_send_vector("0x56_evenai_exit");

	expect_frame("56 07 00 02 08 00 00");
	expect_no_frame();
	zassert_equal(dmic_stream_stop_fake.call_count, 1);
}

ZTEST(proto_dispatch, test_unknown_id_inside_the_post_range_gets_the_post_error)
{
	send_byte(0x48);

	expect_error_reply(0x48, "error post req.");
	expect_no_frame();
}

/* F1 <seq> C9/CB is the phone's audio ack: no reply. */
ZTEST(proto_dispatch, test_report_range_starts_at_0xf1)
{
	g1_send_hex("f1 00 c9");
	g1_send_hex("f1 01 cb");

	expect_no_frame();
}

ZTEST(proto_dispatch, test_report_0xf5_is_sent_as_a_21_byte_event)
{
	g1_send_hex("f5 11");

	expect_frame_padded("f5 11", 21);
	expect_no_frame();
}

/* Byte 0 is covered by the EXPECT_FAIL test below. */
ZTEST(proto_dispatch, test_report_range_ends_at_0xf6)
{
	uint8_t want[20] = {0xf6, 0xca, 'e', 'r', 'r', 'o', 'r', ' ', 'p', 'o', 's', 't',
			    ' ', 'r', 'e', 'q', '.'};
	size_t len;
	const uint8_t *f;

	send_byte(0xf6);

	f = g1_frame_peek(0, &len);
	zassert_not_null(f, "no reply");
	zassert_equal(len, 20, "reply of %u bytes", (unsigned int)len);
	zassert_mem_equal(f + 1, want + 1, 19);
	g1_frames_clear();
}

/* DEFECT: ble_process_report_response() never sets resp[0], so these start with 00. */
ZTEST_EXPECT_FAIL(proto_dispatch, test_unknown_report_ids_echo_the_command_in_the_error_reply);
ZTEST(proto_dispatch, test_unknown_report_ids_echo_the_command_in_the_error_reply)
{
	static const uint8_t ids[] = {0xf2, 0xf3, 0xf6};

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		send_byte(ids[i]);
		expect_error_reply(ids[i], "error post req.");
	}
}

ZTEST(proto_dispatch, test_ids_outside_every_range_reply_nn)
{
	int id;

	for (id = 0x00; id <= 0xff; id++) {
		bool unhandled = id == 0x00 || id == 0x28 || id == 0x46 ||
				 (id >= 0x57 && id <= 0xf0) || id >= 0xf7;
		size_t len;
		const uint8_t *f;

		if (!unhandled) {
			continue;
		}
		send_byte(id);
		f = g1_frame_peek(0, &len);
		zassert_not_null(f, "id 0x%02x: no reply", id);
		zassert_true(len == 3 && f[0] == 'N' && f[1] == 'N' && f[2] == 0,
			     "id 0x%02x: reply of %u bytes %02x %02x ...", id, (unsigned int)len,
			     f[0], len > 1 ? f[1] : 0);
		zassert_equal(g1_frame_count(), 1, "id 0x%02x: %d frames", id, g1_frame_count());
		g1_frames_clear();
	}
}

/* Source 3 would mean a firmware read in master_process_put_req(). */
ZTEST(proto_dispatch, test_header_carries_cmd_source_1_and_the_packet_length)
{
	g1_send_vector("0x39_running_app"); /* 5 bytes */

	zassert_mem_equal(g1_ble()->tx_buf, ((uint8_t[]){0x39, 0x01, 0x05, 0x00}), 4);
	zassert_equal(g1_ble()->tx_len, 5);
}

ZTEST(proto_dispatch, test_header_length_is_the_length_of_a_long_packet)
{
	uint8_t pkt[255] = {0x3b};

	g1_send(pkt, sizeof(pkt));

	zassert_mem_equal(g1_ble()->tx_buf, ((uint8_t[]){0x3b, 0x01, 0xff, 0x00}), 4);
	zassert_equal(g1_ble()->tx_len, 255);
	expect_frame_padded("3b c9 00 00", 20);
}

ZTEST(proto_dispatch, test_put_and_post_requests_carry_header_and_payload)
{
	g1_send_hex("01 2a 00");
	zassert_mem_equal(g1_ble()->tx_buf, ((uint8_t[]){0x01, 0x01, 0x03, 0x00, 0x2a, 0x00}), 6);
	zassert_equal(g1_ble()->tx_len, 7);

	g1_send_vector("0x4f_auto_display");
	zassert_mem_equal(g1_ble()->tx_buf, ((uint8_t[]){0x4f, 0x01, 0x03, 0x00, 0x01, 0x06}), 6);
	zassert_equal(g1_ble()->tx_len, 7);
}

ZTEST(proto_dispatch, test_replies_are_20_byte_frames_padded_with_zeros)
{
	g1_state()->check_mode = 1;

	/* MACs unset (0xff) */
	g1_send_vector("0x2d_mac_get");
	expect_frame_padded("2d 67 ff ff ff ff ff ff ff ff ff ff ff ff", 20);

	g1_send_vector("0x3a_wear_detection_get");
	expect_frame_padded("3a c9 01", 20);

	g1_send_vector("0x0e_mic_off"); /* PUT */
	expect_frame_padded("0e c9 00", 20);

	g1_send_vector("0x4d_mtu_251"); /* POST */
	expect_frame_padded("4d c9", 20);
	expect_no_frame();
}

/*
 * DEFECT (skipped, crashes): length 0 dispatches the stale data[0] with hdr.len 0, and PUT
 * memcpy()s (size_t)-1 bytes.
 */
ZTEST(proto_dispatch, test_zero_length_packet_is_ignored)
{
	uint8_t none[1] = {0};

	ztest_test_skip();

	g1_send_vector("0x01_brightness");
	g1_frames_clear();
	g1_send(none, 0);
	expect_no_frame();
}

/* DEFECT (skipped): switch_to_dfu_cb is never set and is called unchecked. */
ZTEST(proto_dispatch, test_0x4a_dfu_bit_without_a_dfu_callback_is_safe)
{
	ztest_test_skip();

	g1_send_hex("4a 01");
	expect_frame_padded("4a c9", 20);
}
