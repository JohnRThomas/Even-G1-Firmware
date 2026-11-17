/*
 * Phone protocol: dispatch to the content services.
 *
 * The services register in the g2_service section (service.h), one svc_*.c file
 * each: dashboard (0x01), menu (0x03), notification (0x04), file service
 * (0xC4/0xC5), translate (0x05), teleprompter (0x06), Even AI (0x07), navigation
 * (0x08), quicklist (0x0C), app sync (0x0D), dashboard extension (0x1F) and EvenHub
 * pages (0xE0). A service id nobody registered for gets no answer at all, as on a G2.
 * The glasses' report packets (report.h) are routed here to the services that translate
 * them into phone pushes; microphone audio goes to the audio pipe as it is.
 */
#include <zephyr/kernel.h>
#include "system/logging.h"
#include <string.h>
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/esb/lens_bus.h"
#include "ui/hub/hub.h"

static const struct g2_service *find_service(uint8_t sid)
{
	STRUCT_SECTION_FOREACH(g2_service, svc)
	{
		if (svc->sid == sid) {
			return svc;
		}
	}
	return NULL;
}

/* Passes a report packet to the service registered for sid. */
static void service_event(uint8_t sid, struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	const struct g2_service *svc = find_service(sid);

	if (svc != NULL && svc->event != NULL) {
		svc->event(ctx, pkt_in, len);
	}
}

void g2_text_centre(struct hub_container_def *c)
{
	const char *s = c->text.s;
	const char *end = s == NULL ? s : s + (c->text.len ? c->text.len : strlen(s));
	const char *nl;
	uint16_t lines = 1;
	int width = 0;

	for (; s < end; s = nl + 1) {
		nl = memchr(s, '\n', end - s);
		width = MAX(width, hub_text_width(HUB_FONT_BG27, s, (nl ? nl : end) - s));
		if (nl == NULL) {
			break;
		}
		lines++;
	}
	c->w = MIN(width, HUB_CANVAS_W);
	c->x = HUB_CANVAS_W / 2 - c->w / 2;
	c->h = lines * HUB_LINE_H;
	c->y = HUB_CANVAS_H / 2 - c->h / 2;
}

/* hub pages reach the other lens as hub operations over the lens bus */
static int hub_to_lens(const void *hdr, size_t hdr_len, const void *data, size_t len)
{
	return lens_bus_send(LENS_BUS_HUB, hdr, hdr_len, data, len);
}

void apps_init(void)
{
	hub_sync_set_tx(hub_to_lens);
	lens_bus_register(LENS_BUS_HUB, hub_sync_rx);
	STRUCT_SECTION_FOREACH(g2_service, svc)
	{
		if (svc->init != NULL) {
			svc->init();
		}
	}
}

void apps_handle(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	const struct g2_service *svc = find_service(msg->sid);

	if (svc == NULL) {
		/* G2 firmware 2.3.0.24, find_ui_DataHandler_by_id (0x44407c): "No callback found
		 * for applicationID", no reply and no control frame */
		G1_LOG_WRN("phone sid 0x%02x cmd %u: no service\n", msg->sid, cmd);
		return;
	}
	svc->handle(ctx, msg, cmd, magic);
}

/* ---- the glasses' report packets ---- */

/* One microphone packet (5 LC3 frames) to the phone's audio stream. */
static void send_audio_packet(const uint8_t *lc3, uint16_t len, uint8_t seq)
{
	/* 205 bytes: 5 x 40-byte LC3 frames, u16 energy, s16 direction (degrees), u8 counter */
	uint8_t out[205];

	if (len != 200) {
		return;
	}
	memcpy(out, lc3, 200);
	out[200] = 0;
	out[201] = 0;
	out[202] = 0;
	out[203] = 0;
	out[204] = seq;
	link_send_audio_raw(out, sizeof(out));
}

void apps_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	switch (pkt_in[0]) {
	case REPORT_AUDIO:
		if (len >= 202) {
			send_audio_packet(&pkt_in[2], 200, pkt_in[1]);
		}
		break;
	case REPORT_EVENT:
		if (pkt_in[1] >= REPORT_EVENT_MENU_START) {
			/* an entry of the glasses' menu: the app's service starts it */
			service_event(pkt_in[1] - REPORT_EVENT_MENU_START, ctx, pkt_in, len);
			break;
		}
		switch (pkt_in[1]) {
		case 0x00: /* running app exited: app sync */
			service_event(SID_APP_SYNC, ctx, pkt_in, len);
			break;
		case REPORT_EVENT_CALIBRATION_CLICK: /* confirms the head-up calibration */
		case REPORT_EVENT_CALIBRATION_CLOSE: /* a double click closes its page */
		case 0x04: /* silent mode switched on the glasses: on */
		case 0x05: /* off */
		case 0x09: /* charging state */
		case 0x0a: /* battery percent */
		case 0x12: /* brightness level */
			service_event(SID_SETTINGS, ctx, pkt_in, len);
			break;
		case 0x06: /* worn */
		case 0x07: /* not worn, out of the case */
		case 0x08: /* in the case, lid open */
		case 0x0b: /* in the case, lid closed */
			service_event(SID_ONBOARDING, ctx, pkt_in, len);
			__fallthrough;
		case 0x0e: /* the case's charging */
		case 0x0f: /* the case's battery */
			service_event(SID_CASE, ctx, pkt_in, len);
			break;
		case 0x1e:
			/* dashboard shown: its page state, the device status and its status
			 * components, in the order of a G2's dashboard start (0x4ad7e4); then
			 * app sync */
			service_event(SID_DASHBOARD, ctx, pkt_in, len);
			service_event(SID_SETTINGS, ctx, pkt_in, len);
			dashboard_push_status();
			service_event(SID_APP_SYNC, ctx, pkt_in, len);
			break;
		case 0x1f: /* dashboard closed */
			service_event(SID_SETTINGS, ctx, pkt_in, len);
			service_event(SID_APP_SYNC, ctx, pkt_in, len);
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

void apps_tick(struct ble_context *ctx)
{
	STRUCT_SECTION_FOREACH(g2_service, svc)
	{
		if (svc->tick != NULL) {
			svc->tick(ctx);
		}
	}
}
