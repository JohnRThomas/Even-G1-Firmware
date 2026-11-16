/*
 * Notification store: messages received from the phone (ANCS / NCS) and the
 * g_arrMsgContent bookkeeping.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"
#include "ui/screen_task.h"
#include "ui/display_thread.h"
#include "system/clock.h"
#include "services/power/charger_box.h"
#include "services/storage/file_storage.h"
#include "comm/ble/ancs.h"
#include "comm/g2/svc_notification.h"

static char ios_mail_list[10][32] = {
	"com.apple.mail",      "com.google.Gmail",         "com.microsoft.Office.Outlook",
	"com.yahoo.Aerogram",  "ch.protonmail.protonmail", "com.easilydo.mail",
	"Mailroom.Canary-iOS", "com.fastmail.FastMail",    "com.apple.samsung",
};
static char android_mail_list[10][32] = {
	"com.google.mail",
	"com.google.android.gm",
	"com.microsoft.office.outlook",
	"com.yahoo.mobile.client.android.", /* truncated to 32 */
	"ch.protonmail.android",
	"com.easilydo.mail",
	"io.canarymail.android",
	"com.fastmail.app",
	"com.samsung.android.email.provid", /* truncated to 32 */
};
static char ios_calendar_list[4][32] = {
	"com.apple.mobilecal",
	"com.cron.calendar",
	"com.google.calendar",
};
static char android_calendar_list[5][32] = {
	"com.android.even_calendar",
	"com.google.android.calendar",
	"com.samsung.android.calendar",
	"com.cron.calendar",
};

struct notif_msg g_arrMsgContent[MSG_TOTAL_NUM];
uint8_t msg_array_busy; /* g_arrMsgContent is being rewritten */

static struct notif_msg push_msg_copy;

static uint8_t g_msg_num_push;
static uint8_t g_curShowMsgIdx;
static uint8_t msg_show_state;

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

static void normal_g_arrMsgContent(void)
{
	for (int i = 0; i < MSG_NORMAL_NUM; i++) {
		G1_LOG_INF("normal g_arrMsgContent[%d].uidTail is %d %d recvTime %d\n", i,
			   g_arrMsgContent[i].uid, g_arrMsgContent[i].start_show_time,
			   g_arrMsgContent[i].recv_time);
	}
}

static void push_g_arrMsgContent(void)
{
	for (int i = MSG_NORMAL_NUM; i < MSG_TOTAL_NUM; i++) {
		G1_LOG_INF("PUSH: g_arrMsgContent[%d].uidTail is %d push %d \n", i,
			   g_arrMsgContent[i].uid, g_arrMsgContent[i].recv_time);
	}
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

uint8_t get_msg_sync_state(int idx)
{
	return get_message_by_index(idx)->sync_state;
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

/* The message shown, NULL when none is: g_curShowMsgIdx is 0xff while the list is empty */
static struct notif_msg *shown_message(void)
{
	return g_curShowMsgIdx < MSG_NORMAL_NUM ? &g_arrMsgContent[g_curShowMsgIdx] : NULL;
}

void clear_all_messages(void)
{
	msg_array_busy = 1;
	for (int i = 0; i < MSG_TOTAL_NUM; i++) {
		memset(&g_arrMsgContent[i], 0, sizeof(g_arrMsgContent[i]));
	}
	g_msg_num_push = MSG_NORMAL_NUM;
	g_curShowMsgIdx = 0;
	get_dashboard_state()->unread_msg_num = 0;
	normal_g_arrMsgContent();
	push_g_arrMsgContent();
	msg_array_busy = 0;
}

static uint8_t find_last_read_message(void)
{
	int i;

	for (i = MSG_NORMAL_NUM - 1; i >= 0; i--) {
		if (g_arrMsgContent[i].read) {
			g_curShowMsgIdx = i;
			return i;
		}
	}
	g_curShowMsgIdx = 0;
	return 0xff;
}

uint8_t count_messages(void)
{
	uint8_t i;

	for (i = 0; i < MSG_NORMAL_NUM; i++) {
		if (g_arrMsgContent[i].app_identifier[0] == 0) {
			break;
		}
	}
	return i;
}

uint8_t count_unread_messages(void)
{
	uint8_t unread = 0;
	uint8_t last = 0;
	uint8_t count;

	for (count = 0; count < MSG_NORMAL_NUM; count++) {
		if (g_arrMsgContent[count].app_identifier[0] == 0) {
			break;
		}
		if (g_arrMsgContent[count].read) {
			unread++;
			last = count;
		}
	}
	if (unread != 0) {
		g_curShowMsgIdx = last;
	} else if (count != 0) {
		g_curShowMsgIdx = 0;
	} else {
		g_curShowMsgIdx = 0xff;
	}
	return count - unread;
}

/*
 * Drop the shown messages whose display time is over (every read one when
 * force is set) and move the following messages down into the freed slots.
 */
void clear_timeout_message(int force)
{
	int i = 0;
	int offset = 0;
	bool has_msg = false;

	msg_array_busy = 1;
	while (i != MSG_NORMAL_NUM) {
		struct notif_msg *m = &g_arrMsgContent[i];
		uint32_t recv = m->recv_time;
		uint32_t show = m->start_show_time;
		int j;

		if (recv != 0) {
			has_msg = true;
		} else if (has_msg && offset == 0) {
			offset = 1;
		}
		if (show != 0) {
			bool expired;

			if (m->read) {
				expired = force ||
					  get_date() >
						  m->start_show_time +
							  get_dashboard_state()->message_stay_time;
			} else {
				expired = recv != 0 && get_date() > m->start_show_time + 5;
			}
			if (expired) {
				memset(m, 0, sizeof(*m));
				offset++;
			}
		}
		j = i + offset;
		if (j > MSG_NORMAL_NUM - 1) {
			break;
		}
		if (m->recv_time != 0 || offset == 0) {
			i++;
		} else if (g_arrMsgContent[j].app_identifier[0]) {
			memcpy(m, &g_arrMsgContent[j], sizeof(struct notif_msg));
			memset(&g_arrMsgContent[j], 0, sizeof(struct notif_msg));
			G1_LOG_ERR("######clear_timeout_message copy data from %d to  i %d\n", j,
				   i);
			/* slot i is checked again: the moved message may be due as well */
		} else {
			offset++;
		}
	}
	get_dashboard_state()->unread_msg_num = count_unread_messages();
	msg_array_busy = 0;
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
 * Files msg into the shown list g_arrMsgContent[0..9] by its action: 0 a new message
 * (appended; a full list drops its oldest), 1 an update, 2 a removal (by uid). Called
 * with msg_array_busy set.
 */
static void file_message(const struct notif_msg *msg)
{
	struct notif_msg *m;
	int count;
	int i;

	if (get_dashboard_state()->dashboard_mode != 4) {
		clear_timeout_message(0);
	}
	count = count_messages();
	if (msg->action == 0) {
		if (count == MSG_NORMAL_NUM) {
			for (int j = 0; j < MSG_NORMAL_NUM - 1; j++) {
				memcpy(&g_arrMsgContent[j], &g_arrMsgContent[j + 1],
				       sizeof(struct notif_msg));
				g_arrMsgContent[j].pos = j;
			}
			count = MSG_NORMAL_NUM - 1;
		}
		m = &g_arrMsgContent[count];
		memcpy(m, msg, sizeof(*m));
		m->pos = count;
		if (m->recv_time == 0) {
			m->recv_time = get_date();
		}
		m->busy = 1;
		if (m->start_show_time != 0) {
			m->start_show_time = get_date();
		}
	} else if (msg->action == 2) {
		if (count) {
			bool found = false;

			for (i = 0; i < count; i++) {
				if (g_arrMsgContent[i].uid == msg->uid || found) {
					memcpy(&g_arrMsgContent[i], &g_arrMsgContent[i + 1],
					       sizeof(struct notif_msg));
					found = true;
					g_arrMsgContent[i].pos = i;
				}
			}
			if (found) {
				memset(&g_arrMsgContent[count - 1], 0, sizeof(struct notif_msg));
			}
		}
	} else if (msg->action == 1 && count) {
		for (i = 0; i < count; i++) {
			if (g_arrMsgContent[i].uid == msg->uid) {
				memcpy(&g_arrMsgContent[i], msg, sizeof(struct notif_msg));
				break;
			}
		}
	}
}

/*
 * After a message was filed: the unread count and, for a new message, what the screen
 * task acts on. An open notification screen is redrawn; otherwise, while auto display is
 * on (message_mode, the app's autoDispEnable), the new-message state makes the idle
 * screen or the dashboard open the notification screen. With auto display off the
 * message only waits unread: nothing comes up (the G2 starts its notification app only
 * while "notification display enable" is set). Called with msg_array_busy set.
 */
static void message_filed(uint32_t action)
{
	struct GlassesState *gs = get_dashboard_state();

	if (gs->dashboard_mode != 4) {
		clear_timeout_message(0);
	} else {
		gs->unread_msg_num = count_unread_messages();
	}
	if (action == 0) {
		uint8_t unread = find_last_read_message();

		if (gs->dashboard_mode == 4) {
			if (unread != 0xff) {
				set_msg_timeout_flag();
			}
		} else if (gs->message_mode && is_in_box() != 1 &&
			   (gs->dashboard_mode == 0 || gs->dashboard_mode == 6) &&
			   cur_message_show_state() != 1) {
			msg_show_state = 1;
		}
	}
	if (!msg_busy) {
		normal_g_arrMsgContent();
		push_g_arrMsgContent();
	}
}

/*
 * The head of the push queue (a message one lens received and sent to the other in two
 * halves, sync_push_message) is confirmed by both lenses: each files it.
 */
void confirm_message(uint32_t uid)
{
	struct notif_msg *pending = &g_arrMsgContent[MSG_NORMAL_NUM];
	uint32_t action = pending->action;
	bool duplicate;
	int i;

	if (pending->app_identifier[0] == 0 || pending->uid != uid || pending->sync_state != 4) {
		return;
	}
	msg_array_busy = 1;
	duplicate = get_dashboard_state()->is_master == 1 && action == 0 &&
		    message_uid_exists(MSG_NORMAL_NUM, uid);
	if (duplicate) {
		G1_LOG_ERR("add found same message, uidtail %d\n", uid);
	} else {
		file_message(pending);
	}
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
	if (!duplicate) {
		message_filed(action);
	}
	msg_array_busy = 0;
}

/*
 * Slave: the master's signal to show the new message (esb_slave.c, message signal 1) can
 * overtake the mirrored message itself. The screen it opened then has nothing to show: the
 * signal is remembered for SHOW_WAIT_MS and the message shown when it is filed.
 */
#define SHOW_WAIT_MS 2000
static int64_t show_waiting_ms;

void notification_show_signalled(void)
{
	struct notif_msg *m = shown_message();

	show_waiting_ms = m && m->read ? 0 : k_uptime_get();
}

/* notifications that came, ever (notification_arrivals()) */
static atomic_t arrivals;

void notification_store(struct notif_msg *msg)
{
	msg_array_busy = 1;
	if (msg->action == 0 && message_uid_exists(MSG_NORMAL_NUM, msg->uid)) {
		G1_LOG_ERR("add found same message, uidtail %d\n", msg->uid);
	} else {
		/* nothing to confirm with the other lens (process_for_message_show waits for 4) */
		msg->sync_state = 4;
		if (msg->action == 0) {
			atomic_inc(&arrivals);
		}
		file_message(msg);
		message_filed(msg->action);
		if (msg->action == 0 && show_waiting_ms != 0 &&
		    k_uptime_get() - show_waiting_ms < SHOW_WAIT_MS) {
			mark_cur_message_read();
			set_msg_timeout_flag();
			display_reflash_screen(4);
		}
		show_waiting_ms = 0;
	}
	msg_array_busy = 0;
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


uint32_t notification_arrivals(void)
{
	return (uint32_t)atomic_get(&arrivals);
}

void notification_restart_shown(void)
{
	struct notif_msg *m = shown_message();

	if (m && m->recv_time != 0) {
		m->start_show_time = get_date();
	}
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
	msg->read = 0;
	if (msg->action == 0) {
		atomic_inc(&arrivals);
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

uint8_t g_arrMsgContent_count(void)
{
	uint8_t num = get_dashboard_state()->unread_msg_num;

	if (num != 0 && num <= MSG_NORMAL_NUM) {
		int idx = num - 1;

		if (g_arrMsgContent[idx].start_show_time != 0) {
			clear_timeout_message(1);
			if (idx == 0) {
				g_curShowMsgIdx = 0;
			} else {
				g_curShowMsgIdx = num - 2;
			}
			G1_LOG_INF("[csh_debug_msg]msg_count_dec unread_msg_num is %d \n", idx);
			get_dashboard_state()->unread_msg_num = count_unread_messages();
		}
	}
	return get_dashboard_state()->unread_msg_num;
}

uint8_t pull_message(struct notif_msg **msg)
{
	if (msg == NULL) {
		G1_LOG_ERR("[%s-%d] message is NULL \n\n", __FUNCTION__, __LINE__);
		return MSG_NORMAL_NUM;
	}
	if (get_dashboard_state()->unread_msg_num > MSG_NORMAL_NUM) {
		G1_LOG_ERR(
			"exception handle, GLOBAL->master_sync_pkg.panel_data_pkg.unread_msg_num is %d \n",
			get_dashboard_state()->unread_msg_num);
		return MSG_NORMAL_NUM;
	}
	if (g_curShowMsgIdx >= MSG_NORMAL_NUM) {
		return MSG_NORMAL_NUM;
	}
	*msg = &g_arrMsgContent[g_curShowMsgIdx];
	G1_LOG_INF("[csh_debug_msg]g_curShowMsgIdx is %d \n", g_curShowMsgIdx);
	return g_curShowMsgIdx;
}

uint8_t get_cur_show_msg_idx(void)
{
	return g_curShowMsgIdx;
}

void set_cur_message_state(void)
{
	struct notif_msg *m = shown_message();

	if (m) {
		m->state = 1;
	}
}

void mark_cur_message_read(void)
{
	struct notif_msg *m = shown_message();

	if (m && m->recv_time != 0 && !m->read) {
		uint8_t idx;

		get_dashboard_state()->unread_msg_num = count_unread_messages();
		idx = 0;
		if (get_dashboard_state()->unread_msg_num) {
			idx = get_dashboard_state()->unread_msg_num - 1;
		}
		g_curShowMsgIdx = idx;
		g_arrMsgContent[idx].start_show_time = get_date();
		g_arrMsgContent[g_curShowMsgIdx].read = 1;
		get_dashboard_state()->unread_msg_num = count_unread_messages();
	}
	normal_g_arrMsgContent();
}

uint8_t get_msg_show_state(void)
{
	return msg_show_state;
}

void expire_cur_message(void)
{
	struct notif_msg *m = shown_message();

	if (m && m->start_show_time != 0) {
		m->start_show_time -= get_dashboard_state()->message_stay_time;
	}
}

void set_msg_show_state(uint8_t val)
{
	msg_show_state = val;
	if (val == 0) {
		expire_cur_message();
	}
}

uint8_t cur_message_show_state(void)
{
	struct notif_msg *m;
	uint8_t ret;

	if (get_dashboard_state()->message_mode && get_dashboard_state()->is_master == 1) {
		set_date(get_dashboard_state()->dashboard_ts->ts);
	}
	m = shown_message();
	if (!m) {
		return 0;
	}
	ret = m->read;
	if (ret) {
		ret = 0;
		if (m->start_show_time != 0) {
			if (get_date() > m->start_show_time +
						 get_dashboard_state()->message_stay_time) {
				ret = 2;
			} else {
				ret = 1;
			}
		}
	}
	if (m->start_show_time > get_date()) {
		ret = 3;
	}
	return ret;
}

static uint8_t latest_message_show_state(void)
{
	uint8_t ret = 0;

	if (g_arrMsgContent[get_dashboard_state()->unread_msg_num - 1].recv_time != 0) {
		if (get_date() >
		    g_arrMsgContent[get_dashboard_state()->unread_msg_num - 1].recv_time +
			    get_dashboard_state()->message_stay_time) {
			ret = 2;
		} else {
			ret = 1;
		}
	}
	return ret;
}

bool is_message_showing(void)
{
	if (count_messages() == 0) {
		return false;
	}
	if (msg_show_state == 5 && cur_message_show_state() == 1) {
		return true;
	}
	if (msg_show_state == 3) {
		return latest_message_show_state() == 1;
	}
	return false;
}

uint8_t parse_message_type(int idx)
{
	const char *id = get_message_by_index(idx)->app_identifier;
	char (*list)[32];
	uint8_t len;

	if (strncmp("com.android.phone_missed", id, 24) == 0 ||
	    strncmp("com.apple.mobilephone_missed", id, 28) == 0) {
		return 1;
	}
	if (strncmp("com.android.phone_incall", id, 24) == 0 ||
	    strncmp("com.apple.mobilephone", id, 21) == 0) {
		return 2;
	}
	if (strncmp("com.apple.MobileSMS", id, 19) == 0 ||
	    strncmp("com.android.even_sms", id, 20) == 0) {
		return 0;
	}
	for (list = get_dashboard_state()->phone_is_ios ? ios_mail_list : android_mail_list;
	     (*list)[0] != 0; list++) {
		len = strlen(*list);
		if (len > 31) {
			len = 31;
		}
		if (strncmp(*list, id, len) == 0) {
			return 3;
		}
	}
	for (list = get_dashboard_state()->phone_is_ios ? ios_calendar_list : android_calendar_list;
	     (*list)[0] != 0; list++) {
		len = strlen(*list);
		if (len > 31) {
			len = 31;
		}
		if (strncmp(*list, id, len) == 0) {
			return 4;
		}
	}
	return 5;
}

void app_list_init(void)
{
	g_msg_num_push = MSG_NORMAL_NUM;
	g_curShowMsgIdx = 0;
	msg_show_state = 0;
	expire_cur_message();
	memset(g_arrMsgContent, 0, sizeof(g_arrMsgContent));
	load_app_white_list_from_flash();
}

void dump_ancs(const char *tag, struct notif_msg *n)
{
	G1_LOG_INF("app_identifier:(%s)\n", n->app_identifier);
	G1_LOG_INF("message:(%s)\n", n->message);
	G1_LOG_INF("uid :(%d)\n", n->uid);
}
