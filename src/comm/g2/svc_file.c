/*
 * Phone protocol: file service (EFS), 0xC4 commands and 0xC5 data. Receives the
 * notification and whitelist JSON files and hands them to the G1 parsers. The
 * file export engine (0xC6 / 0xC7) is refused in svc_stub.c.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

/* ---- file service (EFS) receive state ---- */
#define EFS_FILE_MAX 0x4000
#define EFS_META_LEN 92

enum efs_type {
	EFS_TYPE_WHITELIST = 0,
	EFS_TYPE_NOTIFICATION = 1,
};

static struct {
	uint8_t *buf;
	uint32_t type;
	uint32_t length;
	uint32_t crc;
	uint32_t received;
	bool active;
} efs;

/* CRC-32C, MSB-first, init 0, no final xor (check value 0xc052a8c8 for "123456789") */
static uint32_t crc32c_msb(const uint8_t *data, size_t len)
{
	uint32_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i] << 24;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x1edc6f41u : crc << 1;
		}
	}
	return crc;
}

static void efs_reset(void)
{
	if (efs.buf != NULL) {
		k_free(efs.buf);
	}
	memset(&efs, 0, sizeof(efs));
}

static void efs_reply(const struct link_msg *req, uint8_t cid, uint8_t status)
{
	uint8_t rsp[2] = {cid, status};

	link_reply(req, rsp, sizeof(rsp));
}

/* Replaces the JSON root key the phone app uses with the one the G1 parser expects. */
static void rename_json_root(char *json, size_t *len, const char *from, const char *to)
{
	char *at = strstr(json, from);
	size_t flen = strlen(from), tlen = strlen(to);

	if (at == NULL || tlen > flen) {
		return;
	}
	memmove(at + tlen, at + flen, *len - (at - json) - flen + 1);
	memcpy(at, to, tlen);
	*len -= flen - tlen;
}

/* A complete file arrived: hand it to the G1 whitelist or notification parser. */
static void efs_deliver(struct ble_context *ctx)
{
	char *json = (char *)efs.buf;
	size_t len = efs.length;
	uint8_t total, idx;

	json[len] = '\0';
	switch (efs.type) {
	case EFS_TYPE_WHITELIST:
		/* 0x04 chunks: [cmd, total, idx, json] with 0-based idx */
		total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
		for (idx = 0; idx < total; idx++) {
			size_t off = idx * G1_TEXT_CHUNK;
			size_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

			pkt[0] = BLE_CMD_NOTIFI_WHITELIST_SET;
			pkt[1] = total;
			pkt[2] = idx;
			memcpy(&pkt[3], json + off, n);
			g1_send(ctx, 3 + n);
		}
		break;
	case EFS_TYPE_NOTIFICATION: {
		/* 0x4b chunks: [cmd, msg_id, total, idx, json] */
		uint8_t msg_id = next_g1_seq();

		rename_json_root(json, &len, "android_notification", "ncs_notification");
		total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
		for (idx = 0; idx < total; idx++) {
			size_t off = idx * G1_TEXT_CHUNK;
			size_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

			pkt[0] = BLE_CMD_NOTIFICATION_SEND;
			pkt[1] = msg_id;
			pkt[2] = total;
			pkt[3] = idx;
			memcpy(&pkt[4], json + off, n);
			g1_send(ctx, 4 + n);
		}
		break;
	}
	default:
		G1_LOG_ERR("phone efs: file type %u not supported\n", efs.type);
		break;
	}
}

static void handle_file_cmd(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	uint8_t cid;

	if (msg->len < 1) {
		return;
	}
	cid = msg->payload[0];
	switch (cid) {
	case 0: {
		/* START: [0] + {u32 fileType, u32 length, u32 crc32c, char path[80]} */
		uint32_t v[3];

		if (msg->len < 1 + EFS_META_LEN) {
			efs_reply(msg, cid, EFS_REJECTED);
			return;
		}
		memcpy(v, &msg->payload[1], sizeof(v));
		efs_reset();
		if (v[0] != EFS_TYPE_WHITELIST && v[0] != EFS_TYPE_NOTIFICATION) {
			efs_reply(msg, cid, EFS_REJECTED);
			return;
		}
		if (v[1] == 0 || v[1] > EFS_FILE_MAX) {
			efs_reply(msg, cid, EFS_NO_RESOURCES);
			return;
		}
		efs.buf = k_malloc(v[1] + 1);
		if (efs.buf == NULL) {
			efs_reply(msg, cid, EFS_NO_RESOURCES);
			return;
		}
		efs.type = v[0];
		efs.length = v[1];
		efs.crc = v[2];
		efs.active = true;
		efs_reply(msg, cid, EFS_OK);
		break;
	}
	case 1:
		/* DATA prefix: the block follows on the data service id; not acknowledged */
		break;
	case 2:
		/* RESULT_CHECK */
		if (!efs.active || efs.received != efs.length ||
		    crc32c_msb(efs.buf, efs.length) != efs.crc) {
			efs_reply(msg, cid, EFS_CHECK_FAILED);
			efs_reset();
			return;
		}
		efs_reply(msg, cid, EFS_OK);
		efs_deliver(ctx);
		efs_reset();
		break;
	default:
		efs_reply(msg, cid, EFS_REJECTED);
		break;
	}
}

static void handle_file_data(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	if (!efs.active) {
		efs_reply(msg, 1, EFS_REJECTED);
		return;
	}
	if (efs.received + msg->len > efs.length) {
		efs_reply(msg, 1, EFS_CHECK_FAILED);
		return;
	}
	memcpy(efs.buf + efs.received, msg->payload, msg->len);
	efs.received += msg->len;
	/* the reply travels on the command service id */
	{
		struct link_msg hdr = *msg;

		hdr.sid = SID_FILE_CMD;
		efs_reply(&hdr, 1, EFS_OK);
	}
}

G2_SERVICE_DEFINE(file_cmd, .sid = SID_FILE_CMD, .handle = handle_file_cmd, .init = efs_reset);
G2_SERVICE_DEFINE(file_data, .sid = SID_FILE_DATA, .handle = handle_file_data);
