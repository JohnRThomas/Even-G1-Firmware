/*
 * What a G2 takes of a message: the sizes of its nanopb message descriptors.
 *
 * The G2 decodes every message of the phone into a C struct with fixed arrays; a field longer
 * than its array, a repeated field with more entries than the array has, or a number that does
 * not fit its member fails the decode, and the message is then refused or dropped as a whole.
 * A service lists those sizes as a table of struct pb_limit and checks a message against it
 * before it looks at anything else.
 */
#ifndef G2_PB_LIMIT_H_
#define G2_PB_LIMIT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum pb_limit_kind {
	PB_LIM_BYTES, /* bytes of the field at the path, each time it occurs */
	PB_LIM_COUNT, /* times the field at the path occurs in its message */
	PB_LIM_U8,    /* every number of the message at the path */
};

struct pb_limit {
	uint8_t path[3]; /* field numbers from the package down; 0 ends it */
	uint8_t kind;
	uint16_t max;
};

/* True when the message keeps within all n limits. */
bool pb_limits_ok(const uint8_t *msg, uint32_t len, const struct pb_limit *limits, size_t n);

#endif /* G2_PB_LIMIT_H_ */
