/*
 * Notification white list (which phone apps may raise notifications):
 * flash storage, the phone app's whitelist file and look-up.
 * Record layout and limits: whitelist.h.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"
#include "services/storage/storage.h"
#include "services/storage/flash_settings.h"
#include "util/json_scan.h"

static struct app_whitelist g_appWhiteListInfo;
static bool whitelist_off;

static int store_whitelist(void)
{
	int ret;
	uint8_t retry = 3;

	do {
		ret = write_whitelist_to_flash(WHITELIST_FLASH_ADDR,
					       (const uint8_t *)&g_appWhiteListInfo,
					       sizeof(g_appWhiteListInfo));
		if (ret == 0) {
			break;
		}
		k_sleep(K_MSEC(5));
		G1_LOG_ERR("write to flash failed, should retry ! \n");
	} while (--retry);
	G1_LOG_INF("[%s-%d] flash_settings_write_and_verify ret is %d \n", __func__, __LINE__, ret);
	return ret;
}

/* read straight into the record (a copy on the stack would take 5.6 KB of the main thread's,
 * at start-up, when it is deepest); one that does not hold is no whitelist */
static int load_whitelist(void)
{
	int ret = flash_settings_read(WHITELIST_FLASH_ADDR, &g_appWhiteListInfo,
				      sizeof(g_appWhiteListInfo));

	if (ret == 0 && g_appWhiteListInfo.app_count > MAX_WHITE_LIST_APP_NUM) {
		G1_LOG_ERR("whitelist: %d apps in the record\n", g_appWhiteListInfo.app_count);
		ret = -1;
	}
	if (ret) {
		memset(&g_appWhiteListInfo, 0, sizeof(g_appWhiteListInfo));
		return -1;
	}
	return 0;
}

/* raw record (sent to the phone app as is) */
uint8_t *get_app_whitelist_info(void)
{
	return (uint8_t *)&g_appWhiteListInfo;
}

void whitelist_set_disabled(bool disabled)
{
	whitelist_off = disabled;
}

bool whitelist_disabled(void)
{
	return whitelist_off;
}

void whitelist_clear(void)
{
	memset(&g_appWhiteListInfo, 0, sizeof(g_appWhiteListInfo));
	store_whitelist();
}

bool whitelist_file_crc(uint32_t *crc)
{
	*crc = g_appWhiteListInfo.file_crc;
	return g_appWhiteListInfo.file_crc_valid == 1;
}

/*
 * 2: the app's notifications are shown, 1: they are not (the app is not on the list, or
 * its kind is switched off), 3: part of the iOS calendar id (ANCS drops it), 0: bad id.
 */
uint8_t is_on_whitelist_by_identifier(const char *pkg_name)
{
	if (whitelist_off) {
		return 2;
	}
	if (pkg_name == NULL) {
		G1_LOG_ERR("[%s-%d] pkg_name is NULL !\n", __func__, __LINE__);
		return 0;
	}
	if (strlen(pkg_name) >= 40) {
		G1_LOG_ERR("[%s-%d] pkg_name length is too long !\n", __func__, __LINE__);
		return 0;
	}
	G1_LOG_INF("pkg_name is %s \n", pkg_name);
	/* the Even apps' own notifications pass whatever the list holds (G2 firmware,
	 * SVC_IsOnWhitelistByIdentifier) */
	if (strncmp("com.even.sg", pkg_name, 11) == 0 ||
	    strncmp("com.even.g1", pkg_name, 11) == 0) {
		return 2;
	}
	if (strncmp("com.apple.mobilephone", pkg_name, 21) == 0 ||
	    strncmp("com.apple.mobilephone_missed", pkg_name, 28) == 0 ||
	    strncmp("com.android.phone_incall", pkg_name, 24) == 0 ||
	    strncmp("com.android.phone_missed", pkg_name, 24) == 0) {
		if (g_appWhiteListInfo.call_enable) {
			G1_LOG_INF("whitelist type call is enable ! \n");
			return 2;
		}
		G1_LOG_INF("whitelist type call is disable ! \n");
		return 1;
	}
	if (strncmp("com.apple.MobileSMS", pkg_name, 19) == 0 ||
	    strncmp("com.android.even_sms", pkg_name, 20) == 0) {
		if (g_appWhiteListInfo.msg_enable) {
			G1_LOG_INF("whitelist type message is enable ! \n");
			return 2;
		}
		G1_LOG_INF("whitelist type message is disable ! \n");
		return 1;
	}
	if (strncmp("com.apple.mobilecal", pkg_name, 19) == 0 ||
	    strncmp("com.android.even_calendar", pkg_name, 25) == 0) {
		if (g_appWhiteListInfo.calendar_enable) {
			G1_LOG_INF("whitelist type calendar is enable ! \n");
			return 2;
		}
		G1_LOG_INF("whitelist type calendar is disable ! \n");
		return 1;
	}
	if (strncmp("com.apple.mobilemail", pkg_name, 20) == 0) {
		if (g_appWhiteListInfo.ios_mail_enable) {
			G1_LOG_INF("whitelist type mail is enable ! \n");
			return 2;
		}
		G1_LOG_INF("whitelist type mail is disable ! \n");
		return 1;
	}
	G1_LOG_INF("appcounts is %d \n", g_appWhiteListInfo.app_count);
	if (g_appWhiteListInfo.app_enable && g_appWhiteListInfo.app_count) {
		for (uint8_t i = 0; i < g_appWhiteListInfo.app_count; i++) {
			const char *id = g_appWhiteListInfo.list[i].id;

			G1_LOG_INF("g_appWhiteListInfo.listAppInfo[%d].id is %s \n", i, id);
			if (strncmp(id, pkg_name, strlen(id)) == 0) {
				return 2;
			}
		}
	}
	if (strstr("com.apple.mobilecal", pkg_name)) {
		return 3;
	}
	return 1;
}

int whitelist_import(const char *json, size_t len, uint32_t crc)
{
	if (!parse_app_white_list_json(json, len)) {
		return -EINVAL;
	}
	g_appWhiteListInfo.file_crc_valid = 1;
	g_appWhiteListInfo.file_crc = crc;
	G1_LOG_INF("whitelist: %u apps, file CRC-32C 0x%08x\n", g_appWhiteListInfo.app_count, crc);
	/* each lens keeps its own copy; an unchanged record is not written again */
	return store_whitelist() ? -EIO : 0;
}

/*
 * The whitelist file, read with json_scan.h. Keys are matched as cJSON_GetObjectItem()
 * did: ASCII case ignored, the first of a name counts, the others are skipped.
 *   {"call_enable":b, "msg_enable":b, "calendar_enable":b, "ios_mail_enable":b,
 *    "app":{"enable":b, "list":[{"id":s, "name":s}, ...]}}
 * Every key shown is required, in any order, among any others; a flag is set when its
 * value is true (any other value clears it). A list that is not an array holds no app.
 * Of the list's first MAX_WHITE_LIST_APP_NUM elements, the objects with a string "id" and
 * a string "name" become the apps, in order, cut to the record's fields (39 and 15 bytes)
 * at a UTF-8 character; the other elements, and every element after those, are read and
 * dropped.
 */
enum wl_key {
	WL_CALL,
	WL_MSG,
	WL_CALENDAR,
	WL_MAIL,
	WL_APP,
	WL_APP_ENABLE,
	WL_APP_LIST,
	WL_KEY_COUNT
};

static const char *const wl_root_keys[] = {
	[WL_CALL] = "call_enable",     [WL_MSG] = "msg_enable", [WL_CALENDAR] = "calendar_enable",
	[WL_MAIL] = "ios_mail_enable", [WL_APP] = "app",
};

/* one element of the list into *app (NULL: read only); true if it is an app */
static bool wl_scan_app(struct json_scan *s, struct app_info *app)
{
	char key[8];
	bool seen_id = false;
	bool seen_name = false;
	bool id = false;
	bool name = false;

	if (json_peek(s) != JSON_OBJECT) {
		json_skip(s);
		return false;
	}
	json_enter_object(s);
	while (json_next_key(s, key, sizeof(key))) {
		if (!seen_id && json_key_is(key, "id")) {
			seen_id = true;
			if (json_peek(s) == JSON_STRING) {
				id = json_get_string(s, app ? app->id : NULL,
						     app ? sizeof(app->id) : 0);
				continue;
			}
		} else if (!seen_name && json_key_is(key, "name")) {
			seen_name = true;
			if (json_peek(s) == JSON_STRING) {
				name = json_get_string(s, app ? app->name : NULL,
						       app ? sizeof(app->name) : 0);
				continue;
			}
		}
		json_skip(s);
	}
	return id && name;
}

static void wl_scan_list(struct json_scan *s, struct app_whitelist *wl)
{
	unsigned int index = 0;
	uint8_t n = 0;

	if (json_peek(s) != JSON_ARRAY) {
		json_skip(s);
		return;
	}
	json_enter_array(s);
	while (json_next_element(s)) {
		if (index++ >= MAX_WHITE_LIST_APP_NUM) {
			json_skip(s);
		} else if (wl_scan_app(s, wl ? &wl->list[n] : NULL)) {
			n++;
		} else if (wl) {
			memset(&wl->list[n], 0, sizeof(wl->list[n]));
		}
	}
	if (wl) {
		wl->app_count = n;
	}
}

/* the value of "app": the keys of it that were there */
static unsigned int wl_scan_app_object(struct json_scan *s, struct app_whitelist *wl)
{
	char key[8];
	unsigned int seen = 0;

	if (json_peek(s) != JSON_OBJECT) {
		json_skip(s);
		return 0;
	}
	json_enter_object(s);
	while (json_next_key(s, key, sizeof(key))) {
		if (!(seen & BIT(WL_APP_ENABLE)) && json_key_is(key, "enable")) {
			seen |= BIT(WL_APP_ENABLE);
			if (wl) {
				wl->app_enable = json_peek(s) == JSON_TRUE;
			}
		} else if (!(seen & BIT(WL_APP_LIST)) && json_key_is(key, "list")) {
			seen |= BIT(WL_APP_LIST);
			wl_scan_list(s, wl);
			continue;
		}
		json_skip(s);
	}
	return seen;
}

/* the whitelist file into *wl (NULL: read only); true if it is one */
static bool wl_scan(const char *json, size_t len, struct app_whitelist *wl)
{
	struct json_scan s;
	char key[16];
	unsigned int seen = 0;
	bool on;
	int k;

	json_scan_init(&s, json, len);
	if (!json_enter_object(&s)) {
		return false;
	}
	while (json_next_key(&s, key, sizeof(key))) {
		for (k = 0; k < (int)ARRAY_SIZE(wl_root_keys); k++) {
			if (!(seen & BIT(k)) && json_key_is(key, wl_root_keys[k])) {
				break;
			}
		}
		if (k == (int)ARRAY_SIZE(wl_root_keys)) {
			json_skip(&s);
			continue;
		}
		seen |= BIT(k);
		if (k == WL_APP) {
			seen |= wl_scan_app_object(&s, wl);
			continue;
		}
		on = json_peek(&s) == JSON_TRUE;
		if (wl) {
			switch (k) {
			case WL_CALL:
				wl->call_enable = on;
				break;
			case WL_MSG:
				wl->msg_enable = on;
				break;
			case WL_CALENDAR:
				wl->calendar_enable = on;
				break;
			default:
				wl->ios_mail_enable = on;
				break;
			}
		}
		json_skip(&s);
	}
	return json_scan_end(&s) && seen == BIT_MASK(WL_KEY_COUNT);
}

int parse_app_white_list_json(const char *json, size_t len)
{
	if (!wl_scan(json, len, NULL)) {
		G1_LOG_ERR("whitelist: %u bytes are no whitelist\n", (unsigned int)len);
		return 0;
	}
	/* a whitelist: the new record replaces the previous one */
	memset(&g_appWhiteListInfo, 0, sizeof(g_appWhiteListInfo));
	(void)wl_scan(json, len, &g_appWhiteListInfo);
	return 1;
}

void load_app_white_list_from_flash(void)
{
	memset(&g_appWhiteListInfo, 0, sizeof(g_appWhiteListInfo));
	load_whitelist();
}
