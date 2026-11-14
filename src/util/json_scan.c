/*
 * JSON scanner (json_scan.h): a cursor over the text and a bit per open container, no
 * recursion; json_skip() checks a value of any shape with a bit stack of its own.
 */
#include <string.h>
#include "util/json_scan.h"

/* where a decoded string goes: at most size - 1 bytes, always NUL-terminated */
struct sink {
	char *buf; /* NULL: the string is checked only */
	size_t size;
	size_t len;
	bool stop; /* nothing more is stored: a character did not fit, or \u0000 */
	bool cut;  /* a character did not fit */
};

static const char *const literals[] = {
	[JSON_TRUE] = "true",
	[JSON_FALSE] = "false",
	[JSON_NULL] = "null",
};

static bool fail(struct json_scan *s)
{
	s->err = true;
	return false;
}

/* a value at depth 0 was read whole: the root is done */
static bool done(struct json_scan *s)
{
	if (s->depth == 0) {
		s->root_read = true;
	}
	return true;
}

static bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static void skip_ws(struct json_scan *s)
{
	while (s->p < s->end && (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')) {
		s->p++;
	}
}

static bool literal_at(const struct json_scan *s, enum json_type type)
{
	size_t n = strlen(literals[type]);

	return (size_t)(s->end - s->p) >= n && memcmp(s->p, literals[type], n) == 0;
}

void json_scan_init(struct json_scan *s, const char *text, size_t len)
{
	memset(s, 0, sizeof(*s));
	s->p = text;
	s->end = text + len;
	if (len >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0) {
		s->p += 3;
	}
}

enum json_type json_peek(struct json_scan *s)
{
	enum json_type type;

	if (s->err) {
		return JSON_NONE;
	}
	skip_ws(s);
	/* after the root value nothing more is read */
	if (s->p >= s->end || (s->depth == 0 && s->root_read)) {
		fail(s);
		return JSON_NONE;
	}
	switch (*s->p) {
	case '{':
		return JSON_OBJECT;
	case '[':
		return JSON_ARRAY;
	case '"':
		return JSON_STRING;
	case 't':
		type = JSON_TRUE;
		break;
	case 'f':
		type = JSON_FALSE;
		break;
	case 'n':
		type = JSON_NULL;
		break;
	default:
		if (*s->p == '-' || is_digit(*s->p)) {
			return JSON_NUMBER;
		}
		fail(s);
		return JSON_NONE;
	}
	if (!literal_at(s, type)) {
		fail(s);
		return JSON_NONE;
	}
	return type;
}

/* ---- strings ---- */

static void put(struct sink *o, const void *c, size_t n)
{
	if (o->buf == NULL || o->stop) {
		return;
	}
	if (n > o->size - 1 - o->len) {
		o->stop = true;
		o->cut = true;
		return;
	}
	memcpy(o->buf + o->len, c, n);
	o->len += n;
	o->buf[o->len] = '\0';
}

/* bytes of the UTF-8 character at p: its lead byte and the continuation bytes that follow
 * it, as many as the lead byte announces; a stray byte is a character of its own */
static size_t utf8_char_len(const char *p, const char *end)
{
	uint8_t lead = (uint8_t)*p;
	size_t need = 1;
	size_t n = 1;

	if ((lead & 0xe0) == 0xc0) {
		need = 2;
	} else if ((lead & 0xf0) == 0xe0) {
		need = 3;
	} else if ((lead & 0xf8) == 0xf0) {
		need = 4;
	}
	while (n < need && p + n < end && ((uint8_t)p[n] & 0xc0) == 0x80) {
		n++;
	}
	return n;
}

/* four hex digits at p (there are four bytes), or -1 */
static int32_t hex4(const char *p)
{
	int32_t v = 0;

	for (int i = 0; i < 4; i++) {
		char c = p[i];

		v <<= 4;
		if (is_digit(c)) {
			v |= c - '0';
		} else if (c >= 'a' && c <= 'f') {
			v |= c - 'a' + 10;
		} else if (c >= 'A' && c <= 'F') {
			v |= c - 'A' + 10;
		} else {
			return -1;
		}
	}
	return v;
}

/* \uXXXX at p, or a surrogate pair \uD8XX\uDCXX: the code point stored as UTF-8; returns
 * what follows, NULL if malformed */
static const char *unicode_escape(const char *p, const char *end, struct sink *o)
{
	int32_t hi;
	int32_t lo;
	uint32_t cp;
	uint8_t utf8[4];
	size_t n;

	if (end - p < 6) {
		return NULL;
	}
	hi = hex4(p + 2);
	if (hi < 0 || (hi >= 0xdc00 && hi <= 0xdfff)) {
		return NULL;
	}
	p += 6;
	cp = (uint32_t)hi;
	if (hi >= 0xd800 && hi <= 0xdbff) {
		if (end - p < 6 || p[0] != '\\' || p[1] != 'u') {
			return NULL;
		}
		lo = hex4(p + 2);
		if (lo < 0xdc00 || lo > 0xdfff) {
			return NULL;
		}
		p += 6;
		cp = 0x10000 + (((uint32_t)hi - 0xd800) << 10) + ((uint32_t)lo - 0xdc00);
	}
	if (cp == 0) {
		o->stop = true;
		return p;
	}
	if (cp < 0x80) {
		utf8[0] = (uint8_t)cp;
		n = 1;
	} else if (cp < 0x800) {
		utf8[0] = (uint8_t)(0xc0 | (cp >> 6));
		utf8[1] = (uint8_t)(0x80 | (cp & 0x3f));
		n = 2;
	} else if (cp < 0x10000) {
		utf8[0] = (uint8_t)(0xe0 | (cp >> 12));
		utf8[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3f));
		utf8[2] = (uint8_t)(0x80 | (cp & 0x3f));
		n = 3;
	} else {
		utf8[0] = (uint8_t)(0xf0 | (cp >> 18));
		utf8[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3f));
		utf8[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3f));
		utf8[3] = (uint8_t)(0x80 | (cp & 0x3f));
		n = 4;
	}
	put(o, utf8, n);
	return p;
}

/* the escape at p (a backslash): returns what follows, NULL if malformed */
static const char *escape(const char *p, const char *end, struct sink *o)
{
	char c;

	if (end - p < 2) {
		return NULL;
	}
	switch (p[1]) {
	case '"':
	case '\\':
	case '/':
		c = p[1];
		break;
	case 'b':
		c = '\b';
		break;
	case 'f':
		c = '\f';
		break;
	case 'n':
		c = '\n';
		break;
	case 'r':
		c = '\r';
		break;
	case 't':
		c = '\t';
		break;
	case 'u':
		return unicode_escape(p, end, o);
	default:
		return NULL;
	}
	put(o, &c, 1);
	return p + 2;
}

/* the string at the cursor (a quote); whole: a string that does not fit reads as "" */
static bool scan_string(struct json_scan *s, char *buf, size_t size, bool whole)
{
	struct sink o = {.buf = size > 0 ? buf : NULL, .size = size};
	const char *p = s->p + 1;
	size_t n;

	if (o.buf != NULL) {
		o.buf[0] = '\0';
	}
	for (;;) {
		if (p >= s->end || (uint8_t)*p < 0x20) {
			return fail(s);
		}
		if (*p == '"') {
			break;
		}
		if (*p == '\\') {
			p = escape(p, s->end, &o);
			if (p == NULL) {
				return fail(s);
			}
			continue;
		}
		n = utf8_char_len(p, s->end);
		put(&o, p, n);
		p += n;
	}
	s->p = p + 1;
	if (whole && o.cut) {
		o.buf[0] = '\0';
	}
	return true;
}

/* the key of a member and its colon, leaving the cursor at the value */
static bool member_key(struct json_scan *s, char *key, size_t size)
{
	skip_ws(s);
	if (s->p >= s->end || *s->p != '"' || !scan_string(s, key, size, true)) {
		return fail(s);
	}
	skip_ws(s);
	if (s->p >= s->end || *s->p != ':') {
		return fail(s);
	}
	s->p++;
	return true;
}

bool json_get_string(struct json_scan *s, char *out, size_t size)
{
	if (json_peek(s) != JSON_STRING) {
		if (out != NULL && size > 0) {
			out[0] = '\0';
		}
		return fail(s);
	}
	return scan_string(s, out, size, false) && done(s);
}

/* ---- numbers ---- */

/*
 * The number at the cursor. Its digits go into a 64-bit mantissa (those that do not fit
 * are dropped, counted in exp10 for the integer part) and the value is the mantissa
 * scaled by 10^exp10, truncated toward zero, saturated.
 */
static bool scan_number(struct json_scan *s, int64_t *value)
{
	const char *p = s->p;
	bool neg = false;
	bool full = false;
	uint64_t limit;
	uint64_t mant = 0;
	int32_t exp10 = 0;
	int32_t e = 0;
	bool e_neg = false;

	if (*p == '-') {
		neg = true;
		p++;
	}
	limit = (uint64_t)INT64_MAX + (neg ? 1 : 0);
	if (p >= s->end || !is_digit(*p)) {
		return fail(s);
	}
	if (*p == '0') {
		p++;
	} else {
		for (; p < s->end && is_digit(*p); p++) {
			uint32_t d = *p - '0';

			if (!full && mant <= (limit - d) / 10) {
				mant = mant * 10 + d;
			} else {
				/* a dropped digit of the integer part still counts */
				full = true;
				if (exp10 < 100000) {
					exp10++;
				}
			}
		}
	}
	if (p < s->end && *p == '.') {
		p++;
		if (p >= s->end || !is_digit(*p)) {
			return fail(s);
		}
		for (; p < s->end && is_digit(*p); p++) {
			uint32_t d = *p - '0';

			if (!full && mant <= (limit - d) / 10 && exp10 > -100000) {
				mant = mant * 10 + d;
				exp10--;
			} else {
				full = true;
			}
		}
	}
	if (p < s->end && (*p == 'e' || *p == 'E')) {
		p++;
		if (p < s->end && (*p == '+' || *p == '-')) {
			e_neg = *p == '-';
			p++;
		}
		if (p >= s->end || !is_digit(*p)) {
			return fail(s);
		}
		for (; p < s->end && is_digit(*p); p++) {
			if (e < 100000) {
				e = e * 10 + (*p - '0');
			}
		}
	}
	s->p = p;
	if (value == NULL) {
		return true;
	}
	exp10 += e_neg ? -e : e;
	for (; exp10 > 0 && mant != 0; exp10--) {
		if (mant > limit / 10) {
			mant = limit;
			break;
		}
		mant *= 10;
	}
	for (; exp10 < 0 && mant != 0; exp10++) {
		mant /= 10;
	}
	if (neg) {
		*value = mant == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)mant;
	} else {
		*value = (int64_t)mant;
	}
	return true;
}

bool json_get_int(struct json_scan *s, int64_t *value)
{
	if (json_peek(s) != JSON_NUMBER) {
		return fail(s);
	}
	return scan_number(s, value) && done(s);
}

/* ---- containers ---- */

static bool enter(struct json_scan *s, enum json_type type)
{
	if (json_peek(s) != type || s->depth >= JSON_SCAN_DEPTH_MAX) {
		return fail(s);
	}
	s->p++;
	s->first |= 1u << s->depth;
	s->depth++;
	return true;
}

bool json_enter_object(struct json_scan *s)
{
	return enter(s, JSON_OBJECT);
}

bool json_enter_array(struct json_scan *s)
{
	return enter(s, JSON_ARRAY);
}

/* before the next member or element of the container entered last: false when it closes
 * here with `close` (the scanner leaves it) or on an error */
static bool next(struct json_scan *s, char close)
{
	uint32_t bit;

	if (s->err || s->depth == 0) {
		return fail(s);
	}
	bit = 1u << (s->depth - 1);
	skip_ws(s);
	if (s->p >= s->end) {
		return fail(s);
	}
	if (*s->p == close) {
		s->p++;
		s->first &= ~bit;
		s->depth--;
		done(s);
		return false;
	}
	if (s->first & bit) {
		s->first &= ~bit;
	} else if (*s->p == ',') {
		s->p++;
	} else {
		return fail(s);
	}
	return true;
}

bool json_next_key(struct json_scan *s, char *key, size_t size)
{
	if (size > 0) {
		key[0] = '\0';
	}
	return next(s, '}') && member_key(s, key, size);
}

bool json_next_element(struct json_scan *s)
{
	return next(s, ']');
}

bool json_skip(struct json_scan *s)
{
	uint32_t obj = 0; /* bit n: the container at skip depth n is an object */
	unsigned int depth = 0;
	enum json_type type;
	bool is_obj;

	for (;;) {
		/* a value */
		type = json_peek(s);
		switch (type) {
		case JSON_OBJECT:
		case JSON_ARRAY:
			if (depth >= JSON_SCAN_DEPTH_MAX) {
				return fail(s);
			}
			is_obj = type == JSON_OBJECT;
			s->p++;
			obj = is_obj ? obj | (1u << depth) : obj & ~(1u << depth);
			depth++;
			skip_ws(s);
			if (s->p < s->end && *s->p == (is_obj ? '}' : ']')) {
				s->p++;
				depth--;
				break;
			}
			if (is_obj && !member_key(s, NULL, 0)) {
				return false;
			}
			continue;
		case JSON_STRING:
			if (!scan_string(s, NULL, 0, false)) {
				return false;
			}
			break;
		case JSON_NUMBER:
			if (!scan_number(s, NULL)) {
				return false;
			}
			break;
		case JSON_TRUE:
		case JSON_FALSE:
		case JSON_NULL:
			s->p += strlen(literals[type]);
			break;
		default:
			return false;
		}
		/* after a value: leave the containers it closes, or go on to the next value */
		for (;;) {
			if (depth == 0) {
				return done(s);
			}
			skip_ws(s);
			if (s->p >= s->end) {
				return fail(s);
			}
			is_obj = (obj & (1u << (depth - 1))) != 0;
			if (*s->p == ',') {
				s->p++;
				if (is_obj && !member_key(s, NULL, 0)) {
					return false;
				}
				break;
			}
			if (*s->p != (is_obj ? '}' : ']')) {
				return fail(s);
			}
			s->p++;
			depth--;
		}
	}
}

bool json_scan_end(struct json_scan *s)
{
	if (s->err || s->depth != 0 || !s->root_read) {
		return false;
	}
	skip_ws(s);
	return s->p == s->end;
}

bool json_key_is(const char *key, const char *name)
{
	for (;; key++, name++) {
		char a = *key;
		char b = *name;

		if (a >= 'A' && a <= 'Z') {
			a += 'a' - 'A';
		}
		if (b >= 'A' && b <= 'Z') {
			b += 'a' - 'A';
		}
		if (a != b) {
			return false;
		}
		if (a == '\0') {
			return true;
		}
	}
}
