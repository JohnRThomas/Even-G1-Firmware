/*
 * Phone protocol: logger (0x0F, logger_Cmd_list), the app's view of the glasses'
 * log. This firmware's log is its console output (printk, system/logging.h) and
 * nothing of it is persisted; this service keeps the last LOG_RING_SIZE
 * characters in a RAM ring, filled from the printk character hook, which is:
 * - the one log file the app can list ("R:0"), pull (file export, type 2, path
 *   LOGGER_FILE_PATH, svc_file_export.c) and delete; plain text, not the G2's
 *   compressed log records, and empty again after a restart
 * - the source of the live log: while the app has it switched on, each new line
 *   is pushed as {1: 3 DEVICE_SEND_LOGGER_DATA, 5: line} (at most 128 bytes, as a
 *   G2 cuts it).
 * Only the right lens answers; the left lens's log is not reachable from here.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "system/logging.h"
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/efs_export.h"

/* logger_Cmd_list */
enum logger_cmd {
	LOGGER_HEARTBEAT = 0,  /* CONNECT_HEART_PACKET: not answered */
	LOGGER_SWITCH = 1,     /* BLE_LOGGER_SWITCH_SET {3 on} */
	LOGGER_LEVEL = 2,      /* BLE_LOGGER_LEVEL_SET {4 {1 level}} */
	LOGGER_DATA = 3,       /* DEVICE_SEND_LOGGER_DATA {5 line}, glasses -> phone */
	LOGGER_FILE_LIST = 4,  /* REQUEST_FILE_NAME -> {6 {1 names}} */
	LOGGER_DELETE = 5,     /* DELETE_FILE_NAME {7 {1 "R:/log/<file>"}} -> {7 the same} */
	LOGGER_DELETE_ALL = 6, /* DELETE_ALL_LOGGER_FILE */
};

#define LOG_RING_SIZE  4096 /* a power of two; the file is one export block */
#define LIVE_LINE_MAX  128
#define LIVE_PUSHES    8 /* lines per pass of the BLE work thread */
#define LIVE_PERIOD_MS 200
#define LOG_LEVEL_MAX  5

/* zephyr lib/os/printk.c: the character output the console driver installs */
extern void __printk_hook_install(int (*fn)(int c));
extern void *__printk_get_hook(void);

/* from the system heap: static RAM would come out of the newlib malloc arena
 * (the SRAM above the image), which the G1 buffers already exhaust */
static char *ring;
static atomic_t ring_wr;   /* characters printed since the hook was installed */
static uint32_t ring_base; /* first character of the file; a delete moves it */
static uint32_t live_rd;   /* next character for the live log */
static bool live;
static int (*console_out)(int c);
static struct k_timer live_timer;

/* any context, any thread: keep the character, then print it */
static int log_tap(int c)
{
	ring[(uint32_t)atomic_inc(&ring_wr) & (LOG_RING_SIZE - 1)] = (char)c;
	return console_out(c);
}

void logger_file_write(struct efs_out *o)
{
	uint32_t wr = (uint32_t)atomic_get(&ring_wr);
	uint32_t n = MIN(wr - ring_base, LOG_RING_SIZE);
	uint32_t at = (wr - n) & (LOG_RING_SIZE - 1);
	uint32_t first = MIN(n, LOG_RING_SIZE - at);

	if (n == 0) {
		return;
	}
	efs_out_put(o, &ring[at], first);
	efs_out_put(o, ring, n - first);
}

static void file_delete(void)
{
	ring_base = (uint32_t)atomic_get(&ring_wr);
}

static void live_timer_expiry(struct k_timer *timer)
{
	link_kick();
}

static void live_switch(bool on)
{
	if (on && !live) {
		live_rd = (uint32_t)atomic_get(&ring_wr);
		k_timer_start(&live_timer, K_MSEC(LIVE_PERIOD_MS), K_MSEC(LIVE_PERIOD_MS));
	} else if (!on) {
		k_timer_stop(&live_timer);
	}
	live = on;
}

/* An application started on the glasses: the live log ends without a word to the app (G2
 * loggerSetting_cancel_ble_transmit 0x45ba6c); the app switches it on again. */
void logger_live_cancel(void)
{
	live_switch(false);
}

/* pushes the lines printed since the last pass; a line still being printed waits */
static void logger_tick(struct ble_context *ctx)
{
	uint8_t out[LIVE_LINE_MAX + 8];
	char line[LIVE_LINE_MAX];
	struct pb_writer w;
	uint32_t wr, at, n;
	int pushes = 0;

	if (!live || !link_active()) {
		return;
	}
	wr = (uint32_t)atomic_get(&ring_wr);
	if (wr - live_rd > LOG_RING_SIZE) {
		live_rd = wr - LOG_RING_SIZE;
	}
	while (pushes < LIVE_PUSHES) {
		n = 0;
		for (at = live_rd; at != wr && n < LIVE_LINE_MAX; at++) {
			char c = ring[at & (LOG_RING_SIZE - 1)];

			if (c == '\n') {
				break;
			}
			if (c != '\r') {
				line[n++] = c;
			}
		}
		if (at == wr && n < LIVE_LINE_MAX) {
			break;
		}
		if (at != wr && ring[at & (LOG_RING_SIZE - 1)] == '\n') {
			at++;
		}
		live_rd = at;
		if (n == 0) {
			continue;
		}
		pb_writer_init(&w, out, sizeof(out));
		pb_put_varint(&w, 1, LOGGER_DATA);
		pb_put_bytes(&w, 5, line, n);
		if (link_notify(SID_LOGGER, out, w.len) != 0) {
			break;
		}
		pushes++;
	}
}

static void reply_file_list(const struct link_msg *msg, uint32_t magic)
{
	const char name[] = {is_master() == 1 ? 'R' : 'L', ':', '0'};
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, LOGGER_FILE_LIST, magic);
	mark = pb_sub_begin(&w, 6);
	if ((uint32_t)atomic_get(&ring_wr) != ring_base) {
		pb_put_bytes(&w, 1, name, sizeof(name));
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* "R:/log/compress_log_0.bin" on the right lens is the file; the reply carries the name back */
static void reply_delete(const struct link_msg *msg, uint32_t magic)
{
	char name[32];
	const uint8_t *sub;
	uint32_t sub_len;
	struct pb_writer w;

	sub = pb_get_bytes(msg->payload, msg->len, 7, &sub_len);
	if (sub == NULL) {
		return;
	}
	pb_get_string(sub, sub_len, 1, name, sizeof(name));
	/* a name of the other lens, or of no log directory: "not master file path", no answer
	 * (G2 loggerSetting_common_data_handler 0x45bf00) */
	if (name[0] != (is_master() == 1 ? 'R' : 'L') || strncmp(&name[1], ":/log/", 6) != 0) {
		return;
	}
	if (strcmp(&name[2], LOGGER_FILE_PATH) == 0) {
		file_delete();
	}
	reply_begin(&w, LOGGER_DELETE, magic);
	pb_put_bytes(&w, 7, sub, sub_len);
	reply_send(msg, &w);
}

static void handle_logger(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			  uint32_t magic)
{
	struct pb_writer w;
	struct pb_field f;
	const uint8_t *sub;
	uint32_t sub_len;

	switch (cmd) {
	/* a command without the member it needs is not answered, as on a G2 (0x45bf00) */
	case LOGGER_SWITCH:
		if (!pb_find(msg->payload, msg->len, 3, &f)) {
			break;
		}
		live_switch(f.varint == 1);
		/* a G2 answers {3: 0} */
		reply_begin(&w, cmd, magic);
		pb_put_varint(&w, 3, 0);
		reply_send(msg, &w);
		break;
	case LOGGER_LEVEL:
		/* the app's levels are the G2's log filter levels (0 assert ... 4 debug, 5
		 * verbose), which LOG_LEVEL follows: 2 prints errors and warnings */
		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		if (sub == NULL) {
			break;
		}
		LOG_LEVEL = MIN(pb_get_varint(sub, sub_len, 1, 0), LOG_LEVEL_MAX);
		G1_LOG_INF("phone logger: log level %d\n", LOG_LEVEL);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 4, NULL, 0);
		reply_send(msg, &w);
		break;
	case LOGGER_FILE_LIST:
		reply_file_list(msg, magic);
		break;
	case LOGGER_DELETE:
		reply_delete(msg, magic);
		break;
	case LOGGER_DELETE_ALL:
		file_delete();
		reply_begin(&w, cmd, magic);
		reply_send(msg, &w);
		break;
	default:
		/* LOGGER_HEARTBEAT and the glasses' own LOGGER_DATA: not answered */
		break;
	}
}

static void logger_init(void)
{
	k_timer_init(&live_timer, live_timer_expiry, NULL);
	ring = k_malloc(LOG_RING_SIZE);
	if (ring == NULL) {
		return;
	}
	console_out = __printk_get_hook();
	__printk_hook_install(log_tap);
}

G2_SERVICE_DEFINE(logger, .sid = SID_LOGGER, .handle = handle_logger, .tick = logger_tick,
		  .init = logger_init);
