/*
 * Android notifications: the JSON the phone app sends for each notification (G2 app: a
 * file of the file service, svc_file.c; G1 app: post_notification_cmd_process()), its
 * parser and the filter in front of the notification store.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"
#include "util/common_utils.h"
#include "system/clock.h"
#include "util/json_scan.h"

/*
 * The notification object, read with json_scan.h. Keys are matched as
 * cJSON_GetObjectItem() did: ASCII case ignored, the first of a name counts, the others
 * are skipped. The root key is "android_notification" (G2 app) or else
 * "ncs_notification" (G1 app); its value must be an object. Its fields, all optional:
 * strings cut to the record's fields at a UTF-8 character (31 bytes, the message 255),
 * a field of another type left empty; msg_id and action numbers, truncated to integers
 * (msg_id a u32, negative ones wrap; action saturated to the int32 range), 0 when not a
 * number. The G2 app's time_s is not used: recv_time is the lens's clock.
 */
enum notif_key {
	NK_APP,
	NK_TITLE,
	NK_SUBTITLE,
	NK_MESSAGE,
	NK_DATE,
	NK_NAME,
	NK_MSG_ID,
	NK_ACTION,
};

static const char *const notif_keys[] = {
	[NK_APP] = "app_identifier", [NK_TITLE] = "title",   [NK_SUBTITLE] = "subtitle",
	[NK_MESSAGE] = "message",    [NK_DATE] = "date",     [NK_NAME] = "display_name",
	[NK_MSG_ID] = "msg_id",      [NK_ACTION] = "action",
};

static const char *const notif_roots[] = {"android_notification", "ncs_notification"};

/* the string field a key fills, NULL for the numbers */
static char *notif_field(struct notif_msg *msg, enum notif_key k, size_t *size)
{
	switch (k) {
	case NK_APP:
		*size = sizeof(msg->app_identifier);
		return msg->app_identifier;
	case NK_TITLE:
		*size = sizeof(msg->title);
		return msg->title;
	case NK_SUBTITLE:
		*size = sizeof(msg->subtitle);
		return msg->subtitle;
	case NK_MESSAGE:
		*size = sizeof(msg->message);
		return msg->message;
	case NK_DATE:
		*size = sizeof(msg->date);
		return msg->date;
	case NK_NAME:
		*size = sizeof(msg->display_name);
		return msg->display_name;
	default:
		*size = 0;
		return NULL;
	}
}

/* the notification object at the cursor (already checked) into the cleared *msg */
static void notif_scan(struct json_scan *s, struct notif_msg *msg)
{
	char key[16];
	unsigned int seen = 0;
	unsigned int k;
	int64_t v;
	char *field;
	size_t size;

	json_enter_object(s);
	while (json_next_key(s, key, sizeof(key))) {
		for (k = 0; k < ARRAY_SIZE(notif_keys); k++) {
			if (!(seen & BIT(k)) && json_key_is(key, notif_keys[k])) {
				break;
			}
		}
		if (k == ARRAY_SIZE(notif_keys)) {
			json_skip(s);
			continue;
		}
		seen |= BIT(k);
		field = notif_field(msg, (enum notif_key)k, &size);
		if (field != NULL) {
			if (json_peek(s) == JSON_STRING) {
				json_get_string(s, field, size);
			} else {
				json_skip(s);
			}
			continue;
		}
		v = 0;
		if (json_peek(s) == JSON_NUMBER) {
			json_get_int(s, &v);
		} else {
			json_skip(s);
		}
		if (k == NK_MSG_ID) {
			msg->uid = (uint32_t)v;
		} else {
			msg->action = (uint32_t)(int32_t)CLAMP(v, INT32_MIN, INT32_MAX);
		}
	}
}

int parse_ncs_notification(const char *json, size_t len, struct notif_msg *msg)
{
	struct json_scan s;
	const char *at[ARRAY_SIZE(notif_roots)] = {NULL};
	char key[24];

	/* the whole text is checked first: a malformed one leaves msg untouched */
	json_scan_init(&s, json, len);
	if (json_enter_object(&s)) {
		while (json_next_key(&s, key, sizeof(key))) {
			for (size_t i = 0; i < ARRAY_SIZE(notif_roots); i++) {
				if (at[i] == NULL && json_key_is(key, notif_roots[i]) &&
				    json_peek(&s) != JSON_NONE) {
					at[i] = s.p;
					break;
				}
			}
			json_skip(&s);
		}
	}
	if (!json_scan_end(&s)) {
		G1_LOG_ERR("notification: %u bytes are not JSON\n", (unsigned int)len);
		return -EINVAL;
	}
	if (at[0] == NULL) {
		at[0] = at[1];
	}
	if (at[0] == NULL || *at[0] != '{') {
		G1_LOG_ERR("notification: no notification object\n");
		return -EINVAL;
	}
	memset(msg, 0, sizeof(*msg));
	json_scan_init(&s, at[0], len - (size_t)(at[0] - json));
	notif_scan(&s, msg);
	if (strcmp(msg->app_identifier, "com.android.phone_incall") == 0) {
		msg->start_show_time = get_date();
	}
	msg->recv_time = get_date();
	dump_ancs("#device-receiver", msg);
	return 0;
}

void ncs_notification_receive(const char *json, size_t len)
{
	/* off the caller's stack: 436 bytes, and the service handlers run on one thread */
	static struct notif_msg msg;
	uint8_t ret;

	/* notifications off: the G2 drops the file before parsing it */
	if (!notification_enabled() || parse_ncs_notification(json, len, &msg) != 0) {
		return;
	}
	if (msg.action < 2) {
		ret = is_on_whitelist_by_identifier(msg.app_identifier);
		if (ret != 2 && ret != 3) {
			/* unlike ANCS, the phone app is not told (the G2 only logs it) */
			G1_LOG_INF("android app %s not on whitelist\n", msg.app_identifier);
			return;
		}
	}
	notification_store(&msg);
}
