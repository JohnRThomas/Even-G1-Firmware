/*
 * Phone protocol: file service (EFS), export direction, by which the app pulls a
 * file from the glasses: commands on 0xC6, the file's blocks on 0xC7. Payloads are
 * raw, [subcommand, ...] (eEvenFileExportServiceCID):
 *   00 + {u32 type, path[80]}  EXPORT_START -> 0xC6 {0, 0, size LE32, CRC-32C LE32}
 *                              and the first block (up to 4 KiB) on 0xC7, or
 *                              {0, 2} when there is no such file, {0, 1} for a
 *                              path its type does not allow
 *   01 + answer                EXPORT_DATA: the app took the block (answer 0): next
 *                              block; any other answer ends the export
 *   02 + answer                EXPORT_RESULT_CHECK: the app checked size and CRC;
 *                              the export ends, no answer
 *   03                         EXPORT_CANCEL -> 0xC6 {3, 0}, the export ends
 * After the last block the export is over. The files there are, generated when
 * read (efs_export.h):
 *   type 0 (notification whitelist): user/notify_whitelist.json, the whitelist the
 *     glasses hold written as JSON in the app's own layout (key order, compact), so
 *     that a whitelist the record holds whole comes back as the app sent it
 *   type 2 (logger): LOGGER_FILE_PATH, the tail of the console log (svc_logger.c)
 *   type 3 (tracepoint): none, the firmware records no tracepoints
 *   type 0xAA (any file): either of the above by its path
 * The import direction (0xC4 / 0xC5) is svc_file.c.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include "system/logging.h"
#include "services/notifications/whitelist.h"
#include "comm/g2/service.h"
#include "comm/g2/efs_export.h"

#define EFS_BLOCK    4096
#define EFS_PATH_LEN 80

/* eEvenFileExportServiceCID */
enum export_cid {
	EXPORT_START = 0,
	EXPORT_DATA = 1,
	EXPORT_RESULT_CHECK = 2,
	EXPORT_CANCEL = 3,
};

/* eEvenFileServiceType of an export */
enum export_type {
	TYPE_WHITELIST = 0,
	TYPE_LOGGER = 2,
	TYPE_TRACEPOINT = 3,
	TYPE_ANY = 0xaa,
};

struct efs_file {
	uint8_t type;
	const char *path;
	void (*write)(struct efs_out *o);
};

static void whitelist_write(struct efs_out *o);

static const struct efs_file files[] = {
	{TYPE_WHITELIST, "user/notify_whitelist.json", whitelist_write},
	{TYPE_LOGGER, LOGGER_FILE_PATH, logger_file_write},
};

/* the export running, if file != NULL */
static struct {
	const struct efs_file *file;
	uint32_t size;
	uint32_t sent;
	uint8_t pipe;
} exp;

uint32_t efs_crc32c(uint32_t crc, const void *data, size_t len)
{
	const uint8_t *p = data;

	while (len-- > 0) {
		crc ^= (uint32_t)*p++ << 24;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x1edc6f41u : crc << 1;
		}
	}
	return crc;
}

void efs_out_put(struct efs_out *o, const void *data, size_t len)
{
	const uint8_t *p = data;

	o->crc = efs_crc32c(o->crc, p, len);
	for (; len > 0; len--, p++, o->pos++) {
		if (o->pos - o->off < o->cap) {
			o->dst[o->pos - o->off] = *p;
		}
	}
}

static void out_str(struct efs_out *o, const char *s)
{
	efs_out_put(o, s, strlen(s));
}

/* a JSON string of at most `max` bytes of s: '"' and '\' escaped, control characters as \u00xx */
static void out_json_string(struct efs_out *o, const char *s, size_t max)
{
	static const char hex[] = "0123456789abcdef";
	char esc[6] = {'\\', 'u', '0', '0'};

	out_str(o, "\"");
	for (size_t i = 0; i < max && s[i] != '\0'; i++) {
		uint8_t c = s[i];

		if (c == '"' || c == '\\') {
			esc[1] = c;
			efs_out_put(o, esc, 2);
			esc[1] = 'u';
		} else if (c < 0x20) {
			esc[4] = hex[c >> 4];
			esc[5] = hex[c & 0xf];
			efs_out_put(o, esc, 6);
		} else {
			efs_out_put(o, &c, 1);
		}
	}
	out_str(o, "\"");
}

/* {"calendar_enable":b,"call_enable":b,"msg_enable":b,"ios_mail_enable":b,
 *  "app":{"enable":b,"list":[{"id":s,"name":s},...]}} */
static void whitelist_write(struct efs_out *o)
{
	static const char *const keys[] = {
		"{\"calendar_enable\":", ",\"call_enable\":", ",\"msg_enable\":",
		",\"ios_mail_enable\":", ",\"app\":{\"enable\":"};
	const struct app_whitelist *wl = (const struct app_whitelist *)get_app_whitelist_info();
	const bool flags[] = {wl->calendar_enable, wl->call_enable, wl->msg_enable,
			      wl->ios_mail_enable, wl->app_enable};

	for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
		out_str(o, keys[i]);
		out_str(o, flags[i] ? "true" : "false");
	}
	out_str(o, ",\"list\":[");
	for (size_t i = 0; i < wl->app_count && i < MAX_WHITE_LIST_APP_NUM; i++) {
		out_str(o, i == 0 ? "{\"id\":" : ",{\"id\":");
		out_json_string(o, wl->list[i].id, sizeof(wl->list[i].id));
		out_str(o, ",\"name\":");
		out_json_string(o, wl->list[i].name, sizeof(wl->list[i].name));
		out_str(o, "}");
	}
	out_str(o, "]}}");
}

static void export_reply(const struct link_msg *msg, uint8_t cid, uint8_t status)
{
	uint8_t rsp[2] = {cid, status};

	link_reply(msg, rsp, sizeof(rsp));
}

/* `path` is `prefix`, a decimal number that is not 0, then ".bin" */
static bool numbered_path(const char *path, const char *prefix)
{
	size_t n = strlen(prefix);
	uint32_t num = 0;

	if (strncmp(path, prefix, n) != 0) {
		return false;
	}
	for (path += n; *path >= '0' && *path <= '9'; path++) {
		num = num * 10 + (*path - '0');
	}
	return num != 0 && strcmp(path, ".bin") == 0;
}

/*
 * The paths a G2 takes for a file type (_efsExportFileParse 0x45ace4: "invalid tracepoint
 * export path", FUN_004591a4; "invalid logger export path", FUN_0045922a): a tracepoint file is
 * /log/tp/tp_<n>.bin, a log file /log/compress_log_<n>.bin or /log/hardfault.txt. The log this
 * firmware keeps is compress_log_0.bin, the name a G2's app asks for.
 */
static bool export_path_allowed(uint32_t type, const char *path)
{
	switch (type) {
	case TYPE_TRACEPOINT:
		return numbered_path(path, "/log/tp/tp_");
	case TYPE_LOGGER:
		return strcmp(path, LOGGER_FILE_PATH) == 0 ||
		       numbered_path(path, "/log/compress_log_") ||
		       strcmp(path, "/log/hardfault.txt") == 0;
	default:
		return true;
	}
}

/* START: the file of {u32 type, path[80]}; type 0 is the whitelist whatever the path. *status
 * is the answer when there is none: START_ERR for a path the type does not allow, else the
 * G2's "cannot compute its CRC". */
static const struct efs_file *export_find(const struct link_msg *msg, uint8_t *status)
{
	char path[EFS_PATH_LEN + 1];
	uint32_t type;
	size_t n;

	*status = EFS_REJECTED;
	if (msg->len < 1 + sizeof(type)) {
		return NULL;
	}
	type = sys_get_le32(&msg->payload[1]);
	n = MIN(msg->len - 1 - sizeof(type), EFS_PATH_LEN);
	memcpy(path, &msg->payload[1 + sizeof(type)], n);
	path[n] = '\0';
	if (!export_path_allowed(type, path)) {
		G1_LOG_INF("phone export: path %s not of type %u\n", path, type);
		return NULL;
	}
	*status = EFS_CRC;
	for (size_t i = 0; i < ARRAY_SIZE(files); i++) {
		if ((type == files[i].type || type == TYPE_ANY) &&
		    (type == TYPE_WHITELIST || strcmp(path, files[i].path) == 0)) {
			return &files[i];
		}
	}
	G1_LOG_INF("phone export: no file %u %s\n", type, path);
	return NULL;
}

/*
 * Writes the file out again and sends its next block on 0xC7; for the first block
 * (start != NULL) answers the START with the file's size and CRC-32C first. A file
 * that changed size since the START ends the export (the app's check would fail).
 */
static void export_block(const struct link_msg *start)
{
	struct efs_out o = {.off = exp.sent, .cap = EFS_BLOCK};
	uint8_t rsp[10] = {EXPORT_START, EFS_OK};
	uint32_t n;

	o.dst = k_malloc(EFS_BLOCK);
	if (o.dst == NULL) {
		if (start != NULL) {
			export_reply(start, EXPORT_START, EFS_IO);
		}
		exp.file = NULL;
		return;
	}
	exp.file->write(&o);
	if (start != NULL) {
		if (o.pos == 0) {
			export_reply(start, EXPORT_START, EFS_CRC);
			exp.file = NULL;
			goto out;
		}
		exp.size = o.pos;
		sys_put_le32(o.pos, &rsp[2]);
		sys_put_le32(o.crc, &rsp[6]);
		link_reply(start, rsp, sizeof(rsp));
	} else if (o.pos != exp.size) {
		exp.file = NULL;
		goto out;
	}
	n = MIN(EFS_BLOCK, exp.size - exp.sent);
	link_send_on(exp.pipe, link_next_seq(), SID_FILE_EXPORT_DATA, FRAME_FLAG_NOTIFY, o.dst, n);
	exp.sent += n;
	if (exp.sent >= exp.size) {
		exp.file = NULL;
	}
out:
	k_free(o.dst);
}

/*
 * An application started on the glasses: an export still running is given up and the app
 * told so, unasked, with CANCEL / RSP_CANCEL (G2 EFS_CancelExport 0x45b882: "device local
 * startup, cancel export and notify APP"), sent like an answer. BLE work thread.
 */
void efs_export_local_cancel(void)
{
	const uint8_t rsp[2] = {EXPORT_CANCEL, EFS_CANCEL};

	if (exp.file == NULL) {
		return;
	}
	exp.file = NULL;
	link_send_on(exp.pipe, link_next_seq(), SID_FILE_EXPORT_CMD, 0, rsp, sizeof(rsp));
}

static void handle_file_export(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			       uint32_t magic)
{
	uint8_t status;

	if (msg->len < 1) {
		return;
	}
	switch (msg->payload[0]) {
	case EXPORT_START:
		exp.file = export_find(msg, &status);
		if (exp.file == NULL) {
			export_reply(msg, EXPORT_START, status);
			break;
		}
		exp.sent = 0;
		exp.pipe = msg->pipe;
		export_block(msg);
		break;
	case EXPORT_DATA:
		if (exp.file == NULL) {
			break;
		}
		if (msg->len > 1 && msg->payload[1] != EFS_OK) {
			exp.file = NULL;
			break;
		}
		export_block(NULL);
		break;
	case EXPORT_RESULT_CHECK:
		exp.file = NULL;
		break;
	case EXPORT_CANCEL:
		exp.file = NULL;
		export_reply(msg, EXPORT_CANCEL, EFS_OK);
		break;
	default:
		break;
	}
}

/* the glasses take both ids as commands, as a G2 does; the phone writes 0xC6 */
G2_SERVICE_DEFINE(file_export_cmd, .sid = SID_FILE_EXPORT_CMD, .handle = handle_file_export);
G2_SERVICE_DEFINE(file_export_data, .sid = SID_FILE_EXPORT_DATA, .handle = handle_file_export);
