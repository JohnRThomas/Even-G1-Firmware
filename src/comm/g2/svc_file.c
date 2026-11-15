/*
 * Phone protocol: file service (EFS), import direction. Commands on 0xC4, the file's
 * blocks on 0xC5; flag 0x00, raw payloads, every answer is [command, eEvenFileServiceRsp]:
 *   0xC4 00 + {u32 fileType, u32 length, u32 CRC-32C, char path[80]}  SEND_START   -> 00 st
 *   0xC4 01                                                           SEND_DATA    arms the blocks
 *   0xC5 a block of the file (up to 4096 bytes)                                    -> 01 st on 0xC5
 *   0xC4 02                                                           RESULT_CHECK -> 02 st
 * The imports are the notification whitelist (type 0) and an Android notification
 * (type 1); a file whose length and CRC-32C are right at RESULT_CHECK goes to the
 * notification code before it is answered. A START closes a transfer left open. As the G2
 * firmware does (openCFW app/a-05-efs-service/efs_service.c): a too large notification is
 * refused at START with 1, a block outside a transfer is ignored, a wrong length or CRC
 * answers RESULT_CHECK with 6. A whitelist that is no whitelist (not JSON, a key missing)
 * is answered 0 like any file that arrived whole, and leaves the glasses without a whitelist
 * (the whitelist check then says FILE_INEXIST); one that cannot be written to flash is
 * answered 3 (FLASH_WRITE_ERR). A notification is answered 0 whatever becomes of it (not readable,
 * switched off, its app not on the whitelist), as on a G2.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/g2/service.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"

/* eEvenFileServiceType */
enum efs_type {
	EFS_TYPE_WHITELIST = 0,    /* NOTIFICATION_JSON_WHITELIST */
	EFS_TYPE_NOTIFICATION = 1, /* ANDROID_MSG_JSON_NOTIFICATION */
};

/* eEvenFileSendServiceCID */
enum efs_cid {
	EFS_START = 0,
	EFS_DATA = 1,
	EFS_RESULT_CHECK = 2,
};

#define EFS_META_LEN 92

/* largest file of each type: a G2 holds an Android notification below 0x2137 bytes; a
 * whitelist of 100 apps (the record's limit) with long ids still fits 16 KiB */
static const uint16_t efs_max_len[] = {
	[EFS_TYPE_WHITELIST] = 0x4000,
	[EFS_TYPE_NOTIFICATION] = 0x2136,
};

/*
 * The file is held in the kernel heap (CONFIG_HEAP_MEM_POOL_SIZE, shared with the phone
 * link's queues, the lens bus and the hub pages), not the C library's malloc arena: that is
 * what static data and the start-up buffers leave of the RAM, about 7 KB, and storing a
 * whitelist takes a 4 KiB sector buffer from it (flash_settings_write_and_verify()) while
 * the file is still held.
 */
static struct {
	char *buf; /* the file; NULL while no transfer is open */
	uint32_t type;
	uint32_t length;   /* announced at START */
	uint32_t crc;      /* announced at START */
	uint32_t calc;     /* CRC-32C of the bytes received */
	uint32_t received; /* counted beyond length too, so that RESULT_CHECK fails */
	bool armed;        /* SEND_DATA seen: blocks are taken */
} efs;

/* CRC-32C as the app computes it: MSB first, init 0, no final xor ("123456789" -> 0xc052a8c8) */
static uint32_t crc32c_update(uint32_t crc, const uint8_t *data, size_t len)
{
	while (len--) {
		crc ^= (uint32_t)*data++ << 24;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x1edc6f41u : crc << 1;
		}
	}
	return crc;
}

static void efs_close(void)
{
	k_free(efs.buf);
	memset(&efs, 0, sizeof(efs));
}

static void efs_reply(const struct link_msg *req, uint8_t cid, uint8_t status)
{
	uint8_t rsp[2] = {cid, status};

	link_reply(req, rsp, sizeof(rsp));
}

/* the complete file to the notification code: the RESULT_CHECK status */
static uint8_t efs_deliver(void)
{
	int err;

	if (efs.type == EFS_TYPE_NOTIFICATION) {
		ncs_notification_receive(efs.buf, efs.length);
		return EFS_OK;
	}
	err = whitelist_import(efs.buf, efs.length, efs.crc);
	if (err == -EINVAL) {
		/* a file that arrived whole is answered 0 whatever it holds: a G2 stores it and
		 * reads it afterwards, and one it cannot read leaves it with no whitelist, the
		 * one of before included (_efsFileCmdParse 0x459830 deletes the old file at
		 * START; SVC_WhitelistManagerInit 0x4eb788, _parseJsonWhitelistToStruct 0x4ea6a6) */
		G1_LOG_ERR("phone efs: whitelist of %u bytes is none\n", efs.length);
		whitelist_clear();
		return EFS_OK;
	}
	return err ? EFS_IO : EFS_OK;
}

static void handle_file_cmd(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	uint32_t meta[3];
	bool ok;

	if (msg->len < 1) {
		return;
	}
	switch (msg->payload[0]) {
	case EFS_START:
		efs_close();
		if (msg->len < 1 + EFS_META_LEN) {
			efs_reply(msg, EFS_START, EFS_REJECTED);
			return;
		}
		/* fileType, length, CRC-32C; the path is not needed: the type routes */
		memcpy(meta, &msg->payload[1], sizeof(meta));
		if (meta[0] >= ARRAY_SIZE(efs_max_len) || meta[1] > efs_max_len[meta[0]]) {
			G1_LOG_ERR("phone efs: type %u length %u refused\n", meta[0], meta[1]);
			efs_reply(msg, EFS_START, EFS_REJECTED);
			return;
		}
		efs.buf = k_malloc(MAX(meta[1], 1));
		if (efs.buf == NULL) {
			efs_reply(msg, EFS_START, EFS_NO_RESOURCES);
			return;
		}
		efs.type = meta[0];
		efs.length = meta[1];
		efs.crc = meta[2];
		efs_reply(msg, EFS_START, EFS_OK);
		break;
	case EFS_DATA:
		/* the block follows on 0xC5; not answered */
		efs.armed = efs.buf != NULL;
		break;
	case EFS_RESULT_CHECK:
		ok = efs.buf != NULL && efs.received == efs.length && efs.calc == efs.crc;
		efs_reply(msg, EFS_RESULT_CHECK, ok ? efs_deliver() : EFS_CHECK_FAILED);
		efs_close();
		break;
	default:
		break;
	}
}

static void handle_file_data(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	if (!efs.armed) {
		return;
	}
	if (efs.received < efs.length) {
		memcpy(efs.buf + efs.received, msg->payload,
		       MIN(msg->len, efs.length - efs.received));
	}
	efs.calc = crc32c_update(efs.calc, msg->payload, msg->len);
	efs.received += msg->len;
	efs_reply(msg, EFS_DATA, EFS_OK);
}

G2_SERVICE_DEFINE(file_cmd, .sid = SID_FILE_CMD, .handle = handle_file_cmd);
G2_SERVICE_DEFINE(file_data, .sid = SID_FILE_DATA, .handle = handle_file_data);
