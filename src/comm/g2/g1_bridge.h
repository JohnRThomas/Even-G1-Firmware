/*
 * Phone protocol: the G1 side shared by the content services. The G1 packet
 * buffer and its builders, the text page stream with its page-resend timer, the
 * microphone, the scratch buffer and which G1 app currently runs. Everything here
 * is used from the BLE work thread, by one handler at a time.
 */
#ifndef G1_BRIDGE_H_
#define G1_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "comm/ble/internal.h"

/* G1 packet limits */
#define G1_PKT_MAX      0x300
#define G1_TEXT_CHUNK   180
#define G1_TEXT_MAX     0x200
#define G1_SUBCMD_CHUNK 200

/* G1 text page status bytes (0x4e): kind in the high nibble, bit 0 = new content */
#define G1_TEXT_AI_STREAMING 0x31
#define G1_TEXT_AI_COMPLETE  0x41
#define G1_TEXT_MANUAL_PAGE  0x51

/* which phone app the glasses currently run, for app sync and exit events */
enum app_id {
	APP_NONE = 0,
	APP_TRANSLATE = SID_TRANSLATE,
	APP_TELEPROMPTER = SID_TELEPROMPTER,
	APP_EVEN_AI = SID_EVEN_AI,
	APP_NAVIGATION = SID_NAVIGATION,
	APP_EVENHUB = SID_EVENHUB,
};

/* the running app and the per-app flags that switch_app() clears when another app starts */
struct g1_running_app {
	enum app_id app;
	bool tp_started;     /* teleprompter */
	bool nav_running;    /* navigation */
	bool hub_page_shown; /* EvenHub */
};

extern struct g1_running_app g1_running;

/* the G1 packet being built; g1_send() sends it */
extern uint8_t pkt[G1_PKT_MAX];

/* scratch for message bodies and text, used by one handler at a time */
#define SCRATCH_SIZE 1100
extern uint8_t scratch[SCRATCH_SIZE];
extern char *const scratch_text;

/* ---- G1 packet helpers ---- */
uint8_t next_g1_seq(void);
uint8_t g1_send(struct ble_context *ctx, uint16_t len);
/* [cmd, u16 len, seq, sub, u16 total, u16 idx] header of the chunked G1 commands */
void put_chunk_hdr(uint8_t cmd, uint8_t sub, uint16_t total, uint16_t idx);
void set_pkt_len(uint16_t len);
/* Sends a chunked sub-command whose payload starts at byte 9. */
void g1_send_chunked(struct ble_context *ctx, uint8_t cmd, uint8_t sub, const uint8_t *payload,
		     uint16_t len);
/* Text stream commands 0x0d / 0x0f / 0x4e; a page sent to a closed screen is repeated once
 * the screen is open (g1_bridge_tick()) */
void g1_text_stream(struct ble_context *ctx, uint8_t cmd, uint8_t status, const char *text,
		    uint16_t len, uint8_t scroll_pct, uint8_t pages);

/* ---- protobuf fields and TLVs ---- */
/* Copies a protobuf string field into a fixed C buffer. */
void field_string(const uint8_t *msg, uint32_t len, uint32_t num, char *out, size_t size);
/* float (fixed32) protobuf field as a C float, or dflt */
float field_float(const uint8_t *msg, uint32_t len, uint32_t num, float dflt);
/* Appends a [tag, len, bytes] TLV with a one-byte length. */
uint16_t put_tlv(uint8_t *dst, uint8_t tag, const char *s, uint8_t max);

/* ---- running app, microphone ---- */
void exit_running_app(struct ble_context *ctx);
/* One G1 app runs at a time: leaving the current one before another starts. */
void switch_app(struct ble_context *ctx, enum app_id app);
void mic(struct ble_context *ctx, bool on);
/* Forwards one G1 microphone packet (5 LC3 frames) to the phone's audio stream. */
void send_audio_packet(const uint8_t *lc3, uint16_t len, uint8_t seq);

/* ---- service.c ---- */
void g1_bridge_init(void);
/* repeats a text page sent to a closed screen once its resend timer fired */
void g1_bridge_tick(struct ble_context *ctx);

#endif /* G1_BRIDGE_H_ */
