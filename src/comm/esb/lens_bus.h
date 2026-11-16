/*
 * Lens bus: a reliable message channel between the two lenses, over the ESB link next to
 * the sync and status packets (lens_bus.c, net_core/src/lens_link.c).
 *
 * Messages are delivered to the other lens in the order they were sent, each one exactly
 * once or not at all: a message the other lens does not acknowledge within a few seconds
 * (lens absent, link down) is dropped and logged.
 */
#ifndef G1_COMM_ESB_LENS_BUS_H_
#define G1_COMM_ESB_LENS_BUS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* largest message: one reassembled phone message (FRAME_PAYLOAD_MAX) and its header */
#define LENS_BUS_MSG_MAX 7600

/* message types, 1..15 */
enum lens_bus_type {
	LENS_BUS_PHONE_MSG = 1, /* master -> slave: a phone message to mirror */
	LENS_BUS_EVENT = 2,     /* slave -> master: a glasses event for the phone */
	LENS_BUS_HUB = 3,       /* both ways: hub page operations (ui/hub/hub_sync.c) */
	/* both ways: the watchface layout file's copy (comm/g2/svc_dashboard_ext.c) */
	LENS_BUS_WATCHFACE = 4,
	/* master -> slave: the microphone stream's owner, one byte (drivers/mic/dmic.c) */
	LENS_BUS_MIC = 5,
	LENS_BUS_INPUT = 6,     /* slave -> master: an event of its touch bar (ui/input.c) */
};

/*
 * Queues a message for the other lens: hdr (may be NULL) followed by data, copied. Thread
 * safe, never waits for the radio. Returns 0, -EMSGSIZE (empty or larger than
 * LENS_BUS_MSG_MAX), -EINVAL (type out of range), -ENODEV (the lens bus is not running),
 * -EAGAIN (no room now, in the queue or on the heap: there will be when a queued message has
 * left, see lens_bus_on_room()) or -ENOMEM (no memory, and nothing queued whose leaving
 * would free some).
 *
 * The queue holds a few messages (eight, or the largest and 2 KB). A LENS_BUS_PHONE_MSG is
 * refused a little earlier than the other types, which keeps places free for them while a
 * burst of phone messages waits at its sender.
 */
int lens_bus_send(enum lens_bus_type type, const void *hdr, size_t hdr_len, const void *data,
		  size_t len);

/*
 * Sets the room callback: called on the lens bus thread when a message has left the queue
 * (delivered or given up) after lens_bus_send() answered -EAGAIN, once per such answer or
 * run of them. It must not block; a sender that held a message back wakes its own thread.
 */
void lens_bus_on_room(void (*cb)(void));

/*
 * The other lens does not answer: a message was given up, and nothing has been heard of
 * that lens since. Messages are still taken then, and each is given up after a short while.
 */
bool lens_bus_peer_down(void);

/*
 * Receive callback of a message type. It runs on the lens bus thread, which it may block;
 * data is valid until it returns.
 */
typedef void (*lens_bus_rx_t)(const uint8_t *data, size_t len);
void lens_bus_register(enum lens_bus_type type, lens_bus_rx_t cb);

/* Starts the lens bus thread and its IPC endpoint; once, after the IPC service context. */
void lens_bus_init(void);

#endif /* G1_COMM_ESB_LENS_BUS_H_ */
