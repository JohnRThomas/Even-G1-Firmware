/*
 * Shared helpers of the service layer (services.c, apps.c).
 */
#ifndef INTERNAL_H_
#define INTERNAL_H_

#include "comm/ble/ble_link.h"

/* G1 response status bytes */
#define G1_OK   0xc9
#define G1_ERR  0xca
#define G1_MORE 0xcb

/* error codes carried in a reply's result field (0 = success is left out) */
#define RESULT_FAIL        7
#define RESULT_NOT_SUPPORT 8

/* reply builders: {1 cmd, 2 magic, ...} into a shared payload buffer */
void reply_begin(struct pb_writer *w, uint32_t cmd, uint32_t magic);
int reply_send(const struct link_msg *req, struct pb_writer *w);
int reply_sub(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
	      const uint8_t *inner, size_t inner_len);
int reply_result(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
		 uint32_t result_field, uint32_t code);

/* running G1 commands */
uint8_t g1_cmd(struct ble_context *ctx, const uint8_t *pkt, uint16_t len, const uint8_t **out,
	       uint8_t *out_len);
uint8_t g1_simple(struct ble_context *ctx, uint8_t cmd, int nargs, uint8_t a, uint8_t b, uint8_t c,
		  uint8_t d);
const uint8_t *g1_get(struct ble_context *ctx, uint8_t cmd, uint8_t *len);
uint8_t g1_subcmd(struct ble_context *ctx, uint8_t cmd, uint8_t seq, uint8_t sub,
		  const uint8_t *payload, uint8_t payload_len, const uint8_t **out,
		  uint8_t *out_len);

/* dashboard weather cache shared with the dashboard service */
void services_set_weather(struct ble_context *ctx, uint8_t icon, int temperature_c);
/* -1 leaves a unit unchanged */
void services_set_display_units(struct ble_context *ctx, int half_day, int temp_fahrenheit);
/* time sync (svc_devcfg.c): the local time the time/weather packet carries from now on; the
 * clock itself is set by the caller */
void services_set_time(uint32_t local_s);

/* ---- apps.c: content services ---- */
void apps_init(void);
void apps_handle(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic);
void apps_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len);
void apps_tick(struct ble_context *ctx);

#endif /* INTERNAL_H_ */
