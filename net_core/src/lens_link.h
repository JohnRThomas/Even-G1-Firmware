/*
 * Lens bus frames on the ESB link (the protocol itself is the application core's
 * src/comm/esb/lens_bus.c; this side only queues and carries its frames).
 *
 * Every frame starts with LENS_LINK_MAGIC, a first byte no sync, status or idle packet
 * has, followed by a flags byte (kind in bits 0-1) and the frame length. The application
 * core writes frames to the IPC endpoint LENS_LINK_EP_ID:
 *  - data frames are queued in a ring of LENS_LINK_SLOTS until the radio has delivered
 *    them (or they are older than LENS_LINK_TTL_SLOTS timeslots);
 *  - of the acknowledgement frames only the latest is kept, it replaces the previous one.
 * app_esb.c loads them into the ESB TX FIFO after the sync or status packet of a timeslot.
 * Received frames go to the application core on the same endpoint id; a message
 * [LENS_LINK_STATUS, n] tells it how many data frames have left the ring so far (delivered,
 * expired or refused because the ring was full), which is its credit for sending more.
 */
#ifndef NET_LENS_LINK_H_
#define NET_LENS_LINK_H_

#include <stdbool.h>
#include <stdint.h>

#include "net_common.h"

#define LENS_LINK_EP_ID     9
#define LENS_LINK_MAGIC     0xc5
#define LENS_LINK_STATUS    0x00
#define LENS_LINK_SLOTS     4 /* power of two; the application core's LB_NET_SLOTS */
#define LENS_LINK_TTL_SLOTS 12

/* frame header: [0] magic, [1] flags, [2] frame length (header included) */
#define LENS_LINK_KIND_MASK 0x03
#define LENS_LINK_KIND_DATA 1
#define LENS_LINK_KIND_ACK  2
#define LENS_LINK_F_MORE    0x10 /* set here: more data frames follow this one */
#define LENS_LINK_HDR_MIN   3

void lens_link_init(struct net_ctx *ctx);

/* Length of the lens bus frame at data (a received ESB payload), 0 if it is none. */
uint8_t lens_link_frame_len(const uint8_t *data, uint32_t len);

/*
 * Radio side: timeslot callback and ESB event context.
 *
 * lens_link_slot_start() starts a timeslot: the ESB TX FIFO is empty again, so every
 * queued frame is to be loaded anew; frames too old are dropped.
 * lens_link_load() copies the next frame to load, data before acknowledgement, into
 * data/len and returns its kind (0 if there is nothing to load) and a tag for
 * lens_link_resolved(), which says whether the radio delivered that frame. A frame not
 * resolved as delivered is loaded again in a later timeslot.
 */
void lens_link_slot_start(void);
uint8_t lens_link_load(uint8_t *data, uint8_t *len, uint8_t *tag, bool mark_more);
void lens_link_unload(uint8_t kind, uint8_t tag);
void lens_link_resolved(uint8_t kind, uint8_t tag, bool delivered);

/* ESB thread: reports the frames that left the ring to the application core. */
void lens_link_report(void);
/* Some left the ring since the last report. */
bool lens_link_report_due(void);

#endif /* NET_LENS_LINK_H_ */
