/*
 * Phone protocol: the G2 update engine (ota_transmit: 0xC0 commands, 0xC1 data;
 * ota export: 0xC2 commands, 0xC3 data). Payloads are raw, [subcommand, ...];
 * answers are [subcommand, status] on the request's id.
 *   0xC0 00                     OTA_TRANSMIT_START -> {0, 0}
 *   0xC0 01 + 128-byte header   OTA_TRANSMIT_INFORMATION -> {1, 0}, or {1, 1} for a
 *                               header of another length or a main firmware file
 *                               component not stored as OTA_FIRMWARE_PATH
 *   0xC0 02                     OTA_TRANSMIT_FILE: blocks follow, no answer
 *   0xC1 block                  -> {2, 0}; {2, 6} without an accepted header or past
 *                               the announced length
 *   0xC0 03                     OTA_TRANSMIT_RESULT_CHECK -> {3, 7}
 *   0xC2 00 + path              export START -> {0, 3}: no such file
 * This firmware is updated through the MCUmgr SMP DFU service and never installs a
 * G2 update package: the blocks are acknowledged and counted into a CRC-32C, and
 * nothing is written. The result check therefore always fails, as a G2 answers a
 * CRC mismatch ({3, 7}; its success is {3, 8} followed by {4, 9} and a restart),
 * and the app reports a failed update. The glasses keep no update files, so the
 * export finds none.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/g2/service.h"
#include "comm/g2/efs_export.h"

enum ota_cid {
	OTA_START = 0,
	OTA_INFORMATION = 1,
	OTA_FILE = 2,
	OTA_RESULT_CHECK = 3,
};

/* status bytes of the engine's answers */
enum ota_status {
	OTA_OK = 0,
	OTA_HEADER_ERROR = 1,
	OTA_NO_FILE = 3,
	OTA_BLOCK_ERROR = 6,
	OTA_CHECK_FAILED = 7,
};

#define OTA_TYPE_FIRMWARE 0 /* eOTATransmitType_GLASSES_FIRMWARE */
#define OTA_STORAGE_FILE  3
#define OTA_FIRMWARE_PATH "ota/s200_firmware_ota.bin"

/* the 128-byte component header of an EVENOTA package */
struct ota_header {
	uint32_t encrypted;
	uint32_t start_addr;
	uint32_t length;
	uint32_t crc; /* CRC-32C of the component's data */
	uint32_t reserved[4];
	uint32_t version;
	uint32_t type;    /* eOTATransmitType */
	uint32_t storage; /* 0 MRAM, 1 external flash, 3 file */
	uint32_t image_id;
	char path[80];
};
BUILD_ASSERT(sizeof(struct ota_header) == 128);

static struct {
	uint32_t length;
	uint32_t crc;
	uint32_t received;
	uint32_t calc;
	bool header; /* INFORMATION accepted */
	bool file;   /* OTA_TRANSMIT_FILE: blocks are taken */
} ota;

static void ota_reply(const struct link_msg *msg, uint8_t cid, uint8_t status)
{
	uint8_t rsp[2] = {cid, status};

	link_reply(msg, rsp, sizeof(rsp));
}

static uint8_t ota_information(const struct link_msg *msg)
{
	struct ota_header h;

	ota.header = false;
	ota.received = 0;
	ota.calc = 0;
	if (msg->len != 1 + sizeof(h)) {
		return OTA_HEADER_ERROR;
	}
	memcpy(&h, &msg->payload[1], sizeof(h));
	if (h.type == OTA_TYPE_FIRMWARE && h.storage == OTA_STORAGE_FILE &&
	    strncmp(h.path, OTA_FIRMWARE_PATH, sizeof(OTA_FIRMWARE_PATH) - 1) != 0) {
		return OTA_HEADER_ERROR;
	}
	ota.length = h.length;
	ota.crc = h.crc;
	ota.header = true;
	return OTA_OK;
}

static void handle_ota_cmd(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	uint8_t cid;

	if (msg->len < 1) {
		return;
	}
	cid = msg->payload[0];
	/* from the START on the glasses count as updating (ble_link.c); a failed result check
	 * does not end that, as on a G2 */
	link_update_traffic(cid == OTA_START);
	switch (cid) {
	case OTA_START:
		memset(&ota, 0, sizeof(ota));
		ota_reply(msg, cid, OTA_OK);
		break;
	case OTA_INFORMATION:
		ota_reply(msg, cid, ota_information(msg));
		break;
	case OTA_FILE:
		ota.file = true;
		break;
	case OTA_RESULT_CHECK:
		G1_LOG_WRN("phone ota: %u/%u bytes, crc %08x/%08x: G2 images are not installed\n",
			   ota.received, ota.length, ota.calc, ota.crc);
		ota_reply(msg, cid, OTA_CHECK_FAILED);
		memset(&ota, 0, sizeof(ota));
		break;
	default:
		break;
	}
}

static void handle_ota_data(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	link_update_traffic(false);
	if (!ota.file) {
		return;
	}
	if (!ota.header || msg->len > ota.length - ota.received) {
		ota_reply(msg, OTA_FILE, OTA_BLOCK_ERROR);
		return;
	}
	ota.calc = efs_crc32c(ota.calc, msg->payload, msg->len);
	ota.received += msg->len;
	ota_reply(msg, OTA_FILE, OTA_OK);
}

static void handle_ota_export(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	/* START: no such file; with no export running the other subcommands do nothing */
	if (msg->len >= 1 && msg->payload[0] == 0) {
		ota_reply(msg, 0, OTA_NO_FILE);
	}
}

G2_SERVICE_DEFINE(ota_cmd, .sid = SID_OTA_CMD, .handle = handle_ota_cmd);
G2_SERVICE_DEFINE(ota_data, .sid = SID_OTA_DATA, .handle = handle_ota_data);
G2_SERVICE_DEFINE(ota_export_cmd, .sid = SID_OTA_EXPORT_CMD, .handle = handle_ota_export);
G2_SERVICE_DEFINE(ota_export_data, .sid = SID_OTA_EXPORT_DATA, .handle = handle_ota_export);
