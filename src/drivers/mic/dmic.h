/*
 * Digital microphone (dmic.c): PDM capture, LC3 encoding and the queue of
 * encoded frames.
 */
#ifndef G1_DRIVERS_MIC_DMIC_H_
#define G1_DRIVERS_MIC_DMIC_H_

#include <stdint.h>
#include <zephyr/sys/atomic.h>

#define DMIC_MSG_SIZE 200

extern uint8_t dmic_send_pending; /* pending 0xf1 dmic request */

int enqueue_dmic(void *msg);
uint32_t get_dmic_num_messages(void);
int dequeue_dmic(void *msg);
void app_codec_lc3_test(void *pcm, int len);
uint8_t dmic_get_stop_state(void);
/* Ends this lens's own capture (the production test's); the left lens's stream for the
 * master's owner (below) goes on: only the owner's release ends it. */
int dmic_stream_stop(void);
int dmic_stream_start(void);
int erase_audio_buffer(void);

/*
 * The microphone stream's owner (master only): a phone service id, the owner of the hub page
 * that listens (!= 0). The stream is the left lens's, on the left lens's link to the phone,
 * as on a G2: mic_acquire() makes the left lens capture, encode and send for `owner`, or
 * hands the running stream over to it as it runs (no stop and start; a new owner's audio
 * starts its sequence anew). mic_release() ends the stream when `owner` holds it and does
 * nothing otherwise, so that a former owner's late release leaves its successor's stream
 * alone. The left lens also stops by itself when the master falls silent (the lens link
 * down, a restart: within 5 s) and while the phone does not listen on its link (it starts
 * again, within 2 s, when the phone is back and the owner still holds).
 */
void mic_acquire(uint8_t owner);
void mic_release(uint8_t owner);

#endif /* G1_DRIVERS_MIC_DMIC_H_ */
