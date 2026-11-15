/*
 * The watchface layout file on the external flash (watchface_store.h).
 *
 * It lives in the part of the settings area that nothing else uses (0x1350c0..0x13e000 is
 * blank on a G1: the settings records end at 0x135000, the language record is at 0x13e000):
 *   0x136000            header {magic, length, CRC-32 of the bytes}, one sector
 *   0x137000..0x13c000  the bytes, five sectors
 * A write erases the header first and writes it last, so that a file cut short by a reset
 * is no file. The sectors are written through flash_settings_write_and_verify(), a sector
 * at a time, as the other records are.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include "services/storage/flash_settings.h"
#include "services/storage/storage.h"
#include "services/storage/watchface_store.h"

#define WF_HDR_ADDR  0x136000
#define WF_DATA_ADDR 0x137000
#define WF_MAGIC     0x314c4657 /* "WFL1" */

BUILD_ASSERT(WF_DATA_ADDR + ROUND_UP(WATCHFACE_FILE_MAX, EXT_FLASH_SECTOR_SIZE) <= 0x13e000);

struct wf_header {
	uint32_t magic;
	uint32_t len;
	uint32_t crc;
};

int watchface_store_read(uint32_t offset, void *buf, size_t len)
{
	return flash_settings_read(WF_DATA_ADDR + offset, buf, len) ? -EIO : 0;
}

int watchface_store_find(uint32_t *len, uint32_t *crc)
{
	struct wf_header hdr;
	uint8_t buf[128];
	uint32_t sum = 0;

	if (flash_settings_read(WF_HDR_ADDR, &hdr, sizeof(hdr))) {
		return -EIO;
	}
	if (hdr.magic != WF_MAGIC || hdr.len == 0 || hdr.len > WATCHFACE_FILE_MAX) {
		return -ENOENT;
	}
	for (uint32_t at = 0; at < hdr.len; at += sizeof(buf)) {
		size_t n = MIN(sizeof(buf), hdr.len - at);

		if (watchface_store_read(at, buf, n)) {
			return -EIO;
		}
		sum = crc32_ieee_update(sum, buf, n);
	}
	if (sum != hdr.crc) {
		return -ENOENT;
	}
	*len = hdr.len;
	*crc = hdr.crc;
	return 0;
}

void watchface_store_erase(void)
{
	struct GlassesState *gs = get_dashboard_state();

	if (gs->flash_erase != NULL) {
		gs->flash_erase(gs, WF_HDR_ADDR, EXT_FLASH_SECTOR_SIZE);
	}
}

int watchface_store_write(const uint8_t *data, uint32_t len)
{
	struct wf_header hdr = {WF_MAGIC, len, crc32_ieee(data, len)};

	if (len == 0 || len > WATCHFACE_FILE_MAX) {
		return -EINVAL;
	}
	watchface_store_erase();
	for (uint32_t at = 0; at < len; at += EXT_FLASH_SECTOR_SIZE) {
		if (flash_settings_write_and_verify(WF_DATA_ADDR + at, &data[at],
						    MIN(EXT_FLASH_SECTOR_SIZE, len - at))) {
			return -EIO;
		}
	}
	return flash_settings_write_and_verify(WF_HDR_ADDR, &hdr, sizeof(hdr)) ? -EIO : 0;
}
