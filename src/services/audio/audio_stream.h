/*
 * The microphone stream's start request (audio_stream.c).
 */
#ifndef G1_SERVICES_AUDIO_AUDIO_STREAM_H_
#define G1_SERVICES_AUDIO_AUDIO_STREAM_H_

#include <stdint.h>
#include <zephyr/sys/atomic.h>

int request_dmic_stream_start(void);

#endif /* G1_SERVICES_AUDIO_AUDIO_STREAM_H_ */
