/*
 * Phone protocol: device config (0x80, DevCfgDataPackage of the app's dev_config_protocol),
 * the only service the phone sends to both lenses, each on its own link, and the only one
 * accepted before the authentication (services_handle()). Of its commands only the time sync
 * is mirrored to the left lens (services_mirrored()).
 *
 * Every request is {1 commandId, 2 magicRandom, <field> the command's message}; a reply
 * echoes command and magic with the message whose result (eErrorCode, SUCCESS = 0) is left
 * out. What each command does follows the G2 firmware (openCFW pb_service_dev_config.c,
 * pb_service_pair_mgr.c, pb_service_dev_setting.c).
 */
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/ble.h"
#include "comm/g2/service.h"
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

/* the "authenticated" notice: 100 ms after the auth, again after 2 s unless a time sync
 * comes first (PB_RxSecAuth, PB_RxTimeSyncInfo); not before the link is encrypted */
#define AUTH_NOTICE_FIRST_MS 100
#define AUTH_NOTICE_AGAIN_MS 2000
#define AUTH_NOTICE_POLL_MS  100

/* BleConnectParam.setSpeed FAST / SLOW: 15..30 ms or 90..105 ms (1.25 ms units) */
#define CONN_FAST_MIN 12
#define CONN_FAST_MAX 24
#define CONN_SLOW_MIN 72
#define CONN_SLOW_MAX 84
#define CONN_TIMEOUT  800 /* 8 s, as at the connection (ble_conn.c) */

/* uptime at which each notice is due, 0 = none */
static int64_t auth_notice_ms[2];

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

static void cancel_auth_notice(void)
{
	auth_notice_ms[0] = 0;
	auth_notice_ms[1] = 0;
	k_timer_stop(&auth_notice_timer);
}

/* COMMAND_EXCEPTION {1 commandId, 2 result NOT_SUPPORT}: the answer to a command the glasses
 * do not know (APP_PbTxEncodeErrorCode) */
static void reply_not_supported(const struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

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

	switch (cmd) {
	case DEVCFG_AUTH: {
		/* AuthMgr {1 secAuth, 2 phoneType}: the session starts; the phone type selects
		 * the notification lists (notification.c) */
		int64_t now = k_uptime_get();

		link_set_authenticated(true);
		if (pb_find(sub, sub_len, 2, &f)) {
			gs->phone_is_ios = f.varint == DEV_PHONE_IOS;
		}
		/* the app's session is up: the monitor reports the link bound (monitor.c) */
		k_sem_give(&ctx->tx_sem);
		reply_sub(msg, cmd, magic, field, NULL, 0);
		auth_notice_ms[0] = now + AUTH_NOTICE_FIRST_MS;
		auth_notice_ms[1] = now + AUTH_NOTICE_AGAIN_MS;
		k_timer_start(&auth_notice_timer, K_MSEC(AUTH_NOTICE_POLL_MS),
			      K_MSEC(AUTH_NOTICE_POLL_MS));
		break;
	}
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
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	case DEVCFG_UNPAIR:
		/* UnpairInfo {1 dev, 2 ringMac}: there is no ring to forget; for RING_GLASSES
		 * the G2 drops an iPhone's link (not its bond) */
		reply_sub(msg, cmd, magic, field, NULL, 0);
		if (conn != NULL && gs->phone_is_ios &&
		    pb_get_varint(sub, sub_len, 1, 0) == DEV_RING_GLASSES) {
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		break;
	case DEVCFG_ROLE:       /* PipeRoleChange: the right lens is the command lens */
	case DEVCFG_RING_INFO:  /* RingInfo: no ring on these glasses */
	case DEVCFG_DISCONNECT: /* DisconnectInfo: the ring's link, never the phone's */
	case DEVCFG_HEARTBEAT:  /* BaseConnHeartBeat */
	case DEVCFG_AUDIO_CONTROL:
		/* AudControl: accepted, nothing done, as on the G2 */
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	case DEVCFG_TIME_SYNC: {
		/* TimeSync {1 timestamp (UTC s), 2 timezone (int32, quarter hours)}: the clock
		 * shows local time; it cancels a pending repeat of the auth notice */
		uint32_t utc = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		int32_t zone = (int32_t)pb_get_varint(sub, sub_len, 2, 0);

		if (!link_mirrored()) {
			cancel_auth_notice();
		}
		if (utc != 0) {
			set_local_time(utc + zone * 15 * 60);
			services_set_time(utc + zone * 15 * 60);
		}
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	}
	case DEVCFG_FACTORY_RESET:
		/* RestoreFactory: the running app closed, settings, notes, language, the binding
		 * and every bond wiped, then the restart; no reply, as on the G2, which resets
		 * before answering */
		exit_running_task(gs, 0);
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

/* the auth notice once it is due, on an encrypted link; notices due together go out as one */
static void devcfg_tick(struct ble_context *ctx)
{
	int64_t now = k_uptime_get();
	bool due = false;

	if (!link_active()) {
		cancel_auth_notice();
		return;
	}
	if (!link_authenticated() || ctx->security_pending) {
		return;
	}
	for (size_t i = 0; i < ARRAY_SIZE(auth_notice_ms); i++) {
		if (auth_notice_ms[i] != 0 && now >= auth_notice_ms[i]) {
			auth_notice_ms[i] = 0;
			due = true;
		}
	}
	if (due) {
		send_auth_notice();
	}
	if (auth_notice_ms[0] == 0 && auth_notice_ms[1] == 0) {
		k_timer_stop(&auth_notice_timer);
	}
}

G2_SERVICE_DEFINE(device_config, .sid = SID_DEVICE_CONFIG, .handle = handle_device_config,
		  .tick = devcfg_tick);
