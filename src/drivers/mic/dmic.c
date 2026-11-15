/*
 * PDM microphone capture (derived from the Zephyr dmic sample), LC3 encoding
 * of the captured blocks and the DMIC message queue.
 */
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/audio/dmic.h>
#include <zephyr/sys/atomic.h>
#include <hal/nrf_pdm.h>

#include "lc3.h"

#include "system/logging.h"
#include "drivers/mic/dmic.h"
#include "comm/ble/ble.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/report.h"
#include "services/production_test/production_test.h"
#include "util/common_utils.h"
#include "system/clock.h"
#include "services/audio/audio_stream.h"
#include "comm/esb/lens_bus.h"

#define DMIC_DEV  DEVICE_DT_GET(DT_NODELABEL(pdm0))
#define FLASH_DEV DEVICE_DT_GET(DT_NODELABEL(mx25r64))

#define DMIC_MODULE_ON BIT(1)

#define AUDIO_FLASH_START 0x400000
#define AUDIO_FLASH_END   0x410000

#define MAX_SAMPLE_RATE  16000
#define SAMPLE_BIT_WIDTH 16
#define BYTES_PER_SAMPLE sizeof(int16_t)
#define READ_TIMEOUT     1000
#define BLOCK_SIZE(_sample_rate, _number_of_channels)                                              \
	(BYTES_PER_SAMPLE * ((_sample_rate) / 10) * (_number_of_channels))
#define MAX_BLOCK_SIZE BLOCK_SIZE(MAX_SAMPLE_RATE, 1)
#define BLOCK_COUNT    10

#define LC3_FRAME_US          10000
#define LC3_SAMPLE_RATE       16000
#define LC3_FRAME_BYTES       20 /* 16 kbit/s, recordings */
#define LC3_FRAME_BYTES_PHONE 40 /* 32 kbit/s, the phone's microphone stream */

#define DMIC_MSGQ_LEN 10

/* The master tells the left lens the stream's owner at each change and again every
 * MIC_BEAT_MS while there is one; the left lens stops MIC_HOLD_MS after it last heard of one
 * (the lens link down, the master restarted). */
#define MIC_BEAT_MS      2000
#define MIC_HOLD_MS      5000
/* a stream's end that could not be queued for the left lens is tried again this often */
#define MIC_END_RETRY_MS 100
#define MIC_END_RETRIES  20

/* Microphone gain, in 0.5 dB steps where NRF_PDM_GAIN_DEFAULT (0x28) is 0 dB:
 * 0x40 is +12 dB.  The Zephyr PDM driver has no gain setting; dmic_configure()
 * always programs the 0 dB default, so the gain registers are rewritten after it. */
#define DMIC_PDM_GAIN 0x40
BUILD_ASSERT(DMIC_PDM_GAIN <= NRF_PDM_GAIN_MAXIMUM);

K_MEM_SLAB_DEFINE_STATIC(dmic_mem_slab, MAX_BLOCK_SIZE, BLOCK_COUNT, 4);

static struct k_msgq dmic_msgq;
static uint32_t audio_flash_offset = AUDIO_FLASH_START;
uint8_t dmic_send_pending;                        /* set when the BLE rx thread was kicked */
static uint8_t dmic_stop_state = 1;          /* 1 = stop */

struct dmic_msg {
	uint8_t data[DMIC_MSG_SIZE];
};

static int init_dmic_msgq(void)
{
	int ret = k_msgq_alloc_init(&dmic_msgq, DMIC_MSG_SIZE, DMIC_MSGQ_LEN);

	if (ret) {
		G1_LOG_ERR("dmic init failed\n");
	}
	return ret;
}

static int clean_dmic_msgq(void)
{
	int ret;

	/* nothing is left for the BLE work thread to take from the freed buffer */
	if (dmic_msgq.buffer_start != NULL) {
		k_msgq_purge(&dmic_msgq);
	}
	ret = k_msgq_cleanup(&dmic_msgq);

	if (ret) {
		G1_LOG_ERR("dmic cleanup failed\n");
	}
	return ret;
}

int enqueue_dmic(void *msg)
{
	struct dmic_msg data = {0};
	uint32_t used = dmic_msgq.used_msgs;
	int ret;

	if (used == DMIC_MSGQ_LEN) {
		k_msgq_get(&dmic_msgq, &data, K_NO_WAIT);
		G1_LOG_ERR("enqueue_dmic num is full, drop it %d\r\n\n", used);
	}
	memcpy(&data, msg, DMIC_MSG_SIZE);
	ret = k_msgq_put(&dmic_msgq, &data, K_NO_WAIT);
	if (ret) {
		G1_LOG_ERR("enqueue_dmic failed\r\n\n");
	}
	return ret;
}

uint32_t get_dmic_num_messages(void)
{
	return dmic_msgq.used_msgs;
}

int dequeue_dmic(void *msg)
{
	struct dmic_msg data = {0};
	int ret;

	ret = k_msgq_get(&dmic_msgq, &data, K_NO_WAIT);
	if (ret) {
		G1_LOG_ERR("dequeue_dmic failed\r\n\n");
	} else {
		memcpy(msg, &data, DMIC_MSG_SIZE);
	}
	return ret;
}

void app_codec_lc3_test(void *pcm, int len)
{
	const struct device *flash_dev = FLASH_DEV;
	unsigned int enc_size = lc3_encoder_size(LC3_FRAME_US, LC3_SAMPLE_RATE);
	uint16_t frame_size = lc3_frame_samples(LC3_FRAME_US, LC3_SAMPLE_RATE) * 2;
	void *enc_mem = malloc(enc_size);
	void *pcm_buf = malloc(frame_size);
	uint16_t frames = len / frame_size;
	uint16_t frame_bytes = link_audio_wanted() ? LC3_FRAME_BYTES_PHONE : LC3_FRAME_BYTES;
	uint8_t *out = malloc(frames * frame_bytes);
	lc3_encoder_t encoder;
	int ret = 0;

	if (enc_mem == NULL || pcm_buf == NULL || out == NULL) {
		G1_LOG_ERR("malloc error\r\n\n");
	} else if (get_pt_test_mode() == 1 && !device_is_ready(flash_dev)) {
		G1_LOG_ERR(" [%s] device not ready.\n\n", flash_dev->name);
	} else {
		encoder = lc3_setup_encoder(LC3_FRAME_US, LC3_SAMPLE_RATE, 0, enc_mem);
		for (int i = 0; i < frames; i++) {
			ret = lc3_encode(encoder, LC3_PCM_FORMAT_S16,
					 (uint8_t *)pcm + i * frame_size, 1, frame_bytes,
					 out + i * frame_bytes);
			if (ret) {
				G1_LOG_ERR("lc3_encode did not return zero %d\n", ret);
				break;
			}
		}

		if (ret == 0) {
			if (get_pt_test_mode() == 1) {
				if (audio_flash_offset < AUDIO_FLASH_END) {
					ret = flash_write(flash_dev, audio_flash_offset, out,
							  frames * LC3_FRAME_BYTES);
					if (ret) {
						G1_LOG_ERR("Flash write failed! %d\n\n", ret);
					} else {
						G1_LOG_ERR("Flash write to addr 0x%x\n\n",
							   audio_flash_offset);
						audio_flash_offset += frames * LC3_FRAME_BYTES;
					}
				}
			} else if (frame_bytes == LC3_FRAME_BYTES_PHONE) {
				/* a queue entry holds 200 bytes: five 40-byte frames per entry */
				for (uint16_t off = 0; off + DMIC_MSG_SIZE <= frames * frame_bytes;
				     off += DMIC_MSG_SIZE) {
					enqueue_dmic(out + off);
				}
			} else {
				enqueue_dmic(out);
			}
		}
	}

	if (enc_mem) {
		free(enc_mem);
	}
	if (pcm_buf) {
		free(pcm_buf);
	}
	if (out) {
		free(out);
	}
}

uint8_t dmic_get_stop_state(void)
{
	if (get_dashboard_state()->is_master == 1) {
		return dmic_stop_state;
	}
	return 0;
}

/*
 * Who streams. As on a G2 (AUDM_appAcquire 0x56e154 and AUDM_appRelease 0x56e2e6 act on the
 * left temple only, and the packets leave on that temple's own link,
 * Thread_MsgStreamingNotifyByBle 0x47f17c) the microphone of every voice feature is the left
 * lens's, streamed on the left lens's link to the phone. The services run on the master: it
 * keeps the owner and tells it to the left lens over the lens bus (LENS_BUS_MIC, one byte: the
 * owner, 0 none). The left lens captures while the master's owner holds the microphone and
 * the phone listens on its link; without that link nothing is captured and nothing is sent
 * (a G2 has no other path either). Outside the production test the master captures nothing.
 */

/* master: the stream's owner (mic_acquire()); left lens: the master's owner; 0: none */
static uint8_t mic_owner;
/* left lens: uptime until which the master's owner counts as holding the microphone */
static int64_t mic_until;

/* master, system work queue: the owner to the left lens, again while there is one */
static void mic_tell(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(mic_beat, mic_tell);

static void mic_tell(struct k_work *work)
{
	static uint8_t retries;
	uint8_t owner = mic_owner;
	int err = lens_bus_send(LENS_BUS_MIC, NULL, 0, &owner, sizeof(owner));

	if (owner != 0) {
		retries = 0;
		k_work_reschedule(&mic_beat, K_MSEC(MIC_BEAT_MS));
	} else if (err != 0 && retries++ < MIC_END_RETRIES) {
		/* the end of a stream that found the lens bus's queue full: once more soon */
		k_work_reschedule(&mic_beat, K_MSEC(MIC_END_RETRY_MS));
	} else {
		retries = 0;
	}
}

/* left lens: the master's owner holds the microphone and the phone takes the stream here */
static bool mic_streaming(void)
{
	return get_dashboard_state()->is_master == 2 && mic_owner != 0 &&
	       k_uptime_get() < mic_until && link_audio_wanted() && link_authenticated();
}

/*
 * Left lens, lens bus thread: the master's owner. A new owner's audio starts its sequence
 * anew; a stream that runs goes on (the owner changed hands, or this is the master's repeat),
 * one that stopped because the phone's link was away starts again with the next repeat.
 */
static void mic_peer(const uint8_t *data, size_t len)
{
	uint8_t owner = len > 0 ? data[0] : 0;
	bool start = false;
	unsigned int key;

	if (get_dashboard_state()->is_master != 2) {
		return;
	}
	key = irq_lock();
	if (owner != mic_owner) {
		mic_owner = owner;
		if (owner != 0) {
			report_audio_seq_reset();
		}
	}
	if (owner != 0) {
		mic_until = k_uptime_get() + MIC_HOLD_MS;
		start = dmic_stop_state == 1 && mic_streaming();
	} else if (get_pt_test_mode() != 1) {
		dmic_stop_state = 1;
	}
	irq_unlock(key);
	if (start) {
		request_dmic_stream_start();
	}
}

static int mic_bus_init(void)
{
	lens_bus_register(LENS_BUS_MIC, mic_peer);
	return 0;
}
SYS_INIT(mic_bus_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* Ends this lens's capture: the master's always, the left lens's unless it runs for an owner
 * (only the owner's release ends that one). */
int dmic_stream_stop(void)
{
	bool master = get_dashboard_state()->is_master == 1;
	unsigned int key = irq_lock();

	if (dmic_stop_state != 1 && (master || (mic_owner == 0 && get_pt_test_mode() == 1))) {
		dmic_stop_state = 1;
	}
	irq_unlock(key);
	return 0;
}

/* master: the owner changes (0: `owner` gives the microphone up), and the left lens hears it */
static void mic_set(uint8_t owner, uint8_t next)
{
	unsigned int key;
	bool changed;

	if (owner == 0 || get_dashboard_state()->is_master != 1) {
		return;
	}
	key = irq_lock();
	changed = next != 0 ? mic_owner != next : mic_owner == owner;
	if (changed) {
		mic_owner = next;
	}
	irq_unlock(key);
	if (changed) {
		k_work_reschedule(&mic_beat, K_NO_WAIT);
	}
}

void mic_acquire(uint8_t owner)
{
	mic_set(owner, owner);
}

void mic_release(uint8_t owner)
{
	mic_set(owner, 0);
}

/*
 * One capture block: read, store to flash or feed the LC3 test, free.  Every failure sets
 * ret = -1 itself (after logging the driver's error code), so the success/"flash full" paths
 * return 0.
 */
static int do_pdm_transfer(const struct device *dmic_dev)
{
	void *buffer = NULL;
	uint32_t size;
	int ret;

	if (get_pt_test_mode() == 1 && get_dashboard_state()->mic_nocompress == 1 &&
	    !device_is_ready(FLASH_DEV)) {
		G1_LOG_ERR(" [%s] device not ready.\n", FLASH_DEV->name);
		return -1;
	}

	ret = dmic_read(dmic_dev, 0, &buffer, &size, READ_TIMEOUT);
	if (ret) {
		G1_LOG_ERR("dmic_read failed %d\n", ret);
		ret = -1;
	} else if (get_pt_test_mode() == 1 && get_dashboard_state()->mic_nocompress == 1) {
		if (audio_flash_offset < AUDIO_FLASH_END - size) {
			ret = flash_write(FLASH_DEV, audio_flash_offset, buffer, size);
			if (ret) {
				G1_LOG_ERR("Flash write failed! %d\n\n", ret);
				ret = -1;
			} else {
				G1_LOG_ERR("Flash write to addr 0x%x\n\n", audio_flash_offset);
				audio_flash_offset += size;
			}
		}
	} else if (buffer) {
		app_codec_lc3_test(buffer, size);
	}

	if (buffer) {
		k_mem_slab_free(&dmic_mem_slab, buffer);
	}
	return ret;
}

int dmic_stream_start(void)
{
	struct ble_context *ble = get_ble_context();
	const struct device *const dmic_dev = DMIC_DEV;
	int ret = 0;
	struct pcm_stream_cfg stream;
	struct dmic_cfg cfg;

	if (get_dashboard_state()->module_mask & DMIC_MODULE_ON) {
		G1_LOG_INF("DMIC sample\n");
		if (!device_is_ready(dmic_dev)) {
			G1_LOG_ERR("%s is not ready\n", dmic_dev->name);
			ret = 1;
		} else {
			G1_LOG_INF("%s is ready\n", dmic_dev->name);
			if (init_dmic_msgq()) {
				ret = 1;
			} else {
				stream = (struct pcm_stream_cfg){
					.pcm_width = SAMPLE_BIT_WIDTH,
					.mem_slab = &dmic_mem_slab,
				};
				cfg = (struct dmic_cfg){
					.io =
						{
							.min_pdm_clk_freq = 1000000,
							.max_pdm_clk_freq = 3500000,
							.min_pdm_clk_dc = 40,
							.max_pdm_clk_dc = 60,
						},
					.streams = &stream,
					.channel =
						{
							.req_num_streams = 1,
						},
				};

				cfg.channel.req_num_chan = 1;
				cfg.channel.req_chan_map_lo =
					dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);
				cfg.streams[0].pcm_rate = MAX_SAMPLE_RATE;
				cfg.streams[0].block_size = BLOCK_SIZE(cfg.streams[0].pcm_rate,
								       cfg.channel.req_num_chan);

				if (get_pt_test_mode() == 1) {
					ret = erase_audio_buffer();
					if (ret < 0) {
						G1_LOG_ERR("Failed to erase_audio_buffer %d\n",
							   ret);
					}
				}
				if (ret >= 0) {
					ret = dmic_configure(dmic_dev, &cfg);
					if (ret < 0) {
						G1_LOG_ERR("Failed to configure the driver: %d\n",
							   ret);
					}
				}
				if (ret >= 0) {
					/* The PDM is still disabled here and the START
					 * trigger leaves the gain alone, so this value is
					 * what the capture runs with. */
					nrf_pdm_gain_set(NRF_PDM0, DMIC_PDM_GAIN, DMIC_PDM_GAIN);
					ret = dmic_trigger(dmic_dev, DMIC_TRIGGER_START);
					if (ret < 0) {
						G1_LOG_ERR("START trigger failed: %d\n", ret);
					}
				}

				if (ret < 0) {
					ret = -1;
				} else {
					dmic_send_pending = 0;
					dmic_stop_state = 0;
					while (dmic_stop_state != 1) {
						/* the left lens's stream ends with its owner, with
						 * the master's silence and with the phone's link */
						if (get_pt_test_mode() != 1 && !mic_streaming()) {
							if (k_uptime_get() >= mic_until) {
								mic_owner = 0;
							}
							dmic_stop_state = 1;
							break;
						}
						ret = do_pdm_transfer(dmic_dev);
						if (ret < 0) {
							G1_LOG_ERR(
								"!!!do_pdm_transfer exec failed.\n");
							ret = -1;
							break;
						}
						if (dmic_stop_state == 0 &&
						    get_pt_test_mode() == 0 &&
						    k_msgq_num_used_get(&dmic_msgq) != 0) {
							if (ble->receiver_thd_is_running != 0 ||
							    k_sem_count_get(&ble->rx_sem) != 0) {
								uint8_t cmd[3] = {0};

								cmd[0] = 0xf1;
								cmd[2] = 0xcc;
								enqueue_bt_data(cmd, sizeof(cmd));
							} else {
								dmic_send_pending = 1;
								k_sem_give(&ble->rx_sem);
							}
						}
					}
				}
			}
		}
	}

	if (dmic_trigger(dmic_dev, DMIC_TRIGGER_STOP) < 0) {
		G1_LOG_ERR("STOP trigger failed\n");
	} else {
		G1_LOG_ERR("STOP trigger Success\n");
	}
	clean_dmic_msgq();
	audio_flash_offset = AUDIO_FLASH_START;
	G1_LOG_INF("Exiting\n");
	return ret;
}

int erase_audio_buffer(void)
{
	int ret = flash_erase(FLASH_DEV, AUDIO_FLASH_START, AUDIO_FLASH_END - AUDIO_FLASH_START);

	if (ret) {
		G1_LOG_ERR("Flash erase failed! %d\n\n", ret);
	} else {
		audio_flash_offset = AUDIO_FLASH_START;
		G1_LOG_INF("Flash erase ok \n\n");
	}
	return ret;
}
