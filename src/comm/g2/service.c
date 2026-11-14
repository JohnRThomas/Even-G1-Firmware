/*
 * Phone protocol: dispatch to the content services.
 *
 * The services register in the g2_service section (service.h), one svc_*.c file
 * each: dashboard (0x01), menu (0x03), notification (0x04), file service
 * (0xC4/0xC5), translate (0x05), teleprompter (0x06), Even AI (0x07), navigation
 * (0x08), quicklist (0x0C), app sync (0x0D), dashboard extension (0x1F) and EvenHub
 * pages (0xE0). Every other service id is acknowledged by svc_stub.c.
 * Glasses-originated G1 packets are routed here to the services that translate them
 * into phone pushes.
 */
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"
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

/* Passes a G1 packet to the service registered for sid. */
static void service_event(uint8_t sid, struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	const struct g2_service *svc = find_service(sid);

	if (svc != NULL && svc->event != NULL) {
		svc->event(ctx, pkt_in, len);
	}
}

/* hub pages reach the other lens as hub operations over the lens bus */
static int hub_to_lens(const void *hdr, size_t hdr_len, const void *data, size_t len)
{
	return lens_bus_send(LENS_BUS_HUB, hdr, hdr_len, data, len);
}

void apps_init(void)
{
	g1_bridge_init();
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
		handle_stub(ctx, msg, cmd, magic);
		return;
	}
	svc->handle(ctx, msg, cmd, magic);
}

/* ---- glasses-originated G1 packets ---- */

void apps_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	switch (pkt_in[0]) {
	case BLE_CMD_AUDIO:
		if (len >= 202) {
			send_audio_packet(&pkt_in[2], 200, pkt_in[1]);
		}
		break;
	case BLE_CMD_EVENT:
		/* while a hub page is up, the other lens's gestures are the page's */
		if (hub_take_forwarded(pkt_in[1])) {
			break;
		}
		switch (pkt_in[1]) {
		case 0x00: /* running app exited: its service is told, then app sync */
			if (g1_running.app == APP_TELEPROMPTER) {
				service_event(SID_TELEPROMPTER, ctx, pkt_in, len);
			} else if (g1_running.app == APP_NAVIGATION) {
				service_event(SID_NAVIGATION, ctx, pkt_in, len);
			} else if (g1_running.app == APP_EVEN_AI) {
				service_event(SID_EVEN_AI, ctx, pkt_in, len);
			} else if (g1_running.app == APP_TRANSLATE) {
				service_event(SID_TRANSLATE, ctx, pkt_in, len);
			}
			g1_running.app = APP_NONE;
			g1_running.hub_page_shown = false;
			service_event(SID_APP_SYNC, ctx, pkt_in, len);
			break;
		case 0x01: /* single tap: confirms the head-up calibration */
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
		case 0x17: /* long press: the user asks for Even AI */
		case 0x18: /* recording ended */
			service_event(SID_EVEN_AI, ctx, pkt_in, len);
			break;
		case 0x1e: /* dashboard shown: the dashboard reports its page state, then app sync */
			service_event(SID_DASHBOARD, ctx, pkt_in, len);
			__fallthrough;
		case 0x1f: /* dashboard closed */
			service_event(SID_SETTINGS, ctx, pkt_in, len);
			service_event(SID_APP_SYNC, ctx, pkt_in, len);
			break;
		default:
			break;
		}
		break;
	case 0x0d:
	case 0x0f:
	case 0x4e:
	case 0x22:
	case 0x50:
	case 0xf6:
		/* deferred text acknowledgements, dashboard reports, lock reports and
		 * whitelist additions have no counterpart in the phone protocol */
		break;
	default:
		G1_LOG_INF("phone: g1 packet 0x%02x len %d not translated\n", pkt_in[0], len);
		break;
	}
}

void apps_tick(struct ble_context *ctx)
{
	g1_bridge_tick(ctx);
	STRUCT_SECTION_FOREACH(g2_service, svc)
	{
		if (svc->tick != NULL) {
			svc->tick(ctx);
		}
	}
}
