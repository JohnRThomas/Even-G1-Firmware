/* Identity and link information reads. */
#include <string.h>
#include <zephyr/ztest.h>

#include "harness.h"
#include "session.h"
#include "fakes_storage.h"

#include "storage/storage.h"

ZTEST(proto_session, test_0x2d_reports_master_and_slave_mac)
{
	static const uint8_t m[6] = {0x11, 0x12, 0x13, 0x14, 0x15, 0x16};
	static const uint8_t sl[6] = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26};

	memcpy(g1_state()->master_mac, m, sizeof(m));
	memcpy(g1_state()->slave_mac, sl, sizeof(sl));

	g1_send_vector("0x2d_mac_get");

	expect_frame_padded("2d 67 11 12 13 14 15 16 21 22 23 24 25 26", 20);
	expect_no_frame();
}

/* factory settings record, loaded as at boot */
static void load_settings_with(const char *sn, const char *name)
{
	struct sys_settings rec;

	memset(&rec, 0, sizeof(rec));
	rec.valid = 1;
	strncpy(rec.sn, sn, sizeof(rec.sn) - 1);
	strncpy(rec.name, name, sizeof(rec.name) - 1);
	memcpy(&g1_fake_flash_image[SYS_SETTINGS_ADDR], &rec, sizeof(rec));
	zassert_equal(load_sys_setting(g1_state()), 0);
}

ZTEST(proto_session, test_0x34_reports_the_serial_number_from_the_settings)
{
	load_settings_with("S110LAAL290026", "G1R1EKT099");

	g1_send_vector("0x34_device_sn_get");

	expect_frame("34 34 53 31 31 30 4c 41 41 4c 32 39 30 30 32 36 00 00 00 00");
	expect_no_frame();
}

/* the lens serial number is the record's name field */
ZTEST(proto_session, test_0x33_reports_the_lens_serial_number_from_the_settings)
{
	load_settings_with("S110LAAL290026", "G1R1EKT099");

	g1_send_vector("0x33_glasses_sn_get");

	expect_frame_padded("33 33 47 31 52 31 45 4b 54 30 39 39", 20);
	expect_no_frame();
}

ZTEST(proto_session, test_0x35_reports_the_esb_channel)
{
	g1_state()->esb_channel = 0x57;

	g1_send_vector("0x35_esb_channel_get");

	expect_frame_padded("35 c9 57", 20);
	expect_no_frame();
}

ZTEST(proto_session, test_0x36_reports_the_unread_notification_count)
{
	g1_state()->unread_msg_num = 2;

	g1_send_vector("0x36_notification_count_get");

	expect_frame_padded("36 c9 02", 20);
	expect_no_frame();
}

/*
 * Usage statistics are not collected; the reply keeps the 286-byte record the app reads
 * (3E C9, then version 7 at 0x14 and valid at 0x16 of the record), every counter zero.
 */
ZTEST(proto_session, test_0x3e_replies_an_empty_usage_record)
{
	uint8_t want[286] = {0x3e, 0xc9};
	uint8_t got[300];
	int n;

	want[2 + 0x14] = 7;
	want[2 + 0x16] = 1;

	g1_send_vector("0x3e_burial_point");

	n = g1_frame_pop(got, sizeof(got));
	zassert_equal(n, sizeof(want), "reply of %d bytes", n);
	zassert_mem_equal(got, want, sizeof(want));
	expect_no_frame();
}
