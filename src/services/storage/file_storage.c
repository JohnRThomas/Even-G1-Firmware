/*
 * Flash storage threads: the flash ops worker (audio / quick note / setting
 * stores) and the storage commit thread (settings commit).
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "services/storage/storage.h"
#include "services/storage/file_storage.h"
#include "main.h"
#include "util/crc.h"
#include "services/audio/audio_stream.h"
#include "services/storage/flash_settings.h"
#include "services/storage/settings_records.h"
#include "services/storage/setting_store.h"
#include "services/storage/quicknote_store.h"

uint8_t sys_settings_dirty;

struct k_sem flash_ops_sem;
static struct k_thread storage_commit_thread_data;

static struct k_thread flash_ops_thread_data;
static K_THREAD_STACK_DEFINE(storage_commit_stack, 0x1400);
static K_THREAD_STACK_DEFINE(flash_ops_stack, 0x800);

static void flash_ops_thread(void *p1, void *p2, void *p3)
{
	G1_LOG_INF("flash op thread startup ...\n");
	while (1) {
		k_sem_take(&flash_ops_sem, K_FOREVER);
		while (getAudioMessageQueueNum()) {
			audioStreamFileManagerHandler();
		}
		while (getQuickNoteQueueNum()) {
			QuickNoteStoreHandler();
		}
		while (getSettingStorageQueueNum()) {
			SettingStoreHandler();
		}
	}
}

static void storage_commit_thread(void *p1, void *p2, void *p3)
{
	struct GlassesState *gs = p1;
	uint32_t start;

	crc32_init();
	while (1) {
		k_sem_take(&gs->dashboard_position_sem, K_FOREVER);
		if (gs->dashboard_cmd == 3) {
			gs->store.write("display_mode", &gs->display_mode, sizeof(uint8_t));
		}
		do {
			start = k_uptime_get();
			k_sem_take(&gs->dashboard_position_sem, K_MSEC(5000));
		} while (k_uptime_get() - start < 5000);
		gs->dashboard_cmd = 0;
		save_usr_settings(gs, 0);
		if (sys_settings_dirty) {
			sys_settings_dirty = 0;
			save_sys_settings(gs, 0);
		}
	}
}

void storage_commit_request(int cmd, uint8_t sys_dirty)
{
	get_dashboard_state()->dashboard_cmd = cmd;
	if (sys_settings_dirty != sys_dirty && sys_settings_dirty == 0) {
		sys_settings_dirty = sys_dirty;
	}
	k_sem_give(&get_dashboard_state()->dashboard_position_sem);
}

void start_flash_storage_threads(struct GlassesState *gs)
{
	k_sem_init(&flash_ops_sem, 0, 20);
	k_thread_create(&flash_ops_thread_data, flash_ops_stack,
			K_THREAD_STACK_SIZEOF(flash_ops_stack), flash_ops_thread, gs, NULL, NULL,
			K_PRIO_COOP(4), 0, K_NO_WAIT);
	k_thread_create(&storage_commit_thread_data, storage_commit_stack,
			K_THREAD_STACK_SIZEOF(storage_commit_stack), storage_commit_thread, gs,
			NULL, NULL, K_PRIO_COOP(5), 0, K_NO_WAIT);
}
