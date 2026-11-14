/* Notification white list (whitelist.c): record layout, limits and functions */
#ifndef G1_WHITELIST_H_
#define G1_WHITELIST_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include "system/glasses_state.h"

#define WHITELIST_FLASH_ADDR   0x131000
#define MAX_WHITE_LIST_APP_NUM 100
#define MAX_WHITE_LIST_BUF_LEN (sizeof(struct app_whitelist) + 1)

struct app_info {
	char id[40];
	char name[16];
};

struct app_whitelist {
	uint8_t call_enable: 1;
	uint8_t msg_enable: 1;
	uint8_t ios_mail_enable: 1;
	uint8_t calendar_enable: 1;
	uint8_t app_enable: 1;
	uint8_t app_count;
	struct app_info list[MAX_WHITE_LIST_APP_NUM];
	/* CRC-32C of the whitelist file the record was parsed from, valid when file_crc_valid
	 * is 1 (a record written by older firmware has 0 there) */
	uint8_t file_crc_valid;
	uint32_t file_crc;
};

/* whitelist.c */
/* The phone app's whitelist file (file service type 0, {"call_enable":..,"app":{..}}, len
 * bytes, no NUL needed): the record is replaced and stored with the file's CRC-32C.
 * Returns 0; -EINVAL when the file is no whitelist (not JSON, or a key missing: the record
 * is left as it was); -EIO when the new record could not be written to flash. */
int whitelist_import(const char *json, size_t len, uint32_t crc);
/* CRC-32C of the whitelist file the record came from; false when there is none */
bool whitelist_file_crc(uint32_t *crc);
/* NOTIFICATION_WHITELIST_CTRL whitelistDisable: while set, every app passes */
void whitelist_set_disabled(bool disabled);
bool whitelist_disabled(void);
/* The whitelist file of len bytes into the record (whitelist.c has the format): 1, or 0
 * with the record untouched when it is no whitelist. */
int parse_app_white_list_json(const char *json, size_t len);
int is_the_same_whitelist_app(const char *json);
uint8_t *get_app_whitelist_info(void); /* BLE whitelist buffer */
uint8_t is_on_whitelist_by_identifier(const char *pkg_name);
void put_whitelist_app_from_app(struct ble_context *ctx, uint8_t *hdr, const uint8_t *data,
				uint16_t len, uint8_t *rsp);
void get_whitelist_app_from_device(struct ble_context *ctx, uint8_t *rsp);
void load_app_white_list_from_flash(void);

#endif /* G1_WHITELIST_H_ */
