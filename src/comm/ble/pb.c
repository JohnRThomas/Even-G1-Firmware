/*
 * Minimal protobuf wire-format reader and writer for the phone protocol.
 */
#include <string.h>
#include "comm/ble/pb.h"

#define SUB_LEN_RESERVE 2 /* bytes reserved for a nested message's length */

static bool read_varint(struct pb_reader *r, uint64_t *v)
{
	uint64_t out = 0;
	int shift = 0;

	while (r->p < r->end && shift < 64) {
		uint8_t b = *r->p++;

		out |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) {
			*v = out;
			return true;
		}
		shift += 7;
	}
	return false;
}

bool pb_next(struct pb_reader *r, struct pb_field *f)
{
	uint64_t tag;
	uint64_t len;

	if (r->p >= r->end) {
		return false;
	}
	if (!read_varint(r, &tag)) {
		return false;
	}
	f->num = (uint32_t)(tag >> 3);
	f->wire = tag & 7;
	f->data = NULL;
	f->len = 0;
	f->varint = 0;
	switch (f->wire) {
	case PB_WIRE_VARINT:
		return read_varint(r, &f->varint);
	case PB_WIRE_FIXED64:
		if (r->end - r->p < 8) {
			return false;
		}
		memcpy(&f->varint, r->p, 8);
		r->p += 8;
		return true;
	case PB_WIRE_FIXED32: {
		uint32_t v;

		if (r->end - r->p < 4) {
			return false;
		}
		memcpy(&v, r->p, 4);
		f->varint = v;
		r->p += 4;
		return true;
	}
	case PB_WIRE_BYTES:
		if (!read_varint(r, &len) || len > (uint64_t)(r->end - r->p)) {
			return false;
		}
		f->data = r->p;
		f->len = (uint32_t)len;
		r->p += len;
		return true;
	default:
		return false;
	}
}

bool pb_valid(const uint8_t *msg, size_t len)
{
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *at;

	pb_reader_init(&r, msg, len);
	do {
		at = r.p;
	} while (pb_next(&r, &f));
	/* the reader stopped at the end, not in a field */
	return at == r.end;
}

bool pb_find(const uint8_t *msg, size_t len, uint32_t num, struct pb_field *f)
{
	struct pb_reader r;

	if (msg == NULL) {
		return false;
	}
	pb_reader_init(&r, msg, len);
	while (pb_next(&r, f)) {
		if (f->num == num) {
			return true;
		}
	}
	return false;
}

uint64_t pb_get_varint(const uint8_t *msg, size_t len, uint32_t num, uint64_t dflt)
{
	struct pb_field f;

	if (pb_find(msg, len, num, &f) && f.wire != PB_WIRE_BYTES) {
		return f.varint;
	}
	return dflt;
}

size_t pb_get_string(const uint8_t *msg, size_t len, uint32_t num, char *out, size_t out_size)
{
	struct pb_field f;
	size_t n = 0;

	if (out_size == 0) {
		return 0;
	}
	if (pb_find(msg, len, num, &f) && f.wire == PB_WIRE_BYTES) {
		n = f.len < out_size - 1 ? f.len : out_size - 1;
		memcpy(out, f.data, n);
	}
	out[n] = '\0';
	return n;
}

const uint8_t *pb_get_bytes(const uint8_t *msg, size_t len, uint32_t num, uint32_t *out_len)
{
	struct pb_field f;

	if (pb_find(msg, len, num, &f) && f.wire == PB_WIRE_BYTES) {
		*out_len = f.len;
		return f.data;
	}
	*out_len = 0;
	return NULL;
}

/* ---- writer ---- */

static void put_byte(struct pb_writer *w, uint8_t b)
{
	if (w->len < w->cap) {
		w->buf[w->len++] = b;
	} else {
		w->err = true;
	}
}

static void put_varint_raw(struct pb_writer *w, uint64_t v)
{
	while (v >= 0x80) {
		put_byte(w, (uint8_t)(v | 0x80));
		v >>= 7;
	}
	put_byte(w, (uint8_t)v);
}

static void put_tag(struct pb_writer *w, uint32_t num, enum pb_wire wire)
{
	put_varint_raw(w, ((uint64_t)num << 3) | wire);
}

void pb_put_varint(struct pb_writer *w, uint32_t num, uint64_t v)
{
	put_tag(w, num, PB_WIRE_VARINT);
	put_varint_raw(w, v);
}

void pb_put_sint(struct pb_writer *w, uint32_t num, int64_t v)
{
	pb_put_varint(w, num, ((uint64_t)v << 1) ^ (uint64_t)(v >> 63));
}

void pb_put_bool(struct pb_writer *w, uint32_t num, bool v)
{
	pb_put_varint(w, num, v ? 1 : 0);
}

void pb_put_fixed32(struct pb_writer *w, uint32_t num, uint32_t v)
{
	put_tag(w, num, PB_WIRE_FIXED32);
	for (int i = 0; i < 4; i++) {
		put_byte(w, (uint8_t)(v >> (8 * i)));
	}
}

void pb_put_float(struct pb_writer *w, uint32_t num, float v)
{
	uint32_t bits;

	memcpy(&bits, &v, sizeof(bits));
	pb_put_fixed32(w, num, bits);
}

void pb_put_raw(struct pb_writer *w, const void *data, size_t len)
{
	if (w->len + len > w->cap) {
		w->err = true;
		return;
	}
	memcpy(w->buf + w->len, data, len);
	w->len += len;
}

void pb_put_bytes(struct pb_writer *w, uint32_t num, const void *data, size_t len)
{
	put_tag(w, num, PB_WIRE_BYTES);
	put_varint_raw(w, len);
	pb_put_raw(w, data, len);
}

void pb_put_string(struct pb_writer *w, uint32_t num, const char *s)
{
	pb_put_bytes(w, num, s, s ? strlen(s) : 0);
}

size_t pb_sub_begin(struct pb_writer *w, uint32_t num)
{
	size_t mark;

	put_tag(w, num, PB_WIRE_BYTES);
	mark = w->len;
	for (int i = 0; i < SUB_LEN_RESERVE; i++) {
		put_byte(w, 0);
	}
	return mark;
}

void pb_sub_end(struct pb_writer *w, size_t mark)
{
	size_t content = w->len - mark - SUB_LEN_RESERVE;
	size_t need = pb_varint_size(content);
	uint8_t *at = w->buf + mark;

	if (w->err) {
		return;
	}
	if (need > SUB_LEN_RESERVE) {
		/* the content grows the length field: make room for it */
		if (w->len + (need - SUB_LEN_RESERVE) > w->cap) {
			w->err = true;
			return;
		}
		memmove(at + need, at + SUB_LEN_RESERVE, content);
		w->len += need - SUB_LEN_RESERVE;
	} else if (need < SUB_LEN_RESERVE) {
		memmove(at + need, at + SUB_LEN_RESERVE, content);
		w->len -= SUB_LEN_RESERVE - need;
	}
	for (size_t i = 0; i < need; i++) {
		uint8_t b = content & 0x7f;

		content >>= 7;
		at[i] = i + 1 < need ? (b | 0x80) : b;
	}
}
