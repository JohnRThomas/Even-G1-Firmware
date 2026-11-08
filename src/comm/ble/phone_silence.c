/*
 * Phone link silence policy, see phone_silence.h.
 */
#include "comm/ble/phone_silence.h"

bool ble_drop_silent_phone(struct GlassesState *state, struct bt_conn *conn, int64_t now_ms)
{
	ARG_UNUSED(state);
	ARG_UNUSED(conn);
	ARG_UNUSED(now_ms);

	/* A phone keeps its link however long it stays silent, Android or iOS */
	return false;
}
