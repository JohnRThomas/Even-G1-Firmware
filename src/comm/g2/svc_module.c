/*
 * Phone protocol: module configure (0x20, module_configure_main_msg_ctx of the app), the
 * interface language and how long the dashboard stays up (the G2's general_configure.c,
 * data handler 0x478136). Both lenses handle it (services_mirrored()).
 */
#include "main.h"
#include "comm/g2/service.h"
#include "services/storage/settings_records.h"
#include "services/storage/setting_store.h"

/* module_configure_Cmd_list */
enum module_cmd {
	MODULE_GENERAL = 0,        /* SYSTEM_GENERAL_SETTING_PACKET {3 {1 languageIndex}} */
	MODULE_AUTO_CLOSE_GET = 1, /* APP_INQUIRE_DASHBOARD_AUTO_CLOSE_VALUE */
	MODULE_AUTO_CLOSE_SET = 2, /* APP_SET_DASHBOARD_AUTO_CLOSE_VALUE {4 {1 autoCloseValue}} */
};

/* languageIndex (the app's glasses_language_sync map) -> language code (gui_strings.c) */
static const uint8_t language_code[] = {
	2, /* English */
	6, /* German */
	5, /* French */
	7, /* Spanish */
	14, /* Italian */
	3, /* Japanese */
	1, /* Chinese (traditional): the one Chinese table */
	1, /* Chinese (simplified) */
	4, /* Korean */
};

static void handle_module_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic)
{
	struct GlassesState *gs = get_dashboard_state();
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	if (!g2_header_fits(cmd, magic)) {
		return;
	}
	switch (cmd) {
	case MODULE_GENERAL: {
		uint32_t index;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		if (sub == NULL) {
			return;
		}
		/* the language store applies it once written (SettingStoreHandler); the G2
		 * keeps its language for an index it does not know and answers alike */
		index = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (index < ARRAY_SIZE(language_code)) {
			CURRENT_LANGUAGE.magic = language_code[index];
			upgradeAppLanguageInfoToFlash(language_code[index]);
		}
		/* answered with the magic alone */
		reply_begin(&w, cmd, magic);
		reply_send(msg, &w);
		break;
	}
	case MODULE_AUTO_CLOSE_SET:
		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		if (sub == NULL) {
			return;
		}
		/* kept as written: seconds (a G2 counts 65 display ticks of 16 ms for each),
		 * 0xFF55 for never (dashboard UI handler 0x4ad7e4) */
		gs->dashboard_auto_close = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		/* stored at once, as a G2 stores it: a restart may follow */
		save_usr_settings(gs, 0);
		__fallthrough;
	case MODULE_AUTO_CLOSE_GET:
		/* {4 {1 autoCloseValue}}: the value now set */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, gs->dashboard_auto_close);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	default:
		break;
	}
}

G2_SERVICE_DEFINE(module_config, .sid = SID_MODULE_CONFIG, .handle = handle_module_config);
