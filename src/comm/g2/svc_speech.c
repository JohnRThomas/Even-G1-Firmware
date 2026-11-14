/*
 * Phone protocol: the live-speech apps Translate (0x05), Transcribe (0x0A) and Conversate
 * (0x0B), one implementation on a hub page (ui/hub/hub.h).
 *
 * The three work alike. Every message is {1 commandId, 2 magicRandom, <field>: sub-message}.
 * The app opens a session (command 1, control {1 cmd 1 OPEN / START}), may ask for the right
 * lens's microphone in it (useAudio), streams the recognised or translated speech line by line
 * (the result command: each update replaces the line being spoken, endFlag 1 keeps it), keeps
 * the session alive with heartbeats (255), pauses, resumes and closes it (control cmd 3, 4, 2).
 * Each request is answered with the module's command response (162 COMM_RESP, the request's
 * magic, {1 errorCode}, 0 success), the heartbeat too. A session the user ends on the glasses
 * (double tap) or that hears nothing from the app for the heartbeat time-out is closed and
 * reported with the status notice (161, {1: cmd 2 CLOSE}), as the G2 firmware does when its
 * page exits while the app's session runs (openCFW translate.c, conversate_ui_event_callback).
 * A row of svcs[] holds what differs: command and field numbers (app 2.4.0 protos.md,
 * TranslateDataPackage, TranscribeDataPackage, ConversateDataPackage), where the open asks for
 * the microphone and the time-out. Conversate adds its AI cues (tag data, shown for cueDuration
 * seconds and reported back with tag tracking when they close) and its prepared note.
 *
 * The page: the app's name on the first row, a second text on the next (Translate's source
 * text, Transcribe's speaker, a Conversate cue's extended text; dimmed) and the lines below,
 * newest at the bottom. The hub cannot replace part of a text, so the lines are kept here too
 * (committed lines, then the current one) and set whole on each update.
 *
 * Runs on the master (services_mirrored()); the hub replicates the page to the left lens.
 * Requests come on the BLE work thread; the page's events arrive on the system work queue and
 * are handed to speech_tick() there, which sends what the app must hear.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "services/audio/audio_stream.h"
#include "ui/hub/hub.h"

/* commandId values the three share, and Conversate's own */
enum speech_cmd {
	CMD_CTRL = 1,          /* TRANSLATE_CTRL, TRANSCRIBE_CTRL, CONVERSATE_CONTROL */
	CV_TAG = 5,            /* CONVERSATE_TAG_DATA */
	CV_PREP_NOTE = 7,      /* CONVERSATE_PREP_NOTE_PACKET */
	CMD_NOTIFY = 161,      /* TRANSLATE_NOTIFY, TRANSCRIBE_NOTIFY, CONVERSATE_STATUS_NOTIFY */
	CMD_RESP = 162,        /* COMM_RESP, CONVERSATE_COMM_RESP */
	CV_TAG_TRACKING = 163, /* CONVERSATE_TAG_TRACKING_DATA */
	CMD_HEARTBEAT = 255,
};

/* TranslateCmd, TranscribeCmd, ConversateCtrlCmd */
enum ctrl_cmd {
	CTRL_OPEN = 1,
	CTRL_CLOSE = 2,
	CTRL_CONFIG = 5, /* 3 PAUSE, 4 RESUME, 5 CONFIG: the app's side, nothing to do here */
};

#define F_CTRL 3 /* the package's control field in all three */

/* Conversate: ConversateDataPackage, ConversateControl, ConversateSettings fields */
#define CV_F_SETTINGS     2  /* ConversateControl.settings */
#define CV_F_NOTE_INFO    3  /* ConversateControl.noteInfo {1 title, 2 totalPackets} */
#define CV_F_CUE_DURATION 5  /* ConversateSettings.cueDuration, seconds */
#define CV_F_TAG          7  /* tagData {1 tagType, 2 tagText, 3 tagTextExtend, 4 tagId} */
#define CV_F_TRACKING     12 /* tagTrackingData {1 tagId, 2 openType, 3 closeType, 4 ms} */
#define CV_F_PREP_NOTE    13 /* prepNotePacket {1 packetIndex, 2 text} */

/* one service */
struct speech_svc {
	uint8_t sid;
	uint8_t result_cmd;   /* the command carrying a line */
	uint8_t result_field; /* its sub-message's field */
	uint8_t text_field;   /* the line's text in it */
	uint8_t aux_field;    /* the text shown above the lines (0: none) */
	uint8_t end_field;    /* endFlag: 1 on the line's last update */
	uint8_t notify_field; /* the status notice's field */
	uint8_t resp_field;   /* COMM_RESP's field */
	uint8_t audio_sub;    /* useAudio: in this field of the control (0: the control itself) */
	uint8_t audio_field;  /* useAudio's field (0: the app does not ask for the microphone) */
	uint8_t timeout_s;    /* closes without a request for this long */
	uint8_t fail;         /* errorCode of a request that is refused */
	const char *name;
};

static const struct speech_svc svcs[] = {
	/* TRANSLATE_RESULT 2 {1 srcText, 2 dstText, 4 endFlag}; notify 5, resp 7;
	 * TranslateControl.useAudio 3; the G2 firmware's heartbeat time-out 20 s and its
	 * failure answer 7 (eErrorCode FAIL) (openCFW translate.c) */
	{SID_TRANSLATE, 2, 4, 2, 1, 4, 5, 7, 0, 3, 20, 7, "Translate"},
	/* TRANSCRIBE_RESULT 2 {1 text, 3 endFlag, 4 speaker}; notify 5, resp 6; no useAudio;
	 * errors are eErrorCode; the time-out is Translate's (Transcribe is not analysed) */
	{SID_TRANSCRIBE, 2, 4, 1, 4, 3, 5, 6, 0, 0, 20, 7, "Transcribe"},
	/* CONVERSATE_TRANSCRIBE_DATA 6 {1 transcribeText, 2 transcribeEndFlag}; statusNotify 9,
	 * commResp 10; ConversateSettings.useAudio 4 in control field 2; the G2 firmware's
	 * heartbeat time-out 60 s; CONVERSATE_ERR_FAIL 1 */
	{SID_CONVERSATE, 6, 8, 1, 0, 2, 9, 10, CV_F_SETTINGS, 4, 60, 1, "Conversate"},
};

/* ---- the page ---- */

enum speech_container {
	C_TITLE = 1,
	C_AUX = 2,
	C_BODY = 3,
};

#define ROW_H     57 /* one 27 px text row of the panel on the canvas (27 * 288 / 136) */
#define TEXT_CAP  512 /* bytes of lines kept */
#define AUX_CAP   256
#define TITLE_CAP 64

static const struct hub_container_def page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_CENTER,
	 .w = HUB_CANVAS_W,
	 .h = ROW_H,
	 .cap = TITLE_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_AUX,
	 .flags = HUB_CF_TAIL,
	 .y = ROW_H + 1,
	 .w = HUB_CANVAS_W,
	 .h = ROW_H,
	 .cap = AUX_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL,
	 .y = 2 * ROW_H + 1,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H - 2 * ROW_H - 1,
	 .cap = TEXT_CAP},
};

/* ---- state (BLE work thread) ---- */

static struct {
	const struct speech_svc *svc; /* the running session, NULL: none */
	bool mic;
	uint16_t keep; /* bytes of committed lines in text, each ending in '\n' */
	uint16_t len; /* and with the current line */
	char text[TEXT_CAP];
	/* Conversate: the session's cueDuration (0: from the cue's length), the cue shown */
	uint32_t cue_s;
	uint32_t cue_id;
	uint32_t cue_at; /* ms when it opened */
	uint32_t cue_ms; /* how long it stays, 0: no cue */
} sp;

/* the last page event that ends or changes the session: type << 8 | owner */
static atomic_t sp_event;

/* a push of `cmd` with {1: v[0], 2: v[1], ...} in `field` (zeros left out) */
static void push(uint8_t sid, uint32_t cmd, uint32_t field, const uint32_t *v, int n)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, link_next_seq());
	mark = pb_sub_begin(&w, field);
	for (int i = 0; i < n; i++) {
		if (v[i] != 0) {
			pb_put_varint(&w, i + 1, v[i]);
		}
	}
	pb_sub_end(&w, mark);
	link_notify(sid, w.buf, w.len);
}

static void mic_set(bool on)
{
	if (on == sp.mic) {
		return;
	}
	sp.mic = on;
	if (on) {
		report_audio_seq_reset();
		request_dmic_stream_start();
	} else {
		dmic_stream_stop();
	}
}

static void set_text(uint8_t id, const void *s, size_t n)
{
	hub_set_text(sp.svc->sid, id, s, n);
}

/*
 * The line being spoken becomes `s`; `final` keeps it. When the lines do not fit, the oldest
 * go, whole lines; a line longer than all keeps its end (the page shows the end).
 */
static void put_line(const uint8_t *s, uint32_t n, bool final)
{
	const char *p;
	size_t drop;

	while (n > 0 && s[n - 1] == '\n') {
		n--;
	}
	if (n > TEXT_CAP - 1) {
		s += n - (TEXT_CAP - 1);
		n = TEXT_CAP - 1;
	}
	if (sp.keep + n >= TEXT_CAP) {
		drop = sp.keep + n + 1 - TEXT_CAP;
		p = memchr(sp.text + drop - 1, '\n', sp.keep - drop + 1);
		drop = p + 1 - sp.text;
		sp.keep -= drop;
		memmove(sp.text, sp.text + drop, sp.keep);
	}
	memcpy(sp.text + sp.keep, s, n);
	sp.len = sp.keep + n;
	if (final && n > 0) {
		sp.text[sp.len++] = '\n';
		sp.keep = sp.len;
	}
	set_text(C_BODY, sp.text, sp.len);
}

/* ---- Conversate's cues ---- */

/* the cue goes, the name comes back; the app hears how it was seen */
static void cue_close(uint32_t by_user)
{
	/* ConversateTagTrackingData: openType 1, the cue popped up on its own (autoPopEn) */
	uint32_t v[4] = {sp.cue_id, 1, by_user, k_uptime_get_32() - sp.cue_at};

	sp.cue_ms = 0;
	set_text(C_TITLE, sp.svc->name, strlen(sp.svc->name));
	set_text(C_AUX, NULL, 0);
	push(SID_CONVERSATE, CV_TAG_TRACKING, CV_F_TRACKING, v, ARRAY_SIZE(v));
}

/*
 * ConversateTagData: tagText on the first row, tagTextExtend on the second, for cueDuration
 * seconds or, without one, as the G2 firmware times an auto-popped cue: 3 s for a line of
 * text, 2 s more for each further line, at most 11 s (openCFW conversate_ui_tag_page.c).
 */
static void cue_show(const uint8_t *m, uint32_t len)
{
	const uint8_t *s;
	uint32_t n, secs = sp.cue_s;
	uint16_t lines = 1, rows;

	if (sp.cue_ms != 0) {
		cue_close(0);
	}
	s = pb_get_bytes(m, len, 2, &n);
	set_text(C_TITLE, s, n);
	s = pb_get_bytes(m, len, 3, &n);
	set_text(C_AUX, s, n);
	if (secs == 0) {
		hub_text_info(SID_CONVERSATE, C_AUX, &lines, &rows);
		secs = 1 + 2 * CLAMP(lines, 1, 5);
	}
	sp.cue_id = pb_get_varint(m, len, 4, 0);
	sp.cue_at = k_uptime_get_32();
	sp.cue_ms = secs * 1000;
}

/* ---- sessions ---- */

static void end_session(bool notify)
{
	const struct speech_svc *d = sp.svc;
	uint32_t close = CTRL_CLOSE;

	hub_close(d->sid);
	mic_set(false);
	sp.svc = NULL;
	sp.cue_ms = 0;
	if (notify) {
		push(d->sid, CMD_NOTIFY, d->notify_field, &close, 1);
	}
}

/* page events: on the system work queue, handled by speech_tick() */
static void on_event(const struct hub_event *e)
{
	if (e->type == HUB_EVT_DOUBLE_CLICK || e->type == HUB_EVT_SYSTEM_EXIT ||
	    e->type == HUB_EVT_ABNORMAL_EXIT) {
		atomic_set(&sp_event, e->type << 8 | e->owner);
		link_kick();
	}
}

/*
 * The page opens (again, for a running session: its lines start anew); another speech app's
 * session ends, and its app is told. Translate's useAudio 1, Conversate's settings.useAudio 1:
 * the right lens streams its microphone until the session ends.
 */
static uint32_t open_session(const struct speech_svc *d, const uint8_t *m, uint32_t len)
{
	const uint8_t *s = m;
	uint32_t n = len;

	if (sp.svc != NULL && sp.svc != d) {
		end_session(true);
	}
	if (hub_open_containers(d->sid, page, ARRAY_SIZE(page), HUB_PF_TIMEOUT(d->timeout_s),
				on_event) != 0) {
		return d->fail;
	}
	sp.svc = d;
	sp.keep = 0;
	sp.len = 0;
	sp.cue_ms = 0;
	set_text(C_TITLE, d->name, strlen(d->name));
	hub_set_dim(d->sid, C_AUX, UINT16_MAX);
	if (d->audio_sub != 0) {
		s = pb_get_bytes(m, len, d->audio_sub, &n);
	}
	mic_set(d->audio_field != 0 && pb_get_varint(s, n, d->audio_field, 0) != 0);
	if (d->sid == SID_CONVERSATE) {
		/* s: the settings; the note's title is its first line */
		sp.cue_s = pb_get_varint(s, n, CV_F_CUE_DURATION, 0);
		s = pb_get_bytes(m, len, CV_F_NOTE_INFO, &n);
		s = pb_get_bytes(s, n, 1, &n);
		put_line(s, n, true);
	}
	return 0;
}

static void handle_speech(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			  uint32_t magic)
{
	const struct speech_svc *d = svcs;
	const uint8_t *m, *s;
	uint32_t len, n, ctrl;
	uint32_t err = 0;
	bool mine;

	while (d->sid != msg->sid) {
		d++;
	}
	mine = sp.svc == d;
	if (mine) {
		hub_keepalive(d->sid);
	}
	if (cmd == CMD_CTRL) {
		m = pb_get_bytes(msg->payload, msg->len, F_CTRL, &len);
		ctrl = pb_get_varint(m, len, 1, 0);
		if (ctrl == CTRL_OPEN) {
			err = open_session(d, m, len);
		} else if (ctrl == CTRL_CLOSE) {
			if (mine) {
				end_session(false);
			}
		} else if (ctrl == 0 || ctrl > CTRL_CONFIG) {
			err = d->fail;
		}
	} else if (cmd == d->result_cmd) {
		m = pb_get_bytes(msg->payload, msg->len, d->result_field, &len);
		if (mine) {
			s = pb_get_bytes(m, len, d->aux_field, &n);
			if (s != NULL) {
				set_text(C_AUX, s, n);
			}
			s = pb_get_bytes(m, len, d->text_field, &n);
			put_line(s, n, pb_get_varint(m, len, d->end_field, 0) != 0);
		}
	} else if (d->sid == SID_CONVERSATE && cmd == CV_TAG) {
		m = pb_get_bytes(msg->payload, msg->len, CV_F_TAG, &len);
		if (mine) {
			cue_show(m, len);
		}
	} else if (d->sid == SID_CONVERSATE && cmd == CV_PREP_NOTE) {
		/* the note's text follows its title in the lines */
		m = pb_get_bytes(msg->payload, msg->len, CV_F_PREP_NOTE, &len);
		s = pb_get_bytes(m, len, 2, &n);
		if (mine) {
			put_line(s, n, true);
		}
	} else if (cmd != CMD_HEARTBEAT) {
		err = d->fail;
	}
	reply_result(msg, CMD_RESP, magic, d->resp_field, 1, err);
}

/*
 * A double tap closes the cue that is up, else the session; a page that went (time-out,
 * replaced) ends it. The app is told either way. A cue's time is looked at on every run: the
 * BLE work thread runs this after each message, and a session has the app's heartbeat every
 * few seconds (and the sync-info poll, svc_app_sync.c, four times a second).
 */
static void speech_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&sp_event);

	if (sp.svc != NULL && ev != 0 && (ev & 0xff) == sp.svc->sid) {
		if ((ev >> 8) == HUB_EVT_DOUBLE_CLICK && sp.cue_ms != 0) {
			cue_close(1);
		} else {
			end_session(true);
		}
	}
	if (sp.svc != NULL && sp.cue_ms != 0 && k_uptime_get_32() - sp.cue_at >= sp.cue_ms) {
		cue_close(0);
	}
	/* the dashboard stops the microphone when it closes over the page (task_uses_mic() does
	 * not know hub pages): with the page back on the panel, the session's stream goes on */
	if (sp.mic && hub_shown() && dmic_get_stop_state() == 1) {
		request_dmic_stream_start();
	}
}

G2_SERVICE_DEFINE(translate, .sid = SID_TRANSLATE, .handle = handle_speech, .tick = speech_tick);
G2_SERVICE_DEFINE(transcribe, .sid = SID_TRANSCRIBE, .handle = handle_speech);
G2_SERVICE_DEFINE(conversate, .sid = SID_CONVERSATE, .handle = handle_speech);
