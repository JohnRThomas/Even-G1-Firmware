/* No phone is dropped for silence: neither Android nor iOS (phone_silence.h). */
#include <zephyr/ztest.h>

#include "harness.h"
#include "fakes_bt.h"
#include "ble/phone_silence.h"

ZTEST_SUITE(link, NULL, NULL, NULL, NULL, NULL);

ZTEST(link, test_no_connection_returns_false_and_calls_nothing)
{
	struct GlassesState *gs = g1_state();

	gs->ble_context.last_rx_time = 1000;

	zassert_false(ble_drop_silent_phone(gs, NULL, 1000 + 600000));
	zassert_equal(bt_conn_disconnect_fake.call_count, 0);
	zassert_equal(gs->ble_context.last_rx_time, 1000);
}

ZTEST(link, test_silent_android_phone_is_never_dropped)
{
	struct GlassesState *gs = g1_state();

	gs->phone_is_ios = 0;
	gs->ble_context.last_rx_time = 1000;

	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, 1000 + 30001));
	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, 1000 + 3600000));
	zassert_equal(bt_conn_disconnect_fake.call_count, 0);
	zassert_equal(gs->ble_context.last_rx_time, 1000);
}

ZTEST(link, test_silent_ios_phone_is_never_dropped)
{
	struct GlassesState *gs = g1_state();

	gs->phone_is_ios = 1;
	gs->ble_context.last_rx_time = 1000;

	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, 1000 + 30001));
	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, 1000 + 3600000));
	zassert_equal(bt_conn_disconnect_fake.call_count, 0);
	zassert_equal(gs->ble_context.last_rx_time, 1000);
}

/* last rx 4096 ms before the 2^32 ms wrap */
ZTEST(link, test_silence_across_the_32_bit_uptime_wrap_does_not_drop)
{
	struct GlassesState *gs = g1_state();
	const int64_t wrap = 0x100000000LL;

	gs->ble_context.last_rx_time = 0xfffff000u;

	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, wrap + 25905));
	zassert_false(ble_drop_silent_phone(gs, G1_FAKE_CONN, wrap + 25905 + 30001));
	zassert_equal(bt_conn_disconnect_fake.call_count, 0);
}
