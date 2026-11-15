/*
 * The sizes of a G2's message descriptors, checked on the wire format (pb_limit.h).
 */
#include <zephyr/sys/util.h>
#include "comm/ble/pb.h"
#include "comm/g2/pb_limit.h"

static bool limit_ok(const uint8_t *m, uint32_t len, const struct pb_limit *l, int depth)
{
	uint8_t num = depth < ARRAY_SIZE(l->path) ? l->path[depth] : 0;
	bool leaf = depth + 1 == ARRAY_SIZE(l->path) || l->path[depth + 1] == 0;
	struct pb_reader r;
	struct pb_field f;
	uint32_t count = 0;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (num == 0) {
			if (f.wire == PB_WIRE_VARINT && f.varint > l->max) {
				return false;
			}
		} else if (f.num != num || f.wire != PB_WIRE_BYTES) {
			continue;
		} else if (!leaf || l->kind == PB_LIM_U8) {
			if (!limit_ok(f.data, f.len, l, depth + 1)) {
				return false;
			}
		} else if (l->kind == PB_LIM_COUNT ? ++count > l->max : f.len > l->max) {
			return false;
		}
	}
	return true;
}

bool pb_limits_ok(const uint8_t *msg, uint32_t len, const struct pb_limit *limits, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!limit_ok(msg, len, &limits[i], 0)) {
			return false;
		}
	}
	return true;
}
