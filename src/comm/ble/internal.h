/*
 * Shared helpers of the service layer (services.c, comm/g2/service.c).
 */
#ifndef INTERNAL_H_
#define INTERNAL_H_

#include "comm/ble/ble_link.h"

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

/* ---- comm/g2/service.c: content services ---- */
void apps_init(void);
void apps_handle(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic);
void apps_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len);
void apps_tick(struct ble_context *ctx);

#endif /* INTERNAL_H_ */
