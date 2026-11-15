/*
 * Global state (GLOBAL_STATE / get_dashboard_state()) and the
 * sub-structs reached through pointers into it (get_ble_context(),
 * get_jdb_panel_context(), ...).
 *
 * Anonymous unions are used where the code reads one location two ways
 * (whole packet vs. single bytes, array vs. named slots).
 */
#ifndef G1_GLASSES_STATE_H_
#define G1_GLASSES_STATE_H_

#include <stdint.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/bluetooth/addr.h>
#include <nrfx_spim.h>
#include "util/mahony_ahrs.h"

struct GlassesState;

/* pointees of the pointer block, defined by their owners */
struct schedule_notif;

/* ------------------------------------------------------------------ ESB */

/* first byte of every ESB package */
struct esb_hdr {
	uint8_t cmd: 6;
	uint8_t dir: 2;
};

struct msg_status {
	uint32_t task;
	uint8_t status;
} __packed;

struct fw_ver {
	uint8_t major;
	uint8_t minor;
	uint8_t patch;
};

/* sync package sent by the master */
struct esb_sync_pkt {
	struct esb_hdr hdr;
	uint8_t screen_id;                       /* dashboard_mode */
	uint16_t canvas_x;
	uint16_t canvas_y;
	uint8_t package_id;
	uint8_t stay_time_left_s;
	uint8_t unknown_task_count;
	uint8_t unread_msg_num;
	uint8_t battery_min;
	struct msg_status status;
	uint8_t flags;
	uint8_t arg[4];
} __packed;

/* peer status package */
struct esb_pkt {
	uint8_t cmd;                             /* cmd | 0x80 */
	struct fw_ver ver;
	uint8_t battery;
	uint8_t f_05[7];
	uint8_t mac[6];
	uint8_t flags;
	union {
		uint8_t data[2];
		struct {
			uint8_t subcmd;
			uint8_t value;
		};
	};
	uint8_t seq;
} __packed;

/* reception buffer, read per page */
struct db_info {
	uint8_t pad_00[4];
	uint8_t weather_icon;                    /* 0 / 0xff = none */
	int8_t temperature;                      /* Celsius */
	uint8_t pad_06;
	uint8_t new_msg_count;
	uint8_t pad_08[0x57];
	uint8_t date_format;                     /* 0 = mm/dd, 1 = dd-mm, else dd/mm */
	uint8_t low_power;                            /* 1 = show the 0x42 icon */
	uint8_t pad_61[4];
	uint8_t display_mode;
	uint8_t pane_mode;
	uint8_t calendar_disp_mode;
	uint8_t pad_68;
	uint8_t stocks_disp_mode;
	uint8_t news_disp_mode;
	uint8_t citywalk_disp_mode;
	uint8_t pad_6c;
	uint16_t citywalk_x;
	uint16_t citywalk_y;
	uint8_t citywalk_state;
	uint8_t pad_72;
	uint8_t dashboard_on;
} __packed;

/* screen payload buffer, read per page */
union screen_payload {
	uint8_t buf[0x5dc];
	struct db_info db;                       /* dashboard */
	struct {
		uint8_t pad_00;
		uint8_t ui_action;               /* page action / step */
	} __packed gui;                          /* IMU pitch page (horiz_pitch_cfg) */
} __packed;

/* ------------------------------------------------------------------ IPC */

struct ipc_ep_cfg {
	uint8_t id;
	const char *name;
	int (*recv_cb)(struct GlassesState *gs, const uint8_t *data, size_t len);
};

#define IPC_RECEIVER_MAX 22

/* filled by ipc_host.c */
struct ipc_service_context {
	uint32_t f_00;
	int count;
	struct ipc_ep_cfg *receivers[IPC_RECEIVER_MAX];
	int (*send)(const void *data, size_t len);
	int (*register_recv_cb)(struct ipc_ep_cfg *ep);
};

/* ------------------------------------------------------------------ BLE */

/*
 * One notification: the ANCS record being received
 * (ble_context.notif) and the entries of g_arrMsgContent (notification.c).
 */
struct notif_msg {
	uint32_t recv_time;
	uint32_t start_show_time;
	uint32_t uid;                            /* uidTail */
	uint8_t pos;
	uint8_t sync_state;                      /* master/slave display sync, 0..4 */
	uint8_t busy;
	uint8_t read: 1;                        /* bit 0 */
	uint8_t state: 7;                       /* bits 1..7 */
	char app_identifier[32];
	char display_name[32];
	char title[32];
	char subtitle[32];
	char message[256];
	char date[32];
	uint32_t action;
};

/* the master/slave ESB sync sends a notification as two 0xda-byte halves */
#define NOTIF_MSG_HALF (sizeof(struct notif_msg) / 2)

struct ble_context {
	int (*init_cb)(struct ble_context *ctx);
	int (*write)(const uint8_t *data, uint16_t len); /* a report packet (report.h) */
	uint8_t charging;
	struct notif_msg notif;
	struct k_sem ancs_get_attr_data_sem;
	struct k_sem ancs_get_attr_req_sem;
	struct k_sem rx_sem;
	struct k_sem tx_sem;
	uint8_t receiver_thd_is_running;
	uint8_t restart_adv;
	uint8_t connected;
	uint8_t send_enabled;
	uint8_t security_pending;
	uint32_t last_rx_time;
	uint32_t connected_time;
};

/* ------------------------------------------------------------------ SPI / panel */

/* spi_interface_t */
struct spi_master_ctx {
	int (*init_cb)(struct spi_master_ctx *ctx);
	int (*deinit_cb)(struct spi_master_ctx *ctx);
	int (*xfer_cb)(struct spi_master_ctx *ctx, const uint8_t *tx, size_t tx_len, uint8_t *rx,
		       size_t rx_len);
	nrfx_spim_t spim;
	uint32_t is_initialized;
	union {
		uint8_t pins[4];
		struct {
			uint8_t bus;             /* 3 or 4 */
			uint8_t sck;
			uint8_t mosi;
			uint8_t miso;
		};
	};
	uint8_t ss;
	uint8_t speed_mhz;
	uint8_t xfer_done;
};

struct flash_ops {
	uint32_t f_0;
	void (*fn)(struct flash_ops *ops);
};

/*
 * Rows of the frame buffer: the G2's canvas height (HUB_CANVAS_H). The panel has PANEL_ROWS
 * (panel.h); the buffer is shown in a window of it (panel_window_update()).
 */
#define PANEL_FB_ROWS 288

/* display position levels (struct jbd_panel_context) */
#define PANEL_HEIGHT_LEVEL_MAX       12
#define PANEL_DISTANCE_LEVEL_MAX     2
/* the levels nearest to the G1's default gears (height 3, distance 3) */
#define PANEL_HEIGHT_LEVEL_DEFAULT   4
#define PANEL_DISTANCE_LEVEL_DEFAULT 1

struct jbd_panel_context;
typedef int (*panel_cb_t)(struct jbd_panel_context *c);

struct jbd_panel_context {
	panel_cb_t init_cb;
	panel_cb_t suspend_cb;
	panel_cb_t resume_cb;
	panel_cb_t off_cb;
	panel_cb_t on_cb;
	int (*default_task)(struct jbd_panel_context *c, int screen_id, void *ctx);
	void (*draw_image_cb)(struct jbd_panel_context *c);
	void *(*clear_cb)(struct jbd_panel_context *c);
	int (*set_brightness_cb)(struct jbd_panel_context *c, uint8_t level);
	uint8_t *panel_buffer[PANEL_FB_ROWS];    /* frame buffer row pointers */
	uint8_t *current_buffer;
	/*
	 * Where the frame buffer is on the panel and where the screens draw in it, all set by
	 * panel_window_update() (ui_raster_height.c). The names of the first two are swapped:
	 * current_row is the panel column of frame-buffer column 0 (always 0), current_column
	 * the panel row of frame-buffer row 0.
	 */
	uint32_t current_row;
	uint32_t current_column;
	int16_t origin_x;                        /* gui_screen_x_offset() */
	int16_t origin_y;                        /* gui_screen_y_offset() */
	uint32_t current_buffer_size;
	/*
	 * The display position the app sets, as a G2 counts it (g2_setting yCoordinateLevel,
	 * xCoordinateLevel): the height, 0 (lowest) .. PANEL_HEIGHT_LEVEL_MAX, 16 panel rows a
	 * level, and the distance, 0 .. PANEL_DISTANCE_LEVEL_MAX, 8 panel columns a level in
	 * opposite directions on the two lenses.
	 */
	uint8_t height_level;
	uint8_t distance_level;
	/*
	 * The G1's position gears (height 0..8, distance 1..9) as the settings record holds
	 * them. Nothing applies them any more: the levels above are derived from them once
	 * (settings_records.c) and they are stored back as they were read.
	 */
	uint8_t raster_height_offset;
	uint8_t canvas_distance_gear;
	uint32_t init_done;
	uint32_t f_360;
	uint8_t voltage;
	uint8_t panel_brightness_level;
	uint8_t last_synced_brightness;
	uint8_t applied_brightness;
	union {
		uint16_t brightness_lum[4];
		struct {
			uint16_t brightness_max;
			uint16_t lum_base_0;
			uint16_t lum_base_1;
			uint16_t lum_gear;
		};
	};
	uint8_t brightness_percent;
	uint8_t app_brightness;          /* the phone's level 2..100 as written (G2 settings), 0: none */
	uint8_t brightness_calibration;  /* G2 calibration 0..10: left lens bits 0-3, right 4-7 */
	struct spi_master_ctx *spi_callbacks;
};

/* ------------------------------------------------------------------ IMU / light */

/* imu_fusion_context */
struct imu_ctx {
	uint8_t mode;
	int thr_low;
	int thr_high;
	uint8_t level;                           /* wakeup angle */
	uint8_t wear;
	uint8_t inited;
	uint8_t thread_running;
	uint32_t sample_period_ms;
	const struct device *dev;
	struct sensor_value odr;
	struct ahrs fusion;
	uint8_t dof3_enable;
	int ref;
	int base;                                /* user horizontal pitch */
	int div;
	int (*init_cb)(struct imu_ctx *c);
	int (*deinit_cb)(struct imu_ctx *c);
	int (*get_cb)(struct imu_ctx *c);
	void (*set_cb)(struct imu_ctx *c, uint32_t val);
};

struct opt3007_context {
	int (*init_cb)(struct opt3007_context *ctx);
	int (*read_cb)(int arg);
	int ready;
	uint32_t lux_base_max;
	uint8_t auto_brightness;
};

/* ------------------------------------------------------------------ storage */

/* settings backend */
struct local_store {
	int status;
	int (*write)(const char *key, const void *val, size_t len);
	int (*load)(void);
	void (*del)(const char *key);
};

struct pk7 {
	uint32_t a;
	uint16_t b;
	uint8_t c;
} __packed;

struct triple {
	uint32_t v[3];
};

/* ------------------------------------------------------------------ feature blocks */

/* GlassesState->dashboard_ts (persisted as the "dashboard_ts" setting) */
/* dashboard_ts_context.dashboard_hold: the phone had the dashboard opened (a settings write
 * made while nothing was displayed). Unlike 1 it leaves the taps alone (ui/input.c), and it
 * ends with the dashboard (ui/screen_task.c). */
#define DASHBOARD_HOLD_PHONE 2

/* GlassesState.dashboard_auto_close: what a G2 has before the app sets one, and its value
 * for "never" */
#define DASHBOARD_AUTO_CLOSE_DEFAULT 10
#define DASHBOARD_AUTO_CLOSE_NEVER   0xff55

struct dashboard_ts_context {
	uint32_t ts;
	uint8_t weather_icon;
	uint8_t temperature;
	uint64_t ms_ts;                          /* uptime ms base */
	uint8_t retained_buf_a[0x25];
	uint8_t retained_buf_b[0x2a];
	uint8_t temp_unit;                       /* 0 = Celsius, else Fahrenheit */
	uint8_t time_disp_mode;                  /* 1 = 12h */
	uint8_t date_format;
	uint8_t low_power;
	uint8_t retained_a;
	uint8_t retained_b;
	uint8_t pad_63;
	uint8_t retained_c;
	uint8_t disp_mode;
	uint8_t area;                            /* custom display area */
	uint8_t sched_mode;
	uint8_t sched_num;
	uint8_t stocks_mode;
	uint8_t news_mode;
	uint8_t citywalk_mode;
	uint8_t citywalk_bg_param;
	uint16_t arrow_x;                        /* citywalk arrow offset */
	uint16_t arrow_y;
	uint8_t citywalk_state;
	uint8_t dashboard_hold;
	uint8_t dashboard_on;
	uint8_t exit_pending;
} __packed;

/* GlassesState->bitmap_info */
struct bitmap_show_info {
	uint8_t enable;
	uint8_t sync_pending;
	uint8_t mode;
	int64_t deadline;
} __packed;

/* GlassesState->onboarding (cleared by init_onboarding_info) */
struct onboarding_ctx {
	uint8_t active;
	uint8_t action;                          /* 0: the binding tip */
	uint8_t sub_step;                        /* its language */
	uint64_t ts;                             /* k_uptime_get() of the last step change */
	uint8_t saved_brightness;
} __packed;

/* ------------------------------------------------------------------ GlassesState */

#define HORIZ_PITCH_CFG_SIZE 2

struct GlassesState {
	uint8_t is_master;                       /* 1 master (left), 2 slave */
	uint8_t work_mode;                       /* 1 / 8: busy / 9 */
	uint8_t esb_channel;
	uint8_t esb_master_addr;
	uint8_t esb_slave_addr;
	struct k_sem ipc_sem;
	struct k_sem sem_1;
	struct k_sem sem_2;
	struct k_sem screen_on_sem;
	struct k_sem main_sem;
	struct k_sem dashboard_position_sem;
	struct k_sem sem_7;
	struct k_sem touch_sem;

	/* ESB link state; the 11 bytes from esb_hdr to date_ts go to the slave with every sync
	 * packet (sync_to_slave()) */
	uint8_t esb_block;
	struct esb_hdr esb_hdr;
	uint8_t esb_arg1;
	uint8_t esb_arg2;                        /* panel brightness level */
	uint8_t esb_up_id;                       /* always 0 */
	uint8_t esb_down_id;                     /* onboarding sub-step */
	uint8_t esb_up_recving;                  /* always 0 */
	uint8_t esb_down_recving;                /* always 0 */
	uint32_t date_ts;
	union {
		struct esb_sync_pkt sync;        /* last sync package */
		struct {
			struct esb_hdr sync_hdr;
			uint8_t dashboard_mode; /* = sync.screen_id */
			uint16_t sync_canvas_x;
			uint16_t sync_canvas_y;
			uint8_t sync_seq;
			uint8_t stay_time_left_s;
			uint8_t unknown_task_count;
			uint8_t unread_msg_num;
			uint8_t battery_min;
			struct msg_status sync_status;
			uint8_t sync_flags;
			uint8_t sync_data[4];
		} __packed;
	};
	uint8_t esb_down_seq;
	uint8_t esb_dir;
	uint8_t esb_screen_id;
	struct {
		uint16_t v;
	} __packed buf_len;
	union screen_payload ui;
	struct esb_pkt esb_pkt;

	/* IPC (net core) */
	struct ipc_ep_cfg ipc_ep[4];
	struct ipc_service_context ipc_ctx;

	struct ble_context ble_context;
	struct spi_master_ctx spi;
	struct flash_ops flash_ops;
	struct jbd_panel_context panel;
	struct imu_ctx imu;
	struct opt3007_context opt3007_context;

	/* ambient light -> brightness */
	union {
		uint32_t lux_base[3];
		struct {
			int lux_base_low;
			int lux_base_mid;
			int lux_base_high;
		};
	};
	uint32_t lux_base_spare;
	int luminance_curve;
	int luminance_curve_a1;
	float lux_k_min;
	float lux_k_max;

	/* battery */
	union {
		uint8_t battery_info[4];
		struct {
			uint8_t battery_left;    /* own soc */
			uint8_t battery_right;
			uint8_t battery_soc_flag;
			uint8_t f_fc7;
		};
	};
	uint8_t battery_voltage;
	uint8_t battery_current;
	uint8_t battery_temp;
	int8_t battery_current_ma;
	int16_t battery_temp_x100;

	struct fw_ver master_fw_ver;
	struct fw_ver fw_ver;
	uint8_t master_mac[6];
	uint8_t slave_mac[6];
	uint8_t suspend_state;
	uint8_t panel_on;
	uint8_t screen_on;
	uint8_t display_mode;

	/* per-feature contexts */
	struct dashboard_ts_context *dashboard_ts;
	struct bitmap_show_info *bitmap_info;
	struct onboarding_ctx *onboarding;
	uint8_t *raster_height_cfg;
	uint8_t *horiz_pitch_cfg;                /* HORIZ_PITCH_CFG_SIZE bytes */
	void (*switch_to_dfu_cb)(struct k_sem *sem);
	int (*flash_read)(struct GlassesState *gs, uint32_t addr, void *buf, size_t len);
	int (*flash_write)(struct GlassesState *gs, uint32_t addr, const void *buf, size_t len);
	int (*flash_erase)(struct GlassesState *gs, uint32_t addr, size_t len);
	struct local_store store;
	int dashboard_cmd;
	int first_enter_flag;
	struct msg_status *task_status;
	uint8_t bt_state;
	uint8_t pending;                         /* refresh flags */
	uint8_t sync_ack;
	uint16_t module_mask;                    /* bit 7: BLE connected to the app */
	int64_t last_sync_ts;
	uint8_t phone_is_ios;
	union {
		bt_addr_le_t bonded_addr;
		struct pk7 bonded_addr_raw;      /* storage copies it in 3 parts */
	};
	union {
		uint16_t bond_flags;             /* main.c clears both at once */
		struct {
			uint8_t bonded;
			uint8_t force_bind;
		};
	};
	uint16_t canvas_x;
	uint16_t canvas_y;
	int32_t aw_diff;                         /* touch diff */
	int accel[3];
	uint8_t comflag;
	uint8_t ext_flash_ok;
	uint16_t flash_page_count;
	uint8_t mic_nocompress;

	/* charger */
	uint8_t aging_test_count;
	uint8_t aging_start_soc;
	uint32_t aging_start_uptime_s;
	uint32_t aging_elapsed_s;
	uint32_t aging_charge_time_s;
	uint32_t aging_discharge_time_s;
	union {
		uint16_t aging_discharge_step_s[6];
		struct triple aging_discharge_step_raw;
	};
	uint8_t aging_touch_count;
	uint32_t aging_charge_check_count;
	uint8_t aging_charge_check_result;
	uint8_t aging_no_charge_count;
	uint8_t check_mode;
	uint8_t message_mode;
	uint8_t message_stay_time;
	/* how long the dashboard stays up, as the phone set it (module configure, 0x20): s,
	 * DASHBOARD_AUTO_CLOSE_NEVER for no limit */
	uint32_t dashboard_auto_close;
	uint8_t charge_limit_upper;
	uint8_t charge_limit_lower;

	uint8_t double_tap_customize;
	uint8_t double_tap_dashboard_on;
	union {
		struct u8pair {
			uint8_t a;
			uint8_t b;
		} f_1246_pair;                   /* settings record copies both */
		struct {
			uint8_t longpress_tap_customize;
			uint8_t head_up_mic_disabled;
		};
	};
} __aligned(8);

struct GlassesState *get_dashboard_state(void);

#endif /* G1_GLASSES_STATE_H_ */
