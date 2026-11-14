/*
 * Digital microphone (dmic.c): PDM capture, LC3 encoding and the queue of
 * encoded frames.
 */
#ifndef G1_DRIVERS_MIC_DMIC_H_
#define G1_DRIVERS_MIC_DMIC_H_

#include <stdint.h>
#include <zephyr/sys/atomic.h>

#define DMIC_MSG_SIZE 200

extern atomic_t audio_stream_recording;
extern uint8_t dmic_send_pending; /* pending 0xf1 dmic request */

int enqueue_dmic(void *msg);
uint32_t get_dmic_num_messages(void);
int dequeue_dmic(void *msg);
void app_codec_lc3_test(void *pcm, int len);
uint8_t dmic_get_stop_state(void);
/* Stops the stream, unless it has an owner (mic_acquire()): only the owner's release ends it. */
int dmic_stream_stop(void);
int dmic_stream_pause(int pause);
int dmic_stream_start(void);
int erase_audio_buffer(void);

/*
 * The stream's owner (master only): a phone service id, the owner of the hub page that
 * listens (!= 0). mic_acquire() starts the stream for `owner`, or hands the running one over
 * to it as it runs (no stop and start); a new owner's audio starts its sequence anew.
 * mic_release() stops the stream when `owner` holds it and does nothing otherwise, so that a
 * former owner's late release leaves its successor's stream alone. An owned stream is not
 * stopped by dmic_stream_stop() (the dashboard, idle, the G1 paths).
 */
void mic_acquire(uint8_t owner);
void mic_release(uint8_t owner);

#endif /* G1_DRIVERS_MIC_DMIC_H_ */
