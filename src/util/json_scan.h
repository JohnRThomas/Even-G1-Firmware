/*
 * JSON scanner (json_scan.c): reads a JSON text in place, one value after the other, with
 * no heap and no tree. The caller walks the structure it expects and skips the rest:
 *
 *   json_scan_init(&s, text, len);
 *   if (json_enter_object(&s)) {
 *           while (json_next_key(&s, key, sizeof(key))) {
 *                   if (json_key_is(key, "title") && json_peek(&s) == JSON_STRING) {
 *                           json_get_string(&s, title, sizeof(title));
 *                   } else {
 *                           json_skip(&s);
 *                   }
 *           }
 *   }
 *   ok = json_scan_end(&s);      the text was one well-formed value, all of it read
 *
 * The text is RFC 8259 JSON: white space is space, tab, CR and LF; a string holds no raw
 * byte below 0x20 and only the escapes \" \\ \/ \b \f \n \r \t \uXXXX (a surrogate pair
 * gives one character, a lone surrogate is an error); numbers are -?int[.frac][e[+-]exp]
 * without leading zeros. A UTF-8 byte order mark at the start is skipped (as cJSON does).
 * Every read is bounded by len: a NUL byte is not an end, and nothing past len is read.
 * Containers nest JSON_SCAN_DEPTH_MAX deep for the caller, and as deep again inside a
 * skipped value; deeper is an error.
 *
 * An error (malformed text, a value read as another type, a container left early) is
 * sticky: every later call returns false (JSON_NONE) and json_scan_end() reports it.
 */
#ifndef G1_UTIL_JSON_SCAN_H_
#define G1_UTIL_JSON_SCAN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define JSON_SCAN_DEPTH_MAX 32

enum json_type {
	JSON_NONE = 0, /* an error, or no value starts here */
	JSON_OBJECT,
	JSON_ARRAY,
	JSON_STRING,
	JSON_NUMBER,
	JSON_TRUE,
	JSON_FALSE,
	JSON_NULL,
};

struct json_scan {
	const char *p;   /* next byte to read */
	const char *end; /* one past the last byte */
	uint32_t first;  /* bit n: the container at depth n + 1 has had no member yet */
	uint8_t depth;   /* containers entered and not left */
	bool root_read;  /* the value at depth 0 was read whole */
	bool err;
};

void json_scan_init(struct json_scan *s, const char *text, size_t len);
/* The type of the value at the cursor, which is left there; JSON_NONE on an error. */
enum json_type json_peek(struct json_scan *s);
/* Enters the object or array at the cursor. */
bool json_enter_object(struct json_scan *s);
bool json_enter_array(struct json_scan *s);
/*
 * Moves to the next member of the object entered last: its key is decoded into key (a
 * key that does not fit whole reads as "", which no name matches) and the cursor is left
 * at its value, which the caller reads or skips before the next call. False once the
 * object is closed (the scanner is then back in the container around it) or on an error.
 */
bool json_next_key(struct json_scan *s, char *key, size_t size);
/* The same for the next element of the array entered last. */
bool json_next_element(struct json_scan *s);
/*
 * Reads the string at the cursor into out (NULL with size 0: checked only): at most
 * size - 1 bytes, cut before the first character that does not fit whole (a UTF-8
 * sequence is never split), NUL-terminated. A \u0000 ends what is stored, as in a C
 * string; the rest of the string is still read.
 */
bool json_get_string(struct json_scan *s, char *out, size_t size);
/* Reads the number at the cursor, truncated toward zero, saturated to the int64 range. */
bool json_get_int(struct json_scan *s, int64_t *value);
/* Reads (and checks) the value at the cursor, whatever its type, containers included. */
bool json_skip(struct json_scan *s);
/* True when no error happened, every container was left and only white space remains. */
bool json_scan_end(struct json_scan *s);
/* A key compared with a name ignoring ASCII case, as cJSON_GetObjectItem() did. */
bool json_key_is(const char *key, const char *name);

#endif /* G1_UTIL_JSON_SCAN_H_ */
