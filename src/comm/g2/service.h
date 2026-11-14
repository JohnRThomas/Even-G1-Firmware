/*
 * Phone protocol ("G2"): the content services and how they register.
 *
 * Every phone message is {service id, protobuf}. services.c (comm/ble) handles the
 * device-level services and passes the others to apps_handle() (service.c), which
 * calls the service registered for the message's service id. Each service
 * registers itself in its own file with G2_SERVICE_DEFINE(); there is no central
 * table. A service id with no registered service is answered by handle_stub()
 * (svc_stub.c), which acknowledges it.
 */
#ifndef G2_SERVICE_H_
#define G2_SERVICE_H_

#include <stdint.h>
#include <zephyr/sys/iterable_sections.h>
#include "comm/ble/internal.h"

struct g2_service {
	uint8_t sid; /* service id (frame header byte 6) */
	void (*handle)(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic);
	/* glasses-originated G1 packet that apps_event() routes to this service; may be NULL */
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

/* status byte of the [sub, status] replies of the raw file and OTA engines */
enum efs_status {
	EFS_OK = 0,
	EFS_REJECTED = 1,
	EFS_CRC = 2,
	EFS_IO = 3,
	EFS_NO_RESOURCES = 5,
	EFS_CHECK_FAILED = 6,
};

/* svc_stub.c: services without a G1 counterpart, and every unregistered service id */
void handle_stub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic);

#endif /* G2_SERVICE_H_ */
