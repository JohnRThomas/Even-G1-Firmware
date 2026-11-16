/*
 * Phone protocol: device config (0x80, DevCfgDataPackage of the app's dev_config_protocol),
 * the only service the phone sends to both lenses, each on its own link. Its AUTH opens the
 * session (the pushes of the glasses wait for it; requests do not). A command sent with flag
 * bit 5 runs on both lenses (services_mirrored()), as on a G2.
 *
 * Every request is {1 commandId, 2 magicRandom, <field> the command's message}; a reply
 * echoes command and magic with the message whose result (eErrorCode, SUCCESS = 0) is left
 * out. What each command does follows the G2 firmware 2.3.0.24
 * (APP_PbRxDevCfgFrameDataProcess 0x4e70d0 and the PB_Rx functions it calls). The left lens
 * of a G2 answers AUTH, RING_CONNECT_INFO and HEARTBEAT only: every other reply goes through
 * Thread_MsgPbTxByBle (0x47ef04), which sends nothing there ("left can't send pb").
 */
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/ble.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/service.h"
#include "main.h"
#include "services/notifications/whitelist.h"
#include "services/storage/settings_records.h"
#include "services/tasks/tasks.h"
#include "system/clock.h"
#include "system/system_state.h"

/* eDevCfgCommandId */
enum devcfg_cmd {
	DEVCFG_AUTH = 4,
	DEVCFG_ROLE = 5,
	DEVCFG_RING_INFO = 6,
	DEVCFG_BLE_PARAM = 7,
	DEVCFG_DISCONNECT = 8,
	DEVCFG_UNPAIR = 9,
	DEVCFG_EXCEPTION = 10,
	DEVCFG_SET_INFO = 11,
	DEVCFG_GET_INFO = 12,
	DEVCFG_FACTORY_RESET = 13,
	DEVCFG_HEARTBEAT = 14,
	DEVCFG_QUICK_RESTART = 15,
	DEVCFG_TIME_SYNC = 128,
	DEVCFG_AUDIO_CONTROL = 129,
};

/* eDevice */
#define DEV_RING_GLASSES 2
#define DEV_PHONE_IOS    3

/* the "authenticated" notice follows the later of the AUTH and the link's encryption: after
 * the AUTH at these times, after the encryption at those (PB_RxSecAuth 0x4d3cc8, _bleCommProcMsg
 * 0x4cb57c DM_SEC_ENCRYPT_IND); a time sync cancels what is still to come (PB_RxTimeSyncInfo
 * 0x560c96) */
static const uint16_t notice_after_auth[] = {100, 2000};
static const uint16_t notice_after_encryption[] = {200, 1000, 2000};

/* BleConnectParam.setSpeed FAST / SLOW: 15..30 ms or 90..105 ms (1.25 ms units) */
#define CONN_FAST_MIN 12
#define CONN_FAST_MAX 24
#define CONN_SLOW_MIN 72
#define CONN_SLOW_MAX 84
#define CONN_TIMEOUT  800 /* 8 s, as at the connection (ble_conn.c) */

static struct {
	uint32_t link;   /* the connection the state is of (its connected_time) */
	bool met;        /* the AUTH or the encryption, whichever came first on this link */
	bool encrypted;  /* the link was seen encrypted */
	int64_t due[3];  /* uptime at which each pending notice is due, 0 = none */
} an;

static void auth_notice_kick(struct k_timer *timer)
{
	link_kick();
}

static K_TIMER_DEFINE(auth_notice_timer, auth_notice_kick, NULL);

/* which field of the package carries each command's message: 3..14 for 4..15, 128, 129 */
static uint32_t devcfg_field(uint32_t cmd)
{
	return cmd >= DEVCFG_AUTH && cmd <= DEVCFG_QUICK_RESTART ? cmd - 1 : cmd;
}

/* {1:4, 2:own counter, 3:{1 secAuth=1}} with the notify flag */
static void send_auth_notice(void)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, DEVCFG_AUTH, link_next_seq());
	mark = pb_sub_begin(&w, 3);
	pb_put_varint(&w, 1, 1);
	pb_sub_end(&w, mark);
	link_notify(SID_DEVICE_CONFIG, w.buf, w.len);
}

/* wakes the work thread for the next notice due */
static void auth_notice_arm(void)
{
	int64_t now = k_uptime_get();
	int64_t next = 0;

	for (size_t i = 0; i < ARRAY_SIZE(an.due); i++) {
		if (an.due[i] != 0 && (next == 0 || an.due[i] < next)) {
			next = an.due[i];
		}
	}
	if (next == 0) {
		k_timer_stop(&auth_notice_timer);
	} else {
		k_timer_start(&auth_notice_timer, K_MSEC(MAX(next - now, 1)), K_NO_WAIT);
	}
}

/* the notices of before are dropped, new ones come `after_ms` from now */
static void schedule_auth_notices(const uint16_t *after_ms, size_t n)
{
	int64_t now = k_uptime_get();

	for (size_t i = 0; i < ARRAY_SIZE(an.due); i++) {
		an.due[i] = i < n ? now + after_ms[i] : 0;
	}
	auth_notice_arm();
}

static void cancel_auth_notice(void)
{
	schedule_auth_notices(NULL, 0);
}

/* Follows the phone link: a new connection starts over, and the link's encryption is one of
 * the two things the notice waits for. */
static void auth_follow_link(struct ble_context *ctx)
{
	bool connected = get_current_conn() != NULL;
	bool encrypted = connected && !ctx->security_pending;

	if (!connected || ctx->connected_time != an.link) {
		cancel_auth_notice();
		an.met = false;
		an.encrypted = false;
		an.link = ctx->connected_time;
	}
	if (encrypted && !an.encrypted) {
		if (an.met) {
			schedule_auth_notices(notice_after_encryption,
					      ARRAY_SIZE(notice_after_encryption));
		}
		an.met = true;
	}
	an.encrypted = encrypted;
}

/* a reply of the kind the left lens of a G2 does not send */
static void reply_right(const struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	if (is_master() == 1) {
		reply_sub(msg, cmd, magic, devcfg_field(cmd), NULL, 0);
	}
}

/* COMMAND_EXCEPTION {1 commandId, 2 result NOT_SUPPORT}: the answer to a command the glasses
 * do not know (APP_PbTxEncodeErrorCode) */
static void reply_not_supported(const struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

	if (is_master() != 1) {
		return;
	}
	reply_begin(&w, DEVCFG_EXCEPTION, magic);
	mark = pb_sub_begin(&w, devcfg_field(DEVCFG_EXCEPTION));
	pb_put_varint(&w, 1, cmd);
	pb_put_varint(&w, 2, RESULT_NOT_SUPPORT);
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

static void handle_device_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic)
{
	struct GlassesState *gs = get_dashboard_state();
	uint32_t field = devcfg_field(cmd);
	uint32_t sub_len;
	const uint8_t *sub = pb_get_bytes(msg->payload, msg->len, field, &sub_len);
	struct bt_conn *conn = get_current_conn();
	struct pb_field f;

	/* the G2's own message keeps the command in 8 bits and the magic in 16 (descriptor
	 * 0x7aca40): a larger one fails its decode, and a message that does not decode is
	 * not answered */
	if (pb_get_varint(msg->payload, msg->len, 1, 0) > UINT8_MAX ||
	    pb_get_varint(msg->payload, msg->len, 2, 0) > UINT16_MAX) {
		G1_LOG_WRN("phone devcfg: command or magic out of range\n");
		return;
	}
	switch (cmd) {
	case DEVCFG_AUTH:
		/* AuthMgr {1 secAuth, 2 phoneType}: the session starts; the phone type selects
		 * the notification lists (notification.c). Every AUTH of a link is answered,
		 * and noticed once the link is encrypted too. */
		auth_follow_link(ctx);
		link_set_authenticated(true);
		if (pb_find(sub, sub_len, 2, &f)) {
			gs->phone_is_ios = f.varint == DEV_PHONE_IOS;
		}
		/* the app's session is up: the monitor reports the link bound (monitor.c) */
		k_sem_give(&ctx->tx_sem);
		reply_sub(msg, cmd, magic, field, NULL, 0);
		if (an.met) {
			schedule_auth_notices(notice_after_auth, ARRAY_SIZE(notice_after_auth));
		}
		an.met = true;
		break;
	case DEVCFG_BLE_PARAM:
		/* BleConnectParam {3 setSpeed}: FAST asks the phone for a short interval, SLOW
		 * for a long one */
		if (conn != NULL) {
			bool fast = pb_get_varint(sub, sub_len, 3, 0) != 0;

			bt_conn_le_param_update(
				conn, fast ? BT_LE_CONN_PARAM(CONN_FAST_MIN, CONN_FAST_MAX, 0,
							      CONN_TIMEOUT)
					   : BT_LE_CONN_PARAM(CONN_SLOW_MIN, CONN_SLOW_MAX, 0,
							      CONN_TIMEOUT));
		}
		reply_right(msg, cmd, magic);
		break;
	case DEVCFG_UNPAIR:
		/* UnpairInfo {1 dev, 2 ringMac}: there is no ring to forget. For RING_GLASSES
		 * the lens forgets the phone when this link closes (PB_RxUnpairInfo 0x4d5440
		 * sets the flag, the close event 0x472590 deletes the bond), and closes an
		 * iPhone's link itself. */
		reply_right(msg, cmd, magic);
		if (pb_get_varint(sub, sub_len, 1, 0) == DEV_RING_GLASSES) {
			ble_forget_phone_at_disconnect();
			if (conn != NULL && gs->phone_is_ios) {
				bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			}
		}
		break;
	case DEVCFG_RING_INFO: /* RingInfo: no ring on these glasses */
	case DEVCFG_HEARTBEAT: /* BaseConnHeartBeat */
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	case DEVCFG_ROLE:       /* PipeRoleChange: the right lens is the command lens */
	case DEVCFG_DISCONNECT: /* DisconnectInfo: the ring's link, never the phone's */
	case DEVCFG_AUDIO_CONTROL:
		/* AudControl: accepted, nothing done, as on the G2 */
		reply_right(msg, cmd, magic);
		break;
	case DEVCFG_TIME_SYNC: {
		/* TimeSync {1 timestamp (UTC s), 2 timezone (quarter hours)}: the clock shows
		 * local time; it cancels a pending repeat of the auth notice. The G2 keeps
		 * the zone in a signed byte and the time in 32 bits: a value outside fails
		 * its decode (no reply, nothing done). */
		uint64_t utc = pb_get_varint(sub, sub_len, 1, 0);
		int32_t zone = (int32_t)pb_get_varint(sub, sub_len, 2, 0);

		if (utc > UINT32_MAX || zone < INT8_MIN || zone > INT8_MAX) {
			G1_LOG_WRN("phone devcfg: time or zone out of range\n");
			break;
		}
		/* on each lens that runs it, as on a G2 */
		cancel_auth_notice();
		/* the dashboard's widgets show UTC time stamps in this zone */
		dashboard_set_zone((int8_t)zone);
		if (utc != 0) {
			set_local_time((uint32_t)utc + zone * 15 * 60);
		}
		reply_right(msg, cmd, magic);
		break;
	}
	case DEVCFG_FACTORY_RESET:
		/* RestoreFactory (PB_RxRestoreFactory 0x56047c): the running app closed,
		 * settings, notes, language, the notification whitelist, the binding and every
		 * bond wiped, then the restart; no reply, as on the G2, which resets before
		 * answering. Unbound, the lens shows its onboarding again (the G2 marks its
		 * onboarding pending). */
		exit_running_task(gs, 0);
		whitelist_clear();
		reset_all_usr_data(gs, 1);
		break;
	case DEVCFG_QUICK_RESTART:
		/* restart at once, bonds and settings kept; no reply */
		system_reboot_delayed();
		break;
	case DEVCFG_EXCEPTION: /* the phone's report of an error: logged by the G2 */
	case DEVCFG_SET_INFO:  /* no handler on the G2 */
	case DEVCFG_GET_INFO:
		G1_LOG_INF("phone devcfg: cmd %u not answered\n", cmd);
		break;
	default:
		reply_not_supported(msg, cmd, magic);
		break;
	}
}

/* the auth notices that are due; the G2 sends each one on its own */
static void devcfg_tick(struct ble_context *ctx)
{
	int64_t now = k_uptime_get();

	auth_follow_link(ctx);
	for (size_t i = 0; i < ARRAY_SIZE(an.due); i++) {
		if (an.due[i] != 0 && now >= an.due[i]) {
			an.due[i] = 0;
			send_auth_notice();
		}
	}
	auth_notice_arm();
}

G2_SERVICE_DEFINE(device_config, .sid = SID_DEVICE_CONFIG, .handle = handle_device_config,
		  .tick = devcfg_tick);
