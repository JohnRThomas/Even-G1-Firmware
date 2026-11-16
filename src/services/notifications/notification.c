/*
 * Notification store, as a G2's (SVC_ANCC_AddNotification 0x4a571a, _FindNotification
 * 0x4a5612, _RemoveNotification 0x4a58ae): the right lens keeps up to MSG_NORMAL_NUM
 * notifications, the oldest first; an eleventh drops the oldest. One stays until the wearer
 * clicks it away on its card, the phone takes it back (action 2) or the list is cleared:
 * being shown does not remove it. The right lens's list is the one that is shown
 * (ui/screens/ui_notification.c, a hub page, on both lenses) and counted; the left lens
 * files what reaches it too, which is what its ANCS client's updates and removals are
 * checked against (push_message()), and answers with the right lens's count.
 *
 * Behind the kept ones the array holds the queue of the lens-to-lens sync
 * (comm/esb/esb_tx.c, sync_push_message): what one lens alone received (the ANCS client's
 * notifications) goes to the other in two halves and is filed when both have confirmed it.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"
#include "main.h"
#include "system/clock.h"
#include "services/storage/file_storage.h"
#include "comm/ble/ancs.h"
#include "comm/g2/svc_notification.h"
#include "ui/screens/ui_notification.h"

/* [0 .. kept - 1]: the kept notifications; [MSG_NORMAL_NUM ..]: the sync queue */
static struct notif_msg g_arrMsgContent[MSG_TOTAL_NUM];
uint8_t msg_array_busy; /* the sync queue is being rewritten (comm/esb/esb_rx.c waits) */

static struct notif_msg push_msg_copy;

static uint8_t g_msg_num_push;
static uint8_t kept;
/* guards the kept notifications: the phone link's and the lens bus's threads file them,
 * the page (system work queue) and the settings service read them */
static K_MUTEX_DEFINE(kept_lock);

/* tells the phone app about an app the whitelist blocked, except the kinds the whitelist
 * switches as a whole (calls, messages, mail, calendar) */
void send_whilelist_app_info_wrapper(struct notif_msg *msg)
{
	if (msg == NULL) {
		return;
	}
	const char *special[] = {
		"com.android.phone_missed",  "com.android.phone_incall",
		"com.apple.mobilephone",     "com.apple.mobilephone_missed",
		"com.apple.MobileSMS",       "com.android.even_sms",
		"com.apple.mobilemail",      "com.apple.mobilecal",
		"com.android.even_calendar",
	};
	uint8_t i;

	for (i = 0; i < 9; i++) {
		if (strncmp(special[i], msg->app_identifier, strlen(special[i])) == 0) {
			G1_LOG_INF("[%s-%d] special package nane:%s,need not send to app !\n",
				   __func__, __LINE__, msg->app_identifier);
			return;
		}
	}
	notification_report_not_whitelisted(msg->app_identifier, msg->display_name);
}

struct notif_msg *get_push_message_copy(void)
{
	struct notif_msg *m = &g_arrMsgContent[MSG_NORMAL_NUM];

	if (m->app_identifier[0] == 0) {
		return NULL;
	}
	if (m->busy != 0) {
		return NULL;
	}
	if (m->sync_state > 3) {
		return NULL;
	}
	m->pos = 10;
	memcpy(&push_msg_copy, m, sizeof(push_msg_copy));
	return &push_msg_copy;
}

struct notif_msg *get_push_message(void)
{
	struct notif_msg *m = &g_arrMsgContent[MSG_NORMAL_NUM];

	if (m->app_identifier[0] == 0) {
		return NULL;
	}
	if (m->busy != 0) {
		return NULL;
	}
	if (m->sync_state > 3) {
		return NULL;
	}
	m->pos = 10;
	return m;
}

void set_msg_sync_state(int idx, uint8_t val)
{
	if (idx >= 0 && idx < MSG_TOTAL_NUM) {
		g_arrMsgContent[idx].sync_state = val;
	}
}

struct notif_msg *find_push_message_by_uid(uint32_t uid)
{
	for (int i = MSG_NORMAL_NUM; i < MSG_TOTAL_NUM; i++) {
		if (g_arrMsgContent[i].app_identifier[0] && g_arrMsgContent[i].busy == 0 &&
		    g_arrMsgContent[i].uid == uid) {
			return &g_arrMsgContent[i];
		}
	}
	return NULL;
}

/* A slot of the array; idx out of range (0xff: no message shown) gives an empty message
 * instead of memory past the array. */
struct notif_msg *get_message_by_index(int idx)
{
	static struct notif_msg none;

	if (idx < 0 || idx >= MSG_TOTAL_NUM) {
		memset(&none, 0, sizeof(none));
		return &none;
	}
	return &g_arrMsgContent[idx];
}

void clear_all_messages(void)
{
	k_mutex_lock(&kept_lock, K_FOREVER);
	msg_array_busy = 1;
	memset(g_arrMsgContent, 0, sizeof(g_arrMsgContent));
	g_msg_num_push = MSG_NORMAL_NUM;
	kept = 0;
	msg_array_busy = 0;
	k_mutex_unlock(&kept_lock);
	notification_page_changed(false);
}

uint8_t count_messages(void)
{
	/* the left lens shows the right lens's count, which every sync packet brings */
	return is_master() == 1 ? kept : get_dashboard_state()->unread_msg_num;
}

uint8_t count_unread_messages(void)
{
	return count_messages();
}

bool notification_get(uint8_t index, struct notif_msg *out)
{
	bool found;

	k_mutex_lock(&kept_lock, K_FOREVER);
	found = index < kept;
	if (found) {
		/* SVC_ANCC_FindNotification(count - index - 1): the newest is the last */
		*out = g_arrMsgContent[kept - 1 - index];
	}
	k_mutex_unlock(&kept_lock);
	return found;
}

/* takes slot i out of the kept ones (kept_lock held) */
static void drop_kept(int i)
{
	memmove(&g_arrMsgContent[i], &g_arrMsgContent[i + 1],
		(kept - 1 - i) * sizeof(struct notif_msg));
	kept--;
	memset(&g_arrMsgContent[kept], 0, sizeof(struct notif_msg));
}

/* slot of the kept notification with this uid, -1: none (kept_lock held) */
static int find_kept(uint32_t uid)
{
	for (int i = 0; i < kept; i++) {
		if (g_arrMsgContent[i].uid == uid) {
			return i;
		}
	}
	return -1;
}

void notification_remove(const struct notif_msg *shown)
{
	k_mutex_lock(&kept_lock, K_FOREVER);
	for (int i = kept - 1; i >= 0; i--) {
		if (memcmp(&g_arrMsgContent[i], shown, sizeof(*shown)) == 0) {
			drop_kept(i);
			break;
		}
	}
	get_dashboard_state()->unread_msg_num = kept;
	k_mutex_unlock(&kept_lock);
}

static int message_uid_exists(uint32_t num, uint32_t uid)
{
	for (uint32_t i = 0; i < num; i++) {
		if (g_arrMsgContent[i].app_identifier[0] && g_arrMsgContent[i].uid == uid) {
			return 1;
		}
	}
	return 0;
}

/*
 * Files msg among the kept ones by its action: 0 a new notification (appended; a full list
 * drops its oldest), 1 an update, 2 a removal (both by uid), and tells the page (a G2's
 * SVC_ANCC_NotificationMsgTreat 0x4a59e8 after its AddNotification). unique: a new one whose
 * uid is kept already is left out.
 */
static void file_message(const struct notif_msg *msg, bool unique)
{
	uint32_t action = msg->action;
	bool changed = true;
	int i;

	k_mutex_lock(&kept_lock, K_FOREVER);
	i = find_kept(msg->uid);
	if (action == 0 ? unique && i >= 0 : i < 0) {
		G1_LOG_ERR("notification %u: action %u, %s\n", msg->uid, action,
			   i >= 0 ? "kept already" : "not kept");
		changed = false;
	} else if (action == 0) {
		if (kept == MSG_NORMAL_NUM) {
			drop_kept(0);
		}
		g_arrMsgContent[kept++] = *msg;
	} else if (action == 2) {
		drop_kept(i);
	} else {
		g_arrMsgContent[i] = *msg;
	}
	if (is_master() == 1) {
		/* the count the settings service reports and the dashboard shows; the left
		 * lens is brought it */
		get_dashboard_state()->unread_msg_num = kept;
	}
	k_mutex_unlock(&kept_lock);
	if (changed) {
		notification_page_changed(action == 0);
	}
}

/*
 * The head of the push queue (a message one lens received and sent to the other in two
 * halves, sync_push_message) is confirmed by both lenses: each files it.
 */
void confirm_message(uint32_t uid)
{
	struct notif_msg *pending = &g_arrMsgContent[MSG_NORMAL_NUM];
	int i;

	if (pending->app_identifier[0] == 0 || pending->uid != uid || pending->sync_state != 4) {
		return;
	}
	msg_array_busy = 1;
	/* an ANCS uid names one notification */
	file_message(pending, true);
	memset(pending, 0, sizeof(*pending));

	for (i = MSG_NORMAL_NUM; i < g_msg_num_push; i++) {
		if (g_arrMsgContent[i + 1].app_identifier[0] == 0) {
			break;
		}
		memcpy(&g_arrMsgContent[i], &g_arrMsgContent[i + 1], sizeof(struct notif_msg));
		g_arrMsgContent[i].pos = i;
		g_arrMsgContent[i].sync_state = 0;
	}
	if (g_msg_num_push > MSG_NORMAL_NUM) {
		g_msg_num_push--;
	}
	memset(&g_arrMsgContent[g_msg_num_push], 0, sizeof(struct notif_msg));
	msg_array_busy = 0;
}

void notification_store(struct notif_msg *msg)
{
	/* a G2 adds every notification file (0x49e280 -> 0x4a59e8), also one whose msg_id it
	 * keeps already: the phone posts a changed notification under its id again */
	file_message(msg, false);
}

void notification_from_ancs(struct notif_msg *msg)
{
	push_message(msg);
}

/*
 * The app's notification settings live in RAM only, as on a G2 (0x200044d4: notif_enable,
 * auto_disp_enable, disp_time, avoid_disturb_enable): every start begins with notifications
 * on, shown at once, for 10 s, over whatever is displayed; the app sends its own on every
 * connection (NOTIFICATION_CTRL).
 */
static bool notif_on = true;
static bool avoid_disturb_on;

bool notification_enabled(void)
{
	return notif_on;
}

bool notification_avoid_disturb(void)
{
	return avoid_disturb_on;
}

void notification_set_control(bool enable, bool auto_display, uint8_t stay_s, bool avoid_disturb)
{
	struct GlassesState *gs = get_dashboard_state();

	notif_on = enable;
	avoid_disturb_on = avoid_disturb;
	set_ancs_enable(enable);
	gs->message_mode = auto_display;
	gs->message_stay_time = stay_s;
}

uint8_t push_message(struct notif_msg *msg)
{
	uint8_t pos;

	if (msg == NULL) {
		G1_LOG_ERR("[%s-%d] message is NULL \n", __FUNCTION__, __LINE__);
		return 0;
	}
	if (msg->action == 0) {
		if (message_uid_exists(MSG_TOTAL_NUM, msg->uid)) {
			G1_LOG_ERR("slave add found same message, uidtail %d\n", msg->uid);
			return 0;
		}
	} else {
		if (!message_uid_exists(MSG_TOTAL_NUM, msg->uid)) {
			G1_LOG_ERR("can not found same message, uidtail %d\n", msg->uid);
			return 0;
		}
	}
	pos = g_msg_num_push;
	if (pos < MSG_TOTAL_NUM) {
		msg->busy = 0;
		msg->sync_state = 0;
		msg->pos = pos;
		memcpy(&g_arrMsgContent[pos], msg, sizeof(*msg));
		G1_LOG_ERR("update pos to %d, uidtail %d message->startShowTime %d action %d\n",
			   pos, msg->uid, msg->start_show_time, msg->action);
		g_msg_num_push++;
	} else {
		G1_LOG_ERR("update pos to %d, uidtail %d message->startShowTime %d\n",
			   MSG_TOTAL_NUM - 1, msg->uid, msg->start_show_time);
		for (int i = MSG_NORMAL_NUM; i < MSG_TOTAL_NUM - 1; i++) {
			if (g_arrMsgContent[i].sync_state == 0) {
				memcpy(&g_arrMsgContent[i], &g_arrMsgContent[i + 1], sizeof(*msg));
				g_arrMsgContent[i].pos = i;
				if (g_arrMsgContent[i].busy == 0) {
					msg->sync_state = 0;
				}
			}
		}
		memcpy(&g_arrMsgContent[MSG_TOTAL_NUM - 1], msg, sizeof(*msg));
		g_arrMsgContent[MSG_TOTAL_NUM - 1].pos = MSG_TOTAL_NUM - 1;
		g_arrMsgContent[MSG_TOTAL_NUM - 1].sync_state = 0;
		g_arrMsgContent[MSG_TOTAL_NUM - 1].busy = 0;
		g_msg_num_push = MSG_TOTAL_NUM;
	}
	G1_LOG_INF("[csh_debug_msg]push_message g_msg_num_push is %d \n", g_msg_num_push);
	return g_msg_num_push;
}

void app_list_init(void)
{
	g_msg_num_push = MSG_NORMAL_NUM;
	kept = 0;
	memset(g_arrMsgContent, 0, sizeof(g_arrMsgContent));
	load_app_white_list_from_flash();
}

void dump_ancs(const char *tag, struct notif_msg *n)
{
	G1_LOG_INF("app_identifier:(%s)\n", n->app_identifier);
	G1_LOG_INF("message:(%s)\n", n->message);
	G1_LOG_INF("uid :(%d)\n", n->uid);
}
