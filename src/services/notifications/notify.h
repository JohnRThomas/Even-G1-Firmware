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
extern uint8_t msg_array_busy;
void send_whilelist_app_info_wrapper(struct notif_msg *msg);

/* the queue of the lens-to-lens sync (comm/esb) */
struct notif_msg *get_push_message_copy(void);
struct notif_msg *get_push_message(void);
void set_msg_sync_state(int idx, uint8_t val);
struct notif_msg *find_push_message_by_uid(uint32_t uid);
struct notif_msg *get_message_by_index(int idx);
void confirm_message(uint32_t uid);
uint8_t push_message(struct notif_msg *msg);

/* Forgets every notification, kept and queued (the phone was unbound). */
void clear_all_messages(void);
/*
 * How many notifications the glasses keep (a G2's SVC_ANCC_GetNotifCount 0x4a5558): the
 * settings service's unreadMessageCount and the dashboard's count. A kept notification
 * counts until it is clicked away or the phone takes it back; the left lens answers with the
 * right lens's count.
 */
uint8_t count_messages(void);
uint8_t count_unread_messages(void);
/* Copies the index-th kept notification, 0 the newest, to *out; false: there is none. */
bool notification_get(uint8_t index, struct notif_msg *out);
/* Takes the kept notification that is *shown (a notification_get() copy) out: its card was
 * clicked away. Right lens. */
void notification_remove(const struct notif_msg *shown);
/*
 * A message that reached this lens by itself, as the phone's notification file does on
 * each lens: filed at once, without the push queue and its lens-to-lens sync
 * (sync_push_message), which carries what only one lens received.
 */
void notification_store(struct notif_msg *msg);
/*
 * A notification of the ANCS client (ancs.c, the slave lens), its whitelist already
 * checked: queued for the lens-to-lens sync that files it on both lenses.
 */
void notification_from_ancs(struct notif_msg *msg);
/* NOTIFICATION_CTRL notifEnable: the ANCS switch (NOTIFY_EN), persisted as gs->bonded */
bool notification_enabled(void);
/*
 * The phone app's notification settings (NOTIFICATION_CTRL): enable switches the ANCS
 * client and the Android notifications, auto_display opens the notification page as a
 * message arrives (message_mode), stay_s is how long it stays up (message_stay_time).
 * avoid_disturb keeps a new notification from coming up over a running app. Kept in RAM
 * only, as on a G2: the app sends them in every session; a start begins with all on, 10 s,
 * avoid_disturb off.
 */
void notification_set_control(bool enable, bool auto_display, uint8_t stay_s, bool avoid_disturb);
/* NOTIFICATION_CTRL avoidDisturbEnable */
bool notification_avoid_disturb(void);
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
