/*
 * Notification store / app white list / notification UI / dashboard info
 * - module private types and prototypes.
 */
#ifndef G1_NOTIFY_H_
#define G1_NOTIFY_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include "system/glasses_state.h"

#include "system/logging.h"
#include "util/date.h"

#define MSG_NORMAL_NUM 10   /* g_arrMsgContent[0..9]: shown messages */
#define MSG_TOTAL_NUM  20   /* g_arrMsgContent[10..19]: push queue */

/* notification.c */
void dump_ancs(const char *tag, struct notif_msg *n);
extern struct notif_msg g_arrMsgContent[MSG_TOTAL_NUM];
extern uint8_t msg_array_busy;
void send_whilelist_app_info_wrapper(struct notif_msg *msg);
struct notif_msg *get_push_message_copy(void);
struct notif_msg *get_push_message(void);
void set_msg_sync_state(int idx, uint8_t val);
uint8_t get_msg_sync_state(int idx);
struct notif_msg *find_push_message_by_uid(uint32_t uid);
struct notif_msg *get_message_by_index(int idx);
void clear_all_messages(void);
uint8_t count_messages(void);
uint8_t count_unread_messages(void);
void clear_timeout_message(int force);
void confirm_message(uint32_t uid);
uint8_t push_message(struct notif_msg *msg);
/*
 * A message that reached this lens by itself, as the phone's notification file does on
 * each lens: filed into the shown list at once, without the push queue and its
 * lens-to-lens sync (sync_push_message), which carries what only one lens received.
 */
void notification_store(struct notif_msg *msg);
/* slave: the master signalled to show the newest message (it may not be filed here yet) */
void notification_show_signalled(void);
/*
 * A notification of the ANCS client (ancs.c, the slave lens), its whitelist already
 * checked: queued for the lens-to-lens sync that files it on both lenses.
 */
void notification_from_ancs(struct notif_msg *msg);
/* NOTIFICATION_CTRL notifEnable: the ANCS switch (NOTIFY_EN), persisted as gs->bonded */
bool notification_enabled(void);
/*
 * The phone app's notification settings (NOTIFICATION_CTRL): enable switches the ANCS
 * client and the Android notifications, auto_display opens the notification screen as a
 * message arrives (message_mode), stay_s is how long it stays up (message_stay_time).
 * avoid_disturb keeps a new notification from coming up over a running app. Kept in RAM
 * only, as on a G2: the app sends them in every session; a start begins with all on, 10 s,
 * avoid_disturb off.
 */
void notification_set_control(bool enable, bool auto_display, uint8_t stay_s, bool avoid_disturb);
/* NOTIFICATION_CTRL avoidDisturbEnable */
bool notification_avoid_disturb(void);
uint8_t g_arrMsgContent_count(void);
uint8_t pull_message(struct notif_msg **msg);
uint8_t get_cur_show_msg_idx(void);
void set_cur_message_state(void);
void mark_cur_message_read(void);
/* How many notifications have come since the start (a new one changes it). Any thread. */
uint32_t notification_arrivals(void);
/* The notification shown starts its display time again. */
void notification_restart_shown(void);
uint8_t get_msg_show_state(void);
void expire_cur_message(void);
void set_msg_show_state(uint8_t val);
uint8_t cur_message_show_state(void);
bool is_message_showing(void);
uint8_t parse_message_type(int idx);
void app_list_init(void);

/* ncs_notification.c */
/*
 * The notification JSON of len bytes (no NUL needed) into *msg: 0, or -EINVAL with msg
 * untouched when it is not JSON or holds no notification object.
 */
int parse_ncs_notification(const char *json, size_t len, struct notif_msg *msg);
/*
 * An Android notification file of the phone app (file service type 1,
 * {"android_notification": {...}}, len bytes): while notifications are on, a message whose
 * app passes the whitelist (a removal always does) is stored on this lens.
 */
void ncs_notification_receive(const char *json, size_t len);

#endif /* G1_NOTIFY_H_ */
