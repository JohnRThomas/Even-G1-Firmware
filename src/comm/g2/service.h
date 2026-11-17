/*
 * Phone protocol ("G2"): the content services and how they register.
 *
 * Every phone message is {service id, protobuf}. services.c (comm/ble) handles the
 * device-level services and passes the others to apps_handle() (service.c), which
 * calls the service registered for the message's service id. Each service
 * registers itself in its own file with G2_SERVICE_DEFINE(); there is no central
 * table. A service id with no registered service is not answered.
 */
#ifndef G2_SERVICE_H_
#define G2_SERVICE_H_

#include <stdint.h>
#include <zephyr/sys/iterable_sections.h>
#include "comm/ble/internal.h"

struct g2_service {
	uint8_t sid; /* service id (frame header byte 6) */
	void (*handle)(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic);
	/* a report packet of the glasses (report.h) that apps_event() routes to this service;
	 * may be NULL */
	void (*event)(struct ble_context *ctx, const uint8_t *pkt, uint16_t len);
	/* periodic work on the BLE work thread; may be NULL */
	void (*tick)(struct ble_context *ctx);
	/* once at start-up; may be NULL */
	void (*init)(void);
};

/*
 * Registers a service: G2_SERVICE_DEFINE(name, .sid = ..., .handle = ...). A service
 * that answers several service ids registers one entry per id (init on one of them).
 * The entries live in the g2_service iterable section (g2_service.ld).
 */
#define G2_SERVICE_DEFINE(name, ...)                                                               \
	static const STRUCT_SECTION_ITERABLE(g2_service, name) = {__VA_ARGS__}

/*
 * Most of the G2's own messages keep the command and the magic in 8 bits each (its nanopb
 * descriptors; device config has a 16-bit magic, settings a 32-bit one): a larger value
 * fails the decode, and a message that does not decode is dropped without an answer.
 */
static inline bool g2_header_fits(uint32_t cmd, uint32_t magic)
{
	return cmd <= UINT8_MAX && magic <= UINT8_MAX;
}

/*
 * ID_GENERAL_BLUETOOTH_DISCONNECT: what the page of an app of the phone's says when it starts on
 * the glasses (the menu's entry, the shortcut's long press) while the phone is away, as G2
 * firmware 2.3.2.14 shows it: the teleprompter (0x579844), translate (0x627434), conversate
 * (0x5e3378) and terminal (0x61b56c) as their end notice, navigation (0x568994) on its start
 * page. Some of them say it too when the app has gone silent.
 */
#define G2_TXT_LOST "Connection lost. To continue please\nreconnect your glasses to the app."

struct hub_container_def;
/*
 * The box of a text alone in the middle of the canvas, as a G2 lays out a label of content size
 * in its 27-px font aligned LV_ALIGN_CENTER (the end notices, common_exit_prompt_fade_cb_step1
 * 0x5b5a50; the pages of one label, navigation_ui_startup_page_create 0x568994): as wide as its
 * longest line (at most the canvas) and as high as its lines, its middle on the canvas's (half
 * the canvas less half the box, each rounded down). Sets c's x, y, w and h from c->text (UTF-8
 * bytes, not a HUB_SID).
 */
void g2_text_centre(struct hub_container_def *c);

/*
 * svc_evenhub.c: unpacks the LZ4 block of n bytes at src, the end of the buffer buf, to buf's
 * start, in place (EvenHub images and navigation maps, CompressMode 2). Returns the bytes
 * unpacked, 0 for bad data or when they would run into the data not yet read.
 */
uint32_t lz4_unpack(uint8_t *buf, const uint8_t *src, uint32_t n);

/* status byte of the [sub, status] replies of the raw file and OTA engines */
enum efs_status {
	EFS_OK = 0,
	EFS_REJECTED = 1,
	EFS_CRC = 2,
	EFS_IO = 3,
	EFS_NO_RESOURCES = 5,
	EFS_CHECK_FAILED = 6,
	EFS_CANCEL = 8, /* the glasses ended an export themselves */
};

#endif /* G2_SERVICE_H_ */
