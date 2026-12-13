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

#include "../ahrs/ahrs.h"
#include "../ble/ble_cmd.h"
#include <nrfx_spim.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>

struct GlassesState;

/* pointees of the per-feature context pointers, defined by their owners */
struct schedule_notif;

/*
 * Screen id: the UI application that owns the displays (GlassesState->dashboard_mode).  The
 * master sends it to the slave in every sync package; a persist task is named by the id of
 * its screen (struct msg_status).  screen_task_dispatch() runs the screen's state machine,
 * ui_task_handler() its page.
 */
enum screen_id {
  SCREEN_IDLE = 0,
  SCREEN_WAIT_BOW_HEAD = 1,   /* displays off until the head comes down again */
  SCREEN_COUNTDOWN = 2,        /* countdown timer */
  SCREEN_DEMO_IMAGE = 3,       /* demo image of the production test and the silent mode */
  SCREEN_NOTIFICATION = 4,     /* a notification's text */
  SCREEN_NEW_MESSAGE = 5,      /* "new message" hint */
  SCREEN_DASHBOARD = 6,
  SCREEN_BITMAP = 7,           /* "do not disturb" bitmap */
  SCREEN_SCHEDULE = 8,         /* schedule reminder */
  SCREEN_TELEPROMPTER = 9,
  SCREEN_NAVIGATION = 10,
  SCREEN_TRANSLATE = 11,
  SCREEN_QUICKNOTE = 12,
  SCREEN_GYRO = 13,            /* yaw / pitch / roll read-out */
  SCREEN_ONBOARDING = 14,
  SCREEN_RASTER_HEIGHT = 15,   /* raster height / canvas distance adjustment */
  SCREEN_EVEN_AI = 16,
  SCREEN_SET_IMU_PITCH = 17,   /* head-up angle calibration */
  SCREEN_PROMPT_INFO = 18,
  SCREEN_TRANSCRIBE_INFO = 19,
  SCREEN_EVEN_AI_V2_INFO = 20,
} __packed;
BUILD_ASSERT(sizeof(enum screen_id) == 1);

/*
 * Status of the persist task (struct msg_status.status): set_persistent_task() sets it, the master
 * sends it to the slave in every sync package.
 */
enum task_status {
  TASK_NONE = 0,    /* after boot, until the screen state machine has entered idle */
  TASK_STOP = 1,
  TASK_RUNNING = 2,
  TASK_PAUSED = 3,
} __packed;
BUILD_ASSERT(sizeof(enum task_status) == 1);

/*
 * Operating mode (GlassesState->work_mode, settings key "runtime_mode"): what change_work_mode()
 * keeps powered, one row of its module switch per id.  The ids 2 to 6 are the vendor's own
 * MODE_*_ID log names; 1 is the state IS_DFU() and the DFU timeout count key on, 7 the only id
 * that calls set_shipmode() instead of switching modules, and 8 and 9 the network core's power off
 * in try_enter_low_power_mode() and its release.  While the mode is INIT, update_work_module()
 * only records the module mask and does not touch the hardware.
 */
enum work_mode {
  WORK_MODE_INIT = 0,                /* boot: every module on, module changes not applied */
  WORK_MODE_DFU = 1,                 /* firmware upgrade over BLE; displays and sensors off */
  WORK_MODE_NORMAL_RUN = 2,          /* worn, a screen task running */
  WORK_MODE_NORMAL_STANDBY = 3,      /* worn, no task: panel off, IMU on */
  WORK_MODE_NORMAL_LOW_POWER = 4,    /* not worn, out of the box */
  WORK_MODE_CHARGING_RUN = 5,        /* in the box, lid open */
  WORK_MODE_CHARGING_LOW_POWER = 6,  /* in the box, lid closed */
  WORK_MODE_SHIPMODE = 7,            /* set_shipmode(1); no module changes */
  WORK_MODE_NETCORE_OFF = 8,         /* deep low power: all off, the network core forced off */
  WORK_MODE_NETCORE_WAKE = 9,        /* leaving that state; the panel stays off */
  WORK_MODE_UNSET = 0xff,            /* written before the first change_work_mode() */
} __packed;
BUILD_ASSERT(sizeof(enum work_mode) == 1);

/*
 * Language of the glasses' own texts (CURRENT_LANGUAGE.language): the id the phone sends with
 * Language Set (0x3D), data[5].  Translate Control (0x1C) names its two languages with the same ids.
 * Only the first seven and Italian have string tables (get_string_in_language()); the others are
 * known by the two-letter codes of the translate screen.
 */
enum language {
  LANGUAGE_CHINESE = 1,
  LANGUAGE_ENGLISH = 2,
  LANGUAGE_JAPANESE = 3,
  LANGUAGE_KOREAN = 4,
  LANGUAGE_FRENCH = 5,
  LANGUAGE_GERMAN = 6,
  LANGUAGE_SPANISH = 7,
  LANGUAGE_RUSSIAN = 8,
  LANGUAGE_DUTCH = 9,
  LANGUAGE_NORWEGIAN = 10,
  LANGUAGE_DANISH = 11,
  LANGUAGE_SWEDISH = 12,
  LANGUAGE_FINNISH = 13,
  LANGUAGE_ITALIAN = 14,
  LANGUAGE_ARABIC = 15,
  LANGUAGE_HINDI = 16,
  LANGUAGE_BENGALI = 17,
  LANGUAGE_CANTONESE = 18, /* "HK" */
  LANGUAGE_POLISH = 19,
  LANGUAGE_CZECH = 20,
  LANGUAGE_TURKISH = 21,
  LANGUAGE_PORTUGUESE = 22,
  LANGUAGE_UKRAINIAN = 23, /* "UK" */
  LANGUAGE_GREEK = 24,     /* "EL" */
  LANGUAGE_HUNGARIAN = 25,

  /* the ids the setting store accepts */
  LANGUAGE_FIRST = LANGUAGE_CHINESE,
  LANGUAGE_LAST = LANGUAGE_HUNGARIAN,
} __packed;
BUILD_ASSERT(sizeof(enum language) == 1);

/* ------------------------------------------------------------------ ESB */

/*
 * Sync command: what the master's sync package (struct esb_sync_pkt.hdr.cmd, sent by sync_to_slave()) asks
 * the slave arm to do.  The vendor's SYNC_DISPLAY_CMD_* set.
 */
enum sync_cmd {
  SYNC_CMD_DATA = 0,                  /* the package's screen data: draw it */
  SYNC_CMD_SUSPEND = 1,               /* displays off */
  SYNC_CMD_RESUME = 2,                /* displays on again; no sender */
  SYNC_CMD_SHIPMODE = 3,              /* battery empty: power off */
  SYNC_CMD_NOT_DISTURB_ENTER = 4,     /* silent mode on */
  SYNC_CMD_NOT_DISTURB_EXIT = 5,      /* silent mode off */
  SYNC_CMD_SUBCMD = 6,                /* arg[0] names a feature's command, arg[1..] are its arguments */
  SYNC_CMD_MESSAGE_SIGNAL = 7,        /* sync_message_signal_to_slave(): arg[0] is the signal */
  SYNC_CMD_EXIT_TASK = 8,             /* close the running screen; arg[0] != 0 also expires the shown message */
  SYNC_CMD_CONFIRM_NOTIFY_FIRST = 10, /* first half of the notification arg[0..3] (uid) arrived; the vendor's
                                       * SYNC_DISPLAY_CMD_COMFIRM_NOTIFY_FIRST */
  SYNC_CMD_CONFIRM_NOTIFY_END = 11,   /* second half arrived: the notification is complete */
  SYNC_CMD_STATUS = 12,               /* only the package's status fields, nothing to draw; arg[0] == 11 adds the
                                       * canvas distance and raster height gears */
  SYNC_CMD_EVEN_AI_START = 13,        /* open the Even AI screen */
  SYNC_CMD_EVEN_AI_MIC_ON = 14,       /* Even AI: the app opened the microphone */
  SYNC_CMD_EVEN_AI_MIC_OFF = 15,      /* Even AI: the microphone was stopped */
  SYNC_CMD_EVEN_AI_NETWORK_ERROR = 16,
  SYNC_CMD_EVEN_AI_SHOW_IMAGE = 17,   /* Even AI: show the uploaded image */
  SYNC_CMD_EVEN_AI_SHOW_TEXT = 18,    /* Even AI: show the text alone */
  SYNC_CMD_NONE = 19,                 /* no command: sync_to_slave()'s last command before the first one */
} __packed;
BUILD_ASSERT(sizeof(enum sync_cmd) == 1);

/*
 * Slave command: what a package of the slave arm (struct esb_pkt.cmd, sent by sync_to_master()) tells the
 * master.
 */
enum slave_cmd {
  SLAVE_CMD_STATUS = 1,              /* the package's status fields only, sent periodically */
  SLAVE_CMD_EXIT_TASK = 4,           /* double tap on the slave arm: close the running screen */
  SLAVE_CMD_SHIPMODE = 5,            /* battery empty: power off */
  SLAVE_CMD_QUICKNOTE_LONGPRESS = 6, /* subcmd 1: long press began, 0: it ended */
  SLAVE_CMD_DOUBLE_CLICK = 7,        /* double tap on the slave arm that opens or closes the dashboard */
  SLAVE_CMD_NOT_DISTURB_ENTER = 8,   /* silent mode on */
  SLAVE_CMD_NOT_DISTURB_EXIT = 9,    /* silent mode off */
  SLAVE_CMD_MSG_KEY = 10,            /* send_msg_key_to_master(): tap on the slave arm for the messages */
  SLAVE_CMD_NOTIFY_FIRST = 12,       /* carries the first half of a notification (struct notif_msg) */
  SLAVE_CMD_NOTIFY_END = 13,         /* carries the second half */
  SLAVE_CMD_SUBCMD = 14,             /* subcmd names a feature's command, value is its argument */
  SLAVE_CMD_EVEN_AI_START = 15,      /* the slave arm asks to open Even AI */
  SLAVE_CMD_EVEN_AI_MIC_OFF = 16,    /* Even AI: the slave arm asks to stop the microphone */
  SLAVE_CMD_EVEN_AI_V2_ACTION = 17,  /* Even AI v2: EVENAI_ACTION_LONG_PRESS_REQUEST and its action status */
} __packed;
BUILD_ASSERT(sizeof(enum slave_cmd) == 1);

/*
 * Head attitude found by the IMU thread (struct imu_ctx.mode).  The master sends it to the slave in
 * every sync package (hdr.dir); the navigation screen keeps its own copy.
 */
enum imu_attitude {
  IMU_ATTITUDE_BOW_HEAD = 1, /* the head is down */
  IMU_ATTITUDE_LOOK_UP = 2,  /* the head is up at the wake-up angle */
} __packed;
BUILD_ASSERT(sizeof(enum imu_attitude) == 1);

/* first byte of every ESB package */
struct esb_hdr {
  uint8_t cmd: 6;                          /* in a sync package: enum sync_cmd */
  uint8_t dir: 2;                          /* in a sync package: enum imu_attitude */
};

struct msg_status {
  uint32_t task;                           /* enum screen_id of the persist task */
  enum task_status status;
} __packed;

struct fw_ver {
  uint8_t major;
  uint8_t minor;
  uint8_t patch;
};

/* sync package sent by the master */
struct esb_sync_pkt {
  struct esb_hdr hdr;
  enum screen_id screen_id;                /* GlassesState->dashboard_mode */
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
  uint8_t cmd;                             /* enum slave_cmd | 0x80 */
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

/*
 * Secondary pane of the dashboard, the vendor's "custom display area": what the full and the dual
 * dashboard show beside the clock.  The phone chooses it with Dashboard Set (0x06) sub-command
 * PANE_MODE and names it again in the data of every pane (struct dashboard_ts_context.area); the page
 * gets it as db_info.pane_mode and reports it in the Status (0x22) packets.  Any other value the
 * phone sends leaves the pane empty.
 */
enum dashboard_pane {
  DASHBOARD_PANE_NOTES = 0,    /* quick notes */
  DASHBOARD_PANE_STOCK = 1,
  DASHBOARD_PANE_NEWS = 2,
  DASHBOARD_PANE_CALENDAR = 3,
  DASHBOARD_PANE_MAP = 4,      /* citywalk canvas */
} __packed;
BUILD_ASSERT(sizeof(enum dashboard_pane) == 1);

/* reception buffer (GlassesState->ui), read per page */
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
  enum dashboard_pane pane_mode;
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

/* screen payload buffer GlassesState->ui, read per page */
union screen_payload {
  uint8_t buf[0x5dc];
  struct db_info db;                       /* dashboard */
  struct {
    float yaw;
    float pitch;
    float roll;
  } __packed ypr;                          /* gyro template / imu tx */
  struct ui_timer_payload {
    uint32_t seconds;
    uint8_t state;
  } __packed timer;                        /* template timer screen */
  struct {
    uint8_t pad[7];
    uint8_t count;
  } __packed new_msg;
  struct {
    uint8_t pad_00;
    uint8_t ui_action;               /* page action / step */
    uint8_t show_clock;
    uint8_t ui_status;               /* page sub-state (even_ai_v2) */
    uint8_t page_flags;              /* bit0: animated icon */
    uint8_t dark_cnt;
    uint8_t pad_06[2];
    char text[1];
    uint8_t pad_09[7];
    char ai_text[1];                 /* even_ai_v2 text */
  } __packed gui;                          /* gui pages */
  struct {
    uint8_t longpress_req;
    uint8_t sub_mode;
    uint8_t page;
    uint8_t status;
    uint8_t mode;
    uint8_t scroll_line;
    uint8_t pad_06[2];
    char text[0x5d4];
  } __packed qn;                           /* quicknote */
  struct {
    uint8_t status;
    uint8_t sub_status;              /* read under screen_payload_mutex */
    uint8_t pad_02[2];
    uint8_t percent;
    uint8_t hide_bar;
    uint8_t page;
    char text[0x1e0];
    uint16_t text_len;
  } __packed ai;                           /* even AI */
  struct {
    uint8_t work_mode;
    uint8_t cmd;
    uint8_t pad_02[8];
    uint8_t status;
    uint8_t pad_0b;
    int8_t countdown;
    uint8_t percent;
    uint16_t dark_lines;
    uint8_t suspend;
    int32_t suspend_time;
    uint8_t pad_15[2];
    char text[0x200];
  } __packed tp;                           /* teleprompter */
  struct trans_info {
    uint8_t translation_type;        /* 1-based language index */
    uint8_t original_type;
    uint8_t suspend_en;
    uint8_t mode;
    uint8_t pad_04[2];
    char text[0x1e0];
  } __packed trans;                        /* translate (written by the BLE handler) */
  struct nav_page {
    uint8_t running;
    uint8_t direction;
    uint8_t pad_02[5];
    enum imu_attitude imu_action_status;
    uint16_t pos_x;                  /* position on the panoramic map */
    uint16_t pos_y;
    uint8_t pad_0c;
    char total_time[0x18];
    char total_distance[0x18];
    char road[0x40];
    char distance[0x18];
    char speed[0x1c];
    uint32_t map_size;               /* overview map size (0x1210 = raw) */
  } __packed nav;                          /* navigation (struct nav_page) */
  struct {
    uint8_t pad_00[0xae];
    uint8_t status;                  /* 1 arriving, 2 arrived */
    uint8_t pad_af[6];
    char text[0x527];
  } __packed nav_arrived;                  /* navigation, arrival page */
} __packed;

/* GlassesState->dash_buf: dashboard data received with cmd 0x4e */
#define DASH_DATA_LEN 0x1e0

struct dash_data_buf {
  uint8_t type;
  uint8_t screen_status;
  uint16_t char_pos;                            /* big endian in the packet */
  uint8_t scroll_pct;
  uint8_t page_count;
  uint8_t seq;
  uint8_t data[DASH_DATA_LEN];
  uint16_t len;
} __packed;

/*
 * What the Even AI v2 page shows (struct evenai_buf.sub; the page reads it as ui.gui.ui_action), with
 * action_status as its detail.  The phone sets WAKEUP with Even AI (0x54) mode 1 and LISTEN .. COMMAND
 * with the text sub-commands of the same numbers; the two long press values are the glasses' own.
 */
enum evenai_action {
  EVENAI_ACTION_NONE = 0,               /* nothing to show yet: the page does not open */
  EVENAI_ACTION_WAKEUP = 1,
  EVENAI_ACTION_LISTEN = 2,
  EVENAI_ACTION_ANSWER = 3,
  EVENAI_ACTION_COMMAND = 4,
  EVENAI_ACTION_LONG_PRESS_REQUEST = 6, /* touchpad of the slave arm held: the slave sends it to the master
                                         * (SLAVE_CMD_EVEN_AI_V2_ACTION), which answers with LONG_PRESS on
                                         * both arms; action_status 1: no phone, 2: phone connected */
  EVENAI_ACTION_LONG_PRESS = 7,         /* the long press page: "Bluetooth disconnected" (action_status 1) or
                                         * "Even AI listening... / Release to Finish Recording" (2) */
} __packed;
BUILD_ASSERT(sizeof(enum evenai_action) == 1);

/* GlassesState->evenai_buf (cmd 0x54) */
struct evenai_buf {
  uint8_t state;
  enum evenai_action sub;
  uint8_t wakeup_arg;
  uint8_t action_status;
  uint8_t scroll_line;
  uint8_t scroll_pct;
  int64_t ts;
  uint16_t len;
  uint8_t data[0x200];
} __packed;

/* GlassesState->transcribe_buf (cmd 0x52 / 0x53) */
struct transcribe_buf {
  bool running;
  uint8_t f_1;
  uint8_t mode;
  uint8_t status;
  uint8_t flags;
  uint8_t dark_lines;
  uint16_t len;
  uint8_t data[0x200];
};

/* GlassesState->quicknote_show_info */
struct quicknote_show_info {
  uint8_t longpress_req;
  uint8_t enable;
  uint8_t started_by_app;
  uint8_t action;
  uint8_t result_code;
  uint8_t scroll_line;
  uint16_t len;
  uint8_t data[0x14a];
};

/* ------------------------------------------------------------------ IPC */

struct ipc_ep_cfg {
  uint8_t id;
  const char* name;
  int (*recv_cb)(struct GlassesState* gs, const uint8_t* data, size_t len);
};

#define IPC_RECEIVER_MAX 22

/* GlassesState->ipc_ctx, filled by ipc_host.c */
struct ipc_service_context {
  uint32_t f_00;
  int count;
  struct ipc_ep_cfg* receivers[IPC_RECEIVER_MAX];
  int (*send)(const void* data, size_t len);
  int (*register_recv_cb)(struct ipc_ep_cfg* ep);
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
#define NOTIF_MSG_HALF (sizeof(struct notif_msg) / 2U)

struct ble_context {
  int (*init_cb)(struct ble_context* ctx);
  int (*write)(const uint8_t* data, uint16_t len);
  uint8_t* tx_buf;                         /* malloc(0x2b8) */
  uint32_t tx_len;
  uint8_t charging;
  struct notif_msg notif;
  struct k_sem ancs_get_attr_data_sem;
  struct k_sem ancs_get_attr_req_sem;
  struct k_sem rx_sem;
  struct k_sem tx_sem;
  uint8_t receiver_thd_is_running;
  uint8_t* small_buf;                      /* packets of up to BLE_SMALL_PKT_MAX bytes */
  uint8_t rx_data[0x100];
  uint32_t rx_len;
  uint32_t rx_pending;
  uint32_t small_len;
  uint8_t restart_adv;
  uint8_t connected;
  uint8_t send_enabled;
  uint8_t security_pending;
  uint32_t last_rx_time;
  uint32_t connected_time;
};

/* ------------------------------------------------------------------ SPI / panel */

/* spi_interface_t (GlassesState->spi) */
struct spi_master_ctx {
  int (*init_cb)(struct spi_master_ctx* ctx);
  int (*deinit_cb)(struct spi_master_ctx* ctx);
  int (*xfer_cb)(struct spi_master_ctx* ctx, const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len);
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
  void (*fn)(struct flash_ops* ops);
};

#define PANEL_FB_ROWS 200

struct jbd_panel_context;
typedef int (*panel_cb_t)(struct jbd_panel_context* c);

/* GlassesState->panel */
struct jbd_panel_context {
  panel_cb_t init_cb;
  panel_cb_t suspend_cb;
  panel_cb_t resume_cb;
  panel_cb_t off_cb;
  panel_cb_t on_cb;
  int (*default_task)(struct jbd_panel_context* c, enum screen_id screen_id, void* ctx);
  void (*draw_image_cb)(struct jbd_panel_context* c);
  void* (*clear_cb)(struct jbd_panel_context* c);
  int (*set_brightness_cb)(struct jbd_panel_context* c, uint8_t level);
  uint8_t* panel_buffer[PANEL_FB_ROWS];    /* frame buffer row pointers */
  uint8_t* current_buffer;
  uint32_t current_row;
  uint32_t current_column;
  uint32_t current_buffer_size;
  uint8_t raster_height_offset;
  uint8_t canvas_distance_gear;
  uint32_t y_offset;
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
  struct spi_master_ctx* spi_callbacks;
};

/* ------------------------------------------------------------------ IMU / light */

/* imu_fusion_context (GlassesState->imu) */
struct imu_ctx {
  enum imu_attitude mode;
  uint32_t on;
  int thr_low;
  int thr_high;
  uint8_t level;                           /* wakeup angle */
  uint8_t wear;
  uint8_t inited;
  uint8_t thread_running;
  uint32_t sample_period_ms;
  const struct device* dev;
  struct sensor_value odr;
  struct ahrs fusion;
  uint8_t dof3_enable;
  int ref;
  int base;                                /* user horizontal pitch */
  int div;
  int (*init_cb)(struct imu_ctx* c);
  int (*deinit_cb)(struct imu_ctx* c);
  int (*get_cb)(struct imu_ctx* c);
  void (*set_cb)(struct imu_ctx* c, uint32_t val);
};

/* GlassesState->opt3007_context */
struct opt3007_context {
  int (*init_cb)(struct opt3007_context* ctx);
  int (*read_cb)(int arg);
  int ready;
  uint32_t lux_base_max;
  uint8_t auto_brightness;
};

/* ------------------------------------------------------------------ storage */

/* settings backend (GlassesState->store) */
struct local_store {
  int status;
  int (*write)(const char* key, const void* val, size_t len);
  int (*load)(void);
  void (*del)(const char* key);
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
  enum dashboard_pane area;                /* custom display area */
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

/* GlassesState->countdown_ts (persisted as "countdown_ts") */
struct countdown_ts_context {
  uint32_t seconds;
  uint8_t state;
  uint8_t enabled;
  uint8_t reset;
} __packed;

/* GlassesState->user_sched_info (copied from BLE request 8) */
struct user_schedule_context {
  uint8_t data[0x164];
  uint32_t ts;                             /* time stamp from the phone (0 = none) */
  uint8_t f_168;
  uint8_t f_169;
} __packed;

/* GlassesState->teleprompter */
struct teleprompter_info {
  uint8_t mode;
  uint8_t ready;
  int64_t ts;
  uint8_t action;
  uint8_t mode_flag;
  uint8_t countdown_s;
  uint8_t scroll_pct;
  uint16_t mark_pos;
  uint8_t suspend;
  uint32_t counter;
  uint16_t len;
  uint8_t text[0x200];
} __packed;

/* GlassesState->translate_src / translate_dst */
#define TRANSLATE_DATA_LEN 0x1e0

struct translate_buf {
  uint8_t translation_type;
  uint8_t original_type;
  uint8_t suspend;
  uint8_t screen_status;
  uint16_t char_pos;
  uint8_t data[TRANSLATE_DATA_LEN];
  uint16_t len;
} __packed;

/* GlassesState->nav */
struct nav_info {
  uint8_t running;
  uint8_t direction;
  uint8_t f_02[4];
  uint8_t updated;                         /* phone alive */
  enum imu_attitude imu_action_status;
  uint16_t x;
  uint16_t y;
  uint8_t f_0c;
  char time_remaining[0x18];
  char km_remaining[0x18];
  char road_name[0x40];
  char remaining_distance[0x18];
  char speed[0x18];
  uint8_t panoramic;
  uint8_t arrived;
  enum ble_navigation_sub type;
  uint8_t sync_id;
  uint32_t map_size;
  char prompt[0x40];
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
  uint8_t in_progress;
  uint8_t action;
  uint8_t sub_step;
  uint64_t ts;                             /* k_uptime_get() of the last step change */
  uint8_t sync_arg;
  uint8_t calib_state_a;
  uint8_t calib_state_b;
  uint32_t calib_data_a;
  uint32_t calib_data_b;
  uint32_t calib_data_c;
  char step_str[4];                        /* "n/6" */
  uint8_t flags;
  uint8_t saved_brightness;
} __packed;

/* GlassesState->ts_info: page enter time stamp */
struct prompt_info {
  union {
    struct {
      uint8_t enable;
      uint8_t action_cmd;
      int64_t ts;              /* k_uptime_get() when the page was entered */
    } __packed;
    struct {
      uint32_t word_a;
      uint32_t word_b;
      uint16_t half_c;
    } __packed init;                 /* main.c clears the block as three words */
  };
} __packed;

/* GlassesState->quicknote */
struct quicknote_item {
  uint8_t valid;
  char title[0x29];
  char text[0x119];
};

struct quicknote_ctx {
  uint8_t hdr[3];
  struct quicknote_item notes[4];
};

/* ------------------------------------------------------------------ GlassesState */

/* GlassesState->esb_up_snapshot / esb_down_snapshot: block data, then the sequence byte */
#define ESB_SNAPSHOT_SEQ  0x200
#define ESB_SNAPSHOT_SIZE (ESB_SNAPSHOT_SEQ + 1)

#define HORIZ_PITCH_CFG_SIZE 2

/*
 * Display mode (GlassesState->display_mode, struct usr_settings.display_mode), the vendor's "Global
 * Working Mode": when the displays may come on.  The phone sets it with Silent Mode Set (0x03) and
 * reads it with Silent Mode Get (0x2B, the vendor's BLE_REQ_GET_DISPLAY_MODE); a triple tap toggles
 * between NORMAL and NOT_DISTURB.  The "#d" debug command stores any number.
 */
enum display_mode {
  DISPLAY_MODE_NORMAL = 10,
  DISPLAY_MODE_ALWAYS_ON = 11,   /* the head counts as up all the time and a message stays for a year: the
                                  * production test's mode, never kept over a boot */
  DISPLAY_MODE_NOT_DISTURB = 12, /* silent mode; also entered when the battery is too hot or cold */
} __packed;
BUILD_ASSERT(sizeof(enum display_mode) == 1);

/* bits of GlassesState->module_mask: what the work mode has switched on (update_work_module()) */
enum work_module {
  WORK_MODULE_TOUCH = 0x001,
  WORK_MODULE_DMIC = 0x002,
  WORK_MODULE_RESERVED = 0x008,   /* switched with the work modes; nothing in firmware 1.6.6 reads it */
  WORK_MODULE_EXT_FLASH = 0x010,
  WORK_MODULE_IMU = 0x020,
  WORK_MODULE_ESB = 0x040,
  WORK_MODULE_BLE = 0x080,
  WORK_MODULE_PANEL = 0x100,      /* global_system_suspend() / _resume(); the vendor's LP_JBD_BIT */
  WORK_MODULE_NFC = 0x400,
  WORK_MODULE_SHIPMODE = 0x800,
};

struct GlassesState {
  uint8_t is_master;                       /* 1 master (left), 2 slave */
  enum work_mode work_mode;
  uint8_t esb_channel;
  uint8_t esb_master_addr;
  uint8_t esb_slave_addr;
  struct k_sem ipc_sem;
  // esb_sync_sem: a sync package from the master is waiting; the slave's display thread sleeps on it.
  struct k_sem esb_sync_sem;
  // panel_refresh_sem: new display data is ready;
  struct k_sem panel_refresh_sem;
  struct k_sem screen_on_sem;
  struct k_sem main_sem;
  struct k_sem dashboard_position_sem;
  struct k_sem touch_sem;

  /* ESB link state */
  uint8_t esb_block;
  struct esb_hdr esb_hdr;
  uint8_t esb_arg1;
  uint8_t esb_arg2;                        /* even-AI v2 volume level */
  uint8_t esb_up_id;
  uint8_t esb_down_id;
  uint8_t esb_up_recving;
  uint8_t esb_down_recving;
  uint32_t date_ts;
  union {
    struct esb_sync_pkt sync;        /* last sync package */
    struct {
      struct esb_hdr sync_hdr;
      enum screen_id dashboard_mode; /* = sync.screen_id: the running screen */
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
  uint8_t esb_up_seq;
  uint8_t esb_down_seq;
  enum imu_attitude esb_dir;               /* head attitude of the last sync package */
  enum screen_id esb_screen_id;
  union {
    struct {
      uint16_t v;
    } __packed buf_len;
    struct {
      uint8_t tx_cmd;
      uint8_t tx_arg;
    };
  };
  union screen_payload ui;
  struct esb_pkt esb_pkt;

  /* IPC (net core) */
  struct ipc_ep_cfg ipc_ep[4];
  struct ipc_service_context ipc_ctx;

  struct ble_context ble_context;
  struct k_sem imu_sem;
  uint8_t imu_busy;
  uint8_t schedule_notif_pending;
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
  uint8_t imu_event;
  enum display_mode display_mode;          /* 0xff after a blank user settings record */

  /* per-feature contexts */
  struct dashboard_ts_context* dashboard_ts;
  struct countdown_ts_context* countdown_ts;
  struct user_schedule_context* user_sched_info;
  struct schedule_notif* schedule_notif;
  struct teleprompter_info* teleprompter;
  struct nav_info* nav;
  struct translate_buf* translate_src;
  struct translate_buf* translate_dst;
  struct dash_data_buf* dash_buf;          /* first byte: screen state */
  struct evenai_buf* evenai_buf;           /* first byte: even-AI state */
  struct bitmap_show_info* bitmap_info;
  struct onboarding_ctx* onboarding;
  uint8_t* raster_height_cfg;
  uint8_t* horiz_pitch_cfg;                /* HORIZ_PITCH_CFG_SIZE bytes */
  struct prompt_info* ts_info;
  struct transcribe_buf* transcribe_buf;   /* ble_proto.h */
  struct quicknote_ctx* quicknote;
  struct quicknote_show_info* quicknote_show_info;
  uint8_t* esb_up_snapshot;                /* ESB_SNAPSHOT_SIZE bytes */
  uint8_t* esb_down_snapshot;
  void (*switch_to_dfu_cb)(struct k_sem* sem);
  int (*flash_read)(struct GlassesState* gs, uint32_t addr, void* buf, size_t len);
  int (*flash_write)(struct GlassesState* gs, uint32_t addr, const void* buf, size_t len);
  int (*flash_erase)(struct GlassesState* gs, uint32_t addr, size_t len);
  struct local_store store;
  int dashboard_cmd;                       /* what the storage commit thread saves: the enum ble_cmd that changed
                                            * the setting, 0 the user settings only, or a value of no command */
  int first_enter_flag;
  struct msg_status* task_status;
  uint8_t bt_state;
  uint8_t pending;                         /* refresh flags */
  uint8_t sync_ack;
  uint16_t module_mask;                    /* enum work_module bits */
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
  uint8_t user_data_reset_pending;
  uint8_t message_mode;
  uint8_t message_stay_time;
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

struct GlassesState* get_dashboard_state(void);

#endif /* G1_GLASSES_STATE_H_ */
