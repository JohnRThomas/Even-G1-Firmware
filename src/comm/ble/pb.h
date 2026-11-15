/*
 * Minimal protobuf wire-format reader and writer for the phone protocol.
 *
 * The reader walks the fields of one message in order; nested messages are
 * read by opening a second reader on the bytes of a length-delimited field.
 * The writer appends fields to a caller-supplied buffer and never writes past
 * its end; an overflow is remembered in `err` and checked once at the end.
 */
#ifndef PB_H_
#define PB_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

enum pb_wire {
	PB_WIRE_VARINT = 0,
	PB_WIRE_FIXED64 = 1,
	PB_WIRE_BYTES = 2,
	PB_WIRE_FIXED32 = 5,
};

struct pb_reader {
	const uint8_t *p;
	const uint8_t *end;
};

/* one field as returned by pb_next(); for PB_WIRE_BYTES data/len hold the content */
struct pb_field {
	uint32_t num;
	uint8_t wire;
	uint64_t varint;      /* PB_WIRE_VARINT, PB_WIRE_FIXED32, PB_WIRE_FIXED64 */
	const uint8_t *data;  /* PB_WIRE_BYTES */
	uint32_t len;
};

static inline void pb_reader_init(struct pb_reader *r, const uint8_t *data, size_t len)
{
	r->p = data;
	r->end = data + len;
}

/* Reads the next field; false at the end of the message or on malformed data. */
bool pb_next(struct pb_reader *r, struct pb_field *f);

/* True if the message's fields can be read to its end (nested messages are not looked into). */
bool pb_valid(const uint8_t *msg, size_t len);
/* Reads field `num` of a message (first occurrence); false if absent. */
bool pb_find(const uint8_t *msg, size_t len, uint32_t num, struct pb_field *f);
/* Convenience: varint field or `dflt` if absent. */
uint64_t pb_get_varint(const uint8_t *msg, size_t len, uint32_t num, uint64_t dflt);
/* Convenience: copies a string field into `out` (always NUL-terminated); returns its length. */
size_t pb_get_string(const uint8_t *msg, size_t len, uint32_t num, char *out, size_t out_size);
/* Convenience: pointer and length of a bytes/submessage field; NULL if absent. */
const uint8_t *pb_get_bytes(const uint8_t *msg, size_t len, uint32_t num, uint32_t *out_len);

/* zigzag decode of an sint32/sint64 varint */
static inline int64_t pb_zigzag(uint64_t v)
{
	return (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
}

struct pb_writer {
	uint8_t *buf;
	size_t len;
	size_t cap;
	bool err;
};

static inline void pb_writer_init(struct pb_writer *w, uint8_t *buf, size_t cap)
{
	w->buf = buf;
	w->len = 0;
	w->cap = cap;
	w->err = false;
}

void pb_put_varint(struct pb_writer *w, uint32_t num, uint64_t v);
void pb_put_sint(struct pb_writer *w, uint32_t num, int64_t v);     /* zigzag */
void pb_put_bool(struct pb_writer *w, uint32_t num, bool v);
void pb_put_fixed32(struct pb_writer *w, uint32_t num, uint32_t v);
void pb_put_float(struct pb_writer *w, uint32_t num, float v);
void pb_put_bytes(struct pb_writer *w, uint32_t num, const void *data, size_t len);
void pb_put_string(struct pb_writer *w, uint32_t num, const char *s);
/* Appends raw already-encoded bytes (used for nested messages built elsewhere). */
void pb_put_raw(struct pb_writer *w, const void *data, size_t len);

/*
 * Nested message: pb_sub_begin() writes the tag and reserves room for the
 * length, pb_sub_end() fills the length in once the content has been written.
 */
size_t pb_sub_begin(struct pb_writer *w, uint32_t num);
void pb_sub_end(struct pb_writer *w, size_t mark);

/* number of bytes a varint takes */
static inline size_t pb_varint_size(uint64_t v)
{
	size_t n = 1;

	while (v >= 0x80) {
		v >>= 7;
		n++;
	}
	return n;
}

#endif /* PB_H_ */
