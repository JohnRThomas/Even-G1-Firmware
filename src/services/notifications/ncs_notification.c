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

/* cut a UTF-8 sequence left incomplete at the end of s */
static void utf8_drop_partial_tail(char *s)
{
	size_t len = strlen(s);
	size_t lead = len;
	size_t need;

	while (lead > 0 && ((uint8_t)s[lead - 1] & 0xc0) == 0x80) {
		lead--;
	}
	if (lead == 0 || ((uint8_t)s[lead - 1] & 0xc0) != 0xc0) {
		return;
	}
	lead--;
	if (((uint8_t)s[lead] & 0xf0) == 0xf0) {
		need = 4;
	} else if (((uint8_t)s[lead] & 0xe0) == 0xe0) {
		need = 3;
	} else {
		need = 2;
	}
	if (len - lead < need) {
		s[lead] = 0;
	}
}

/*
 * returns 0, or -EINVAL with msg untouched when json holds no notification object: the
 * G2 app's root key is "android_notification", the G1 app's "ncs_notification"; the
 * fields are the same (the G2 app's time_s is not used: recv_time is the lens's clock)
 */
int parse_ncs_notification(char *json, struct notif_msg *msg)
{
	cJSON *root;
	cJSON *ncs;
	cJSON *app_identifier;
	cJSON *title;
	cJSON *subtitle;
	cJSON *message;
	cJSON *date;
	cJSON *display_name;
	cJSON *msg_id;
	cJSON *action;

	root = cJSON_Parse(json);
	if (root == NULL) {
		G1_LOG_ERR("error root JSON NODE!\n");
		return -EINVAL;
	}
	ncs = cJSON_GetObjectItem(root, "android_notification");
	if (ncs == NULL) {
		ncs = cJSON_GetObjectItem(root, "ncs_notification");
	}
	if (ncs == NULL) {
		G1_LOG_ERR("NOT FOUND NCS JSON NODE!\n");
		cJSON_Delete(root);
		return -EINVAL;
	}
	app_identifier = cJSON_GetObjectItem(ncs, "app_identifier");
	title = cJSON_GetObjectItem(ncs, "title");
	subtitle = cJSON_GetObjectItem(ncs, "subtitle");
	message = cJSON_GetObjectItem(ncs, "message");
	date = cJSON_GetObjectItem(ncs, "date");
	display_name = cJSON_GetObjectItem(ncs, "display_name");
	msg_id = cJSON_GetObjectItem(ncs, "msg_id");
	action = cJSON_GetObjectItem(ncs, "action");

	memset(msg, 0, sizeof(*msg));
	if (cJSON_IsString(app_identifier)) {
		strncpy(msg->app_identifier, app_identifier->valuestring, 31);
		if (strcmp(app_identifier->valuestring, "com.android.phone_incall") == 0) {
			msg->start_show_time = get_date();
		}
	}
	if (cJSON_IsString(title)) {
		strncpy(msg->title, title->valuestring, 31);
		utf8_drop_partial_tail(msg->title);
	}
	if (cJSON_IsString(message)) {
		strncpy(msg->message, message->valuestring, 255);
	}
	if (cJSON_IsString(subtitle)) {
		strncpy(msg->subtitle, subtitle->valuestring, 31);
	}
	if (cJSON_IsString(date)) {
		strncpy(msg->date, date->valuestring, sizeof(msg->date) - 1);
	}
	if (cJSON_IsString(display_name)) {
		strncpy(msg->display_name, display_name->valuestring, 31);
	}
	if (msg_id) {
		/* u32 id (negative ones wrap); valueint saturates at INT_MAX */
		msg->uid = (uint32_t)(int64_t)msg_id->valuedouble;
	}
	if (action) {
		msg->action = action->valueint;
	}
	msg->recv_time = get_date();
	cJSON_Delete(root);
	dump_ancs("#device-receiver", msg);
	return 0;
}

void ncs_notification_receive(char *json)
{
	/* off the caller's stack: 436 bytes, and the service handlers run on one thread */
	static struct notif_msg msg;
	uint8_t ret;

	/* notifications off: the G2 drops the file before parsing it */
	if (!notification_enabled() || parse_ncs_notification(json, &msg) != 0) {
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
