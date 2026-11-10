"""G1 phone protocol: packet builders and reply decoders."""
import json
import os
import re
import zlib

OK, ERROR, MORE = 0xC9, 0xCA, 0xCB
STATUS = {OK: "ok", ERROR: "error", MORE: "more"}

ANDROID, IOS = 1, 2                     # 0x2C sub: phone OS

# May differ between builds; masked by normalise().
VERSION = "version"
BUILD_TIME = "build_time"
UPTIME = "uptime"
BATTERY = "battery"
MAC = "mac"
USAGE = "usage"
AUDIO = "audio"
VOLATILE = (VERSION, BUILD_TIME, UPTIME, BATTERY, MAC, USAGE, AUDIO)


def _u16(value):
    return bytes((value & 0xFF, (value >> 8) & 0xFF))


def _u32(value):
    return int(value & 0xFFFFFFFF).to_bytes(4, "little")


def _u64(value):
    return int(value & 0xFFFFFFFFFFFFFFFF).to_bytes(8, "little")


def _byte(value, what):
    if not 0 <= int(value) <= 0xFF:
        raise ValueError("%s %r is not a byte" % (what, value))
    return int(value)


def _text(value):
    return value.encode("utf-8") if isinstance(value, str) else bytes(value)


def framed(cmd, seq, sub, body=b""):
    """len16 is the whole packet length"""
    body = bytes(body)
    return bytes((cmd,)) + _u16(5 + len(body)) + bytes((_byte(seq, "seq"), sub)) + body


def raw(cmd, payload=b""):
    return bytes((cmd,)) + bytes(payload)


def chunks(data, size):
    data = bytes(data)
    return [data[i:i + size] for i in range(0, len(data), size)] or [b""]


def crc32_xz(data):
    """CRC-32/XZ = zlib CRC-32"""
    return zlib.crc32(bytes(data)) & 0xFFFFFFFF


VECTOR_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "cases")


def vector(name):
    words = []
    with open(os.path.join(VECTOR_DIR, name + ".hex"), encoding="utf-8") as f:
        for line in f:
            for word in line.split("#", 1)[0].replace(",", " ").replace(":", " ").split():
                words.append(word[2:] if word.lower().startswith("0x") else word)
    return bytes.fromhex("".join(words))



def mtu_set(mtu=251):
    """Marks the session up (gives the NUS tx semaphore)."""
    return bytes((0x4D, _byte(mtu, "mtu")))


def heartbeat(seq):
    """The virtual phone's heartbeat: a teleprompter sync to the firmware."""
    return framed(0x25, seq, 0x04, bytes((_byte(seq, "seq"),)))



def brightness_get():
    return b"\x29"


def anti_shake_get():
    return b"\x2A"


def silent_mode_get():
    return b"\x2B"


def device_info_get(os=ANDROID):
    """os: 1 Android, 2 iOS (iOS links are exempt from the 30 s silence drop)."""
    return bytes((0x2C, _byte(os, "os")))


def mac_get():
    return b"\x2D"


def whitelist_get():
    return b"\x2E"


def head_up_angle_get():
    return b"\x32"


def glasses_sn_get():
    """lens serial"""
    return b"\x33"


def device_sn_get():
    """glasses serial"""
    return b"\x34"


def esb_channel_get():
    return b"\x35"


def notification_count_get():
    return b"\x36"


def uptime_get():
    return b"\x37"


def ancs_enable_get():
    return b"\x38"


def running_app_get(seq):
    return framed(0x39, seq, 0x01)


def wear_detection_get():
    return b"\x3A"


def raster_config_get():
    return b"\x3B"


def notification_auto_display_get():
    return b"\x3C"


def burial_point_get():
    """286-byte reply: needs ATT MTU >= 289"""
    return b"\x3E"


def hardware_get(sub):
    return bytes((0x3F, _byte(sub, "sub")))


def status_get(seq):
    return framed(0x22, seq, 0x01)



def brightness_set(level, auto=False):
    return bytes((0x01, _byte(level, "level"), 1 if auto else 0))


def anti_shake_set(on):
    return bytes((0x02, 1 if on else 0))


def silent_mode_set(on, keep_picture=False):
    """keep_picture: no do-not-disturb picture on leaving silent mode"""
    return bytes((0x03, 0x0C if on else 0x0A, 1 if keep_picture else 0))


def whitelist_set(config):
    """177 JSON bytes per chunk; wait for each reply before the next."""
    if isinstance(config, dict):
        config = json.dumps(config, separators=(",", ":"), ensure_ascii=False)
    pieces = chunks(_text(config), 177)
    return [bytes((0x04, len(pieces), i)) + piece for i, piece in enumerate(pieces)]


def whitelist_json(apps=(), calendar=True, call=True, msg=True, ios_mail=True, enable=True):
    return {"calendar_enable": calendar, "call_enable": call, "msg_enable": msg,
            "ios_mail_enable": ios_mail,
            "app": {"list": [{"id": i, "name": n} for i, n in apps], "enable": enable}}


def dashboard_time_weather(seq, seconds, milliseconds=None, icon=0x10, temperature=20,
                           fahrenheit=False, twelve_hour=False, date_format=None):
    """The app sends local time as if it were UTC, and FF FF icon/temperature without weather."""
    if milliseconds is None:
        milliseconds = seconds * 1000
    body = _u32(seconds) + _u64(milliseconds) + bytes((
        _byte(icon, "icon"), temperature & 0xFF, 1 if fahrenheit else 0, 1 if twelve_hour else 0,
        0 if date_format is None else _byte(date_format, "date format")))
    return framed(0x06, seq, 0x01, body)


def dashboard_weather(seq, icon, temperature, fahrenheit=False):
    """Only acknowledged; nothing is stored."""
    return framed(0x06, seq, 0x02, bytes((_byte(icon, "icon"), temperature & 0xFF, 1 if fahrenheit else 0)))


def dashboard_pane_mode(seq, mode, pane):
    return framed(0x06, seq, 0x06, bytes((_byte(mode, "mode"), _byte(pane, "pane"))))


def chunk_packet(cmd, seq, sub, count, index, data):
    """index counts from 1"""
    return framed(cmd, seq, sub, _u16(count) + _u16(index) + bytes(data))


def _chunked(cmd, seq, sub, data, size):
    """A new seq per packet, as the app does."""
    pieces = chunks(data, size)
    return [chunk_packet(cmd, (seq + i) & 0xFF, sub, len(pieces), i + 1, piece) for i, piece in enumerate(pieces)]


def dashboard_calendar(seq, events, mode=1, pane=3, chunk=180):
    """Schedule mode 2 without events, 3 with."""
    body = bytes((_byte(mode, "mode"), _byte(pane, "pane"), 3 if events else 2))
    if events:
        body += bytes((len(events),))
        for title, time, location in events:
            for tag, text in ((1, title), (2, time), (3, location)):
                text = _text(text)
                body += bytes((tag, _byte(len(text), "length"))) + text
    return _chunked(0x06, seq, 0x03, body, chunk)


def dashboard_pane_data(seq, sub, data, chunk=180):
    return _chunked(0x06, seq, sub, data, chunk)


def dashboard_canvas_icon(seq, x, y, bitmap, mode=1):
    bitmap = bytes(bitmap)
    if len(bitmap) != 128:
        raise ValueError("a 32x32 1-bit icon is 128 bytes, not %d" % len(bitmap))
    return framed(0x06, seq, 0x07, _u16(1) + _u16(1) + bytes((mode, 0x04, 0x03)) + _u16(x) + _u16(y) + bitmap)


def countdown_set(seconds, enable=True):
    return bytes((0x07,)) + _u32(seconds) + bytes((1 if enable else 0,))


def head_up_action_set(seq, action):
    """action: 0 dashboard, 2 nothing"""
    return framed(0x08, seq, 0x03, bytes((_byte(action, "action"),)))


def head_up_action_get(seq):
    return framed(0x08, seq, 0x04, b"\x00")


def head_up_angle_set(angle, level=1):
    return bytes((0x0B, _byte(angle, "angle"), _byte(level, "level")))


def calibration_clear(seq):
    return framed(0x10, seq, 0x01)


def calibration_set(seq, enable=True, take_pitch=False):
    return framed(0x10, seq, 0x02, bytes((1 if enable else 0, 1 if take_pitch else 0)))


def mic_set(on):
    return bytes((0x0E, 1 if on else 0))


def ancs_enable_set(on):
    return bytes((0x14, 1 if on else 0))


def quick_note_set(seq, slot, title=None, text=None):
    """No title and text empties the slot."""
    if title is None and text is None:
        body = bytes((slot, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00))
    else:
        title, text = _text(title or ""), _text(text or "")
        body = bytes((slot, 0x01, _byte(len(title), "title length"))) + title + _u16(len(text)) + text
    return framed(0x1E, seq, 0x03, _u16(1) + _u16(1) + body)


def quick_note_record_info(seq):
    return framed(0x1E, seq, 0x01, b"\x01")


def quick_note_record_download(seq, record=1):
    return framed(0x1E, seq, 0x02, bytes((_byte(record, "record"),)))


def quick_note_record_delete(seq, record=1):
    return framed(0x1E, seq, 0x04, bytes((_byte(record, "record"),)))


def tutorial_control(action, argument=1):
    return bytes((0x1F, _byte(action, "action"), _byte(argument, "argument")))


def hardware_set(seq, sub, *values):
    return framed(0x26, seq, sub, bytes(_byte(v, "value") for v in values))


def display_height_depth(seq, height, depth, preview=False):
    return hardware_set(seq, 0x02, 1 if preview else 0, height, depth)


def double_tap_action(seq, action):
    return hardware_set(seq, 0x05, action)


def lum_coefficient(seq, percent):
    """Accepted only while held: lum_coefficient_hold(seq, True) first."""
    return hardware_set(seq, 0x06, 0x02, percent)


def lum_coefficient_hold(seq, hold):
    return hardware_set(seq, 0x06, 1 if hold else 0)


def long_press_enable(seq, on):
    return hardware_set(seq, 0x07, 1 if on else 0)


def mic_on_head_up(seq, on):
    """Inverted: 1 disables the mic on head up."""
    return hardware_set(seq, 0x08, 0 if on else 1)


def wear_detection_set(on):
    return bytes((0x27, 1 if on else 0))


def language_set(seq, language):
    return framed(0x3D, seq, 0x01, bytes((_byte(language, "language"),)))


def notification_auto_display_set(enable, seconds):
    return bytes((0x4F, 1 if enable else 0, _byte(seconds, "seconds")))


def dashboard_lock_set(seq=0):
    """Only the master answers, after about 1 s."""
    return framed(0x50, seq, 0x01, b"\x01")



def text_set(seq, text, style=7, canvas=1, position=0, page=1, page_count=1, chunk=191):
    """The master's last ack is deferred until the display update (21 B)."""
    pieces = chunks(_text(text), chunk)
    head = (((style & 0x0F) << 4) | (canvas & 0x0F), (position >> 8) & 0xFF, position & 0xFF, page, page_count)
    return [bytes((0x4E, _byte(seq, "seq"), len(pieces), i) + head) + piece for i, piece in enumerate(pieces)]


def notification_json(msg_id, app_identifier, title, message, subtitle="", time_s=1762899959,
                      date="2025-11-11 22:25:59", display_name=None, action=0):
    """Keys in the app's order."""
    body = {"msg_id": msg_id, "action": action, "app_identifier": app_identifier[:31], "title": title,
            "subtitle": subtitle, "message": message, "time_s": time_s, "date": date,
            "display_name": display_name if display_name is not None else app_identifier[:31]}
    return json.dumps({"ncs_notification": body}, separators=(",", ":"), ensure_ascii=False)


def notification(msg_id, app_identifier, title, message, pack_id=0, **kwargs):
    """Byte 1 is a packet id that must not change between chunks."""
    pieces = chunks(_text(notification_json(msg_id, app_identifier, title, message, **kwargs)), 176)
    return [bytes((0x4B, pack_id, len(pieces), i)) + piece for i, piece in enumerate(pieces)]


def notification_clear(msg_id):
    """Big-endian; the firmware swaps it."""
    return bytes((0x4C,)) + int(msg_id).to_bytes(4, "big")


BITMAP_ADDRESS = b"\x00\x1C\x00\x00"


def file_upload(data, chunk=194, address=BITMAP_ADDRESS):
    """No reply unless the index is wrong; then file_upload_complete() and bitmap_show()."""
    pieces = chunks(data, chunk)
    return [bytes((0x15, i & 0xFF)) + (bytes(address) if i == 0 else b"") + piece
            for i, piece in enumerate(pieces)]


def file_upload_complete():
    return b"\x20\x0D\x0E"


def bitmap_show(crc):
    """CRC of address + data"""
    return bytes((0x16,)) + int(crc).to_bytes(4, "big")


def bitmap_hide():
    return b"\x18"


def teleprompter_init(seq, text, timestamp_ms, mode=0, countdown_s=3, scroll_pct=0):
    body = _u16(1) + _u16(1) + bytes((countdown_s, mode, scroll_pct)) + _text(text) + _u64(timestamp_ms)
    return framed(0x09, seq, 0x01, body)


def teleprompter_position(seq, scroll_pct, mark_pos, timestamp_ms):
    return framed(0x09, seq, 0x02, bytes((scroll_pct,)) + _u16(mark_pos) + _u64(timestamp_ms))


def teleprompter_exit(seq):
    return framed(0x09, seq, 0x05, b"\x01")


def teleprompter_suspend(seq, suspend, timestamp_ms, counter):
    return framed(0x24, seq, 0x06, bytes((1 if suspend else 0,)) + _u64(timestamp_ms) + _u32(counter))


def teleprompter_sync(seq, beat):
    return framed(0x25, seq, 0x04, bytes((_byte(beat, "beat"),)))


def nav_init(seq):
    return framed(0x0A, seq, 0x00, b"\x01")


def nav_trip_status(seq, icon, x, y, time, distance, street, next_distance, speed):
    strings = b"".join(_text(s) + b"\x00" for s in (time, distance, street, next_distance, speed))
    return framed(0x0A, seq, 0x01, bytes((_byte(icon, "icon"),)) + _u16(x) + _u16(y) + strings)


def nav_overview_map(seq, data, chunk=185):
    return _chunked(0x0A, seq, 0x02, data, chunk)


def nav_panoramic_map(seq, data, chunk=186):
    """Every chunk carries the panoramic flag at byte 9; the parser skips it."""
    data = bytes(data)
    flag, pieces = data[:1] or b"\x00", chunks(data[1:], chunk - 1)
    return [chunk_packet(0x0A, (seq + i) & 0xFF, 0x03, len(pieces), i + 1, flag + piece)
            for i, piece in enumerate(pieces)]


def nav_sync(seq, beat):
    return framed(0x0A, seq, 0x04, bytes((_byte(beat, "beat"),)))


def nav_exit(seq):
    return framed(0x0A, seq, 0x05, b"\x01")


def nav_arrived(seq, prompt="Navigation Complete", status=2):
    return framed(0x0A, seq, 0x06, bytes((status,)) + _text(prompt) + b"\x00")


def translate_text(cmd, seq, text, screen_status=1, position=0, chunk=180):
    """0x0F original / 0x0D translation; index 0 clears the line."""
    if cmd not in (0x0D, 0x0F):
        raise ValueError("translate text is 0x0D or 0x0F")
    pieces = chunks(_text(text), chunk)
    return [bytes((cmd, seq, len(pieces), i, screen_status, (position >> 8) & 0xFF, position & 0xFF)) + p
            for i, p in enumerate(pieces)]


def translate_control(suspend, original=0, translation=0):
    return bytes((0x1C, 1 if suspend else 0, original, translation))


def quick_note_update_task(seq, action, enable=True):
    return framed(0x51, seq, action, bytes((1 if enable else 0,)))


def transcribe_status(seq, mode):
    return framed(0x52, seq, 0x01, bytes((mode,)))


def transcribe_heartbeat(seq, value=0):
    return framed(0x53, seq, 0x03, bytes((value,)))


def evenai_status(seq, mode, wakeup=0, action=0):
    return framed(0x54, seq, 0x01, bytes((mode, wakeup, action)))


def evenai_answer(seq, text, total=1, index=1, flag=0, progress=0):
    return framed(0x54, seq, 0x03, _u16(total) + _u16(index) + bytes((flag, 0, progress)) + _text(text))


def evenai_heartbeat(seq, value=0):
    return framed(0x55, seq, 0x05, bytes((value,)))


def evenai_exit(seq):
    return framed(0x56, seq, 0x08, b"\x00")


def unpair():
    """The lens drops its bonds and closes the link."""
    return b"\x47"


def upgrade_mode():
    return b"\x17"



def debug(text):
    text = _text(text)
    if not text.startswith(b"#"):
        raise ValueError("debug strings start with '#'")
    return text


def build_info():
    return b"#t"


def reboot():
    return b"#r"


def lux_base(value=None):
    """n 0/1 sets auto brightness, n >= 2 a level"""
    return b"#i" + (b"" if value is None else str(int(value)).encode())


def battery_line():
    return b"#v"


def unpair_debug():
    return b"#c"


EVENTS = {
    0x00: "double_tap", 0x01: "single_tap", 0x02: "head_up", 0x03: "head_down",
    0x04: "silent_mode_on", 0x05: "silent_mode_off", 0x06: "worn", 0x07: "not_worn",
    0x08: "in_case_lid_open", 0x09: "charging", 0x0A: "battery", 0x0B: "in_case_lid_closed",
    0x0E: "case_charging", 0x0F: "case_battery", 0x11: "paired",
    0x12: "brightness",
    0x17: "long_press_held", 0x18: "long_press_released",
    0x1E: "dashboard_open", 0x1F: "dashboard_close", 0x20: "feature_double_tap",
}
_EVENT_ARG = {0x09: ("charging", None), 0x0A: ("level", BATTERY), 0x0E: ("charging", None),
              0x0F: ("level", BATTERY), 0x12: ("level", None)}

# (prefix, name, [(regex, category)])
_TEXT_REPLIES = [
    ("net build time", "build_info", [(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d", BUILD_TIME),
                                      (r"(?<=ver )\d+\.\d+\.\d+", VERSION)]),
    ("base: ", "lux_base", []),
    ("B:", "battery_line", [(r"(?<=B:)-?\d+|(?<=V:)-?\d+|(?<=A:)-?\d+|(?<=T:)-?\d+", BATTERY)]),
    ("level: ", "level", []),
    ("pitch: ", "pitch", []),
    ("TX:", "esb_counters", []),
    ("VADC:", "charger_vadc", [(r"(?<=VADC:)-?\d+", BATTERY)]),
    ("master mac", "macs", [(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", MAC)]),
    ("init flash", "flash", []),
    ("deinit flash", "flash", []),
]


class Decoded:
    """spans: name -> (offset, length, category)"""

    def __init__(self, data, name, text_reply=False):
        self.data = bytes(data)
        # a '#' reply has no command byte
        self.cmd = self.data[0] if self.data and not text_reply else None
        self.name = name
        self.fields = {}
        self.spans = {}
        self.text = None
        self.text_masks = []

    def __getitem__(self, key):
        return self.fields[key]

    def get(self, key, default=None):
        return self.fields.get(key, default)

    def __contains__(self, key):
        return key in self.fields

    def __repr__(self):
        return "<%s %s>" % (self.name, self.fields)

    def add(self, name, offset, length, kind="u8", category=None):
        """absent if the packet is shorter"""
        chunk = self.data[offset:offset + length]
        if len(chunk) < length:
            return None
        if kind == "u8":
            value = chunk[0]
        elif kind == "le":
            value = int.from_bytes(chunk, "little")
        elif kind == "be":
            value = int.from_bytes(chunk, "big")
        elif kind == "status":
            value = STATUS.get(chunk[0], "0x%02X" % chunk[0])
        elif kind == "version":
            value = ".".join(str(b) for b in chunk)
        elif kind == "mac":
            value = ":".join("%02X" % b for b in chunk)
        elif kind == "ascii":
            value = chunk.split(b"\x00")[0].decode("ascii", "replace")
        else:
            value = chunk.hex(" ").upper()
        self.fields[name] = value
        self.spans[name] = (offset, length, category)
        return value

    def rest(self, name, offset, category=None):
        if len(self.data) > offset:
            self.add(name, offset, len(self.data) - offset, "hex", category)


def _status_reply(d):
    d.add("status", 1, 1, "status")


def _framed_reply(d, status_at=5):
    d.add("length", 1, 2, "le")
    d.add("seq", 3, 1)
    d.add("sub", 4, 1)
    if status_at is not None:
        d.add("status", status_at, 1, "status")


def _decode_2c(d):
    d.add("magic", 1, 1)
    d.add("battery_left", 2, 1, "u8", BATTERY)
    d.add("battery_right", 3, 1, "u8", BATTERY)
    d.add("voltage", 4, 1, "u8", BATTERY)                   # mV/10 - 200
    d.add("current", 5, 1, "u8", BATTERY)                   # +128
    d.add("temperature", 6, 1, "u8", BATTERY)
    # the slave reports 0.0.0
    d.add("master_version", 7, 3, "version", VERSION)
    d.add("slave_version", 10, 3, "version", VERSION)
    d.add("reserved", 13, 6, "hex", VERSION)


def _decode_22(d):
    kind = d.data[1] if len(d.data) > 1 else None
    if kind == 0x05:
        d.name = "status"
        _framed_reply(d, None)
        d.add("unread", 5, 1)
        d.add("note_index", 6, 1)
        d.add("low_power", 7, 1)
    elif kind == 0x0A:
        d.name = "status_head_up"
        d.add("event", 4, 1)
        d.add("unread", 5, 1)
        d.add("low_power", 6, 1)
        d.add("dashboard_mode", 7, 1)
        d.add("pane", 8, 1)
        d.add("page", 9, 1)
    elif kind == 0x08:
        d.name = "status_tap"
        d.add("event", 4, 1)
        d.add("dashboard_mode", 5, 1)
        d.add("pane", 6, 1)
        d.add("page", 7, 1)


def _decode_f1(d):
    d.add("seq", 1, 1)
    d.rest("lc3", 2, AUDIO)


def _decode_f5(d):
    event = d.add("event", 1, 1)
    d.fields["event_name"] = EVENTS.get(event, "0x%02X" % event if event is not None else None)
    if event in _EVENT_ARG:
        name, category = _EVENT_ARG[event]
        d.add(name, 2, 1, "u8", category)


def _decode_f4(d):
    d.text = d.data[1:].split(b"\x00")[0].decode("utf-8", "replace")
    d.fields["text"] = d.text
    d.text_masks = [(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d", BUILD_TIME)]


def _decode_3f(d):
    d.add("sub", 1, 1)
    d.add("status", 2, 1, "status")
    d.add("value", 3, 1)


def _decode_text_ack(d):
    d.add("status", 1, 1, "status")
    d.add("seq", 2, 1)
    d.add("count", 3, 1)
    d.add("index", 4, 1)


def _decode_06(d):
    _framed_reply(d, None)
    if len(d.data) >= 10 and d.data[4] in (3, 4, 5, 7):
        d.add("count", 5, 2, "le")
        d.add("index", 7, 2, "le")
        d.add("status", 9, 1)
    else:
        d.add("status", 5, 1)                               # 00 accepted, 01 error


def _decode_0a(d):
    _framed_reply(d, None)
    if len(d.data) >= 10 and d.data[4] in (2, 3):
        d.add("count", 5, 2, "le")
        d.add("index", 7, 2, "le")
        d.add("status", 9, 1)
    else:
        d.add("status", 5, 1)


def _decode_audio_info(d):
    """Sent by the master when a quick-note recording ends."""
    d.add("length", 1, 1)
    d.add("seq", 3, 1)
    d.add("sub", 4, 1)
    for i in range(d.add("count", 5, 1) or 0):
        at = 6 + 9 * i
        d.add("record%d" % (i + 1), at, 1)
        d.add("timestamp%d" % (i + 1), at + 1, 4, "le", UPTIME)
        d.add("crc%d" % (i + 1), at + 5, 4, "le", AUDIO)


def _decode_whitelist_chunk(d):
    d.add("count", 1, 1)
    d.add("index", 2, 1)
    d.rest("data", 3)


def _layout(*fields):
    def decode(d):
        for name, offset, length, kind, category in fields:
            d.add(name, offset, length, kind, category)
    return decode


DECODERS = {
    0x01: ("brightness_set", _status_reply),
    0x02: ("anti_shake_set", _status_reply),
    0x03: ("silent_mode_set", _status_reply),
    0x04: ("whitelist_set", _status_reply),
    0x05: ("debug_control", _status_reply),
    0x06: ("dashboard_set", _decode_06),
    0x07: ("countdown_set", _status_reply),
    0x08: ("head_up_action", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                     ("sub", 4, 1, "u8", None), ("value", 5, 1, "u8", None))),
    0x09: ("teleprompter", _framed_reply),
    0x0A: ("navigation", _decode_0a),
    0x0B: ("head_up_angle_set", _status_reply),
    0x0D: ("translate_original", _decode_text_ack),
    0x0E: ("mic_set", _layout(("status", 1, 1, "status", None), ("on", 2, 1, "u8", None))),
    0x0F: ("translate_translated", _decode_text_ack),
    0x10: ("calibration", _framed_reply),
    0x14: ("ancs_enable_set", _status_reply),
    0x15: ("file_upload", _layout(("expected_index", 1, 1, "u8", None), ("status", 2, 1, "status", None))),
    0x16: ("bitmap_show", _layout(("crc", 1, 4, "be", None), ("status", 5, 1, "status", None))),
    0x17: ("upgrade_mode", _status_reply),
    0x18: ("bitmap_hide", _status_reply),
    0x1C: ("translate_control", _status_reply),
    0x1E: ("quick_note", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                 ("sub", 4, 1, "u8", None))),
    0x20: ("file_upload_complete", _status_reply),
    0x21: ("quick_note_records", lambda d: _decode_audio_info(d)),
    0x22: ("status", _decode_22),
    0x24: ("teleprompter_suspend", _framed_reply),
    0x25: ("teleprompter_sync", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                        ("sub", 4, 1, "u8", None), ("value", 5, 1, "u8", None))),
    0x26: ("hardware_set", _framed_reply),
    0x27: ("wear_detection_set", _status_reply),
    0x29: ("brightness", _layout(("magic", 1, 1, "u8", None), ("level", 2, 1, "u8", None),
                                 ("auto", 3, 1, "u8", None))),
    0x2A: ("anti_shake", _layout(("magic", 1, 1, "u8", None), ("enabled", 2, 1, "u8", None))),
    0x2B: ("silent_mode", _layout(("magic", 1, 1, "u8", None), ("mode", 2, 1, "u8", None),
                                  ("wear_state", 3, 1, "u8", None))),
    0x2C: ("device_info", _decode_2c),
    0x2D: ("macs", _layout(("magic", 1, 1, "u8", None), ("master_mac", 2, 6, "mac", MAC),
                           ("slave_mac", 8, 6, "mac", MAC))),
    0x2E: ("whitelist", _decode_whitelist_chunk),
    0x32: ("head_up_angle", _layout(("magic", 1, 1, "u8", None), ("angle", 2, 1, "u8", None),
                                    ("level", 3, 1, "u8", None))),
    0x33: ("glasses_sn", _layout(("magic", 1, 1, "u8", None), ("serial", 2, 16, "ascii", None))),
    0x34: ("device_sn", _layout(("magic", 1, 1, "u8", None), ("serial", 2, 16, "ascii", None))),
    0x35: ("esb_channel", _layout(("status", 1, 1, "status", None), ("channel", 2, 1, "u8", None))),
    0x36: ("notification_count", _layout(("status", 1, 1, "status", None), ("unread", 2, 1, "u8", None))),
    0x37: ("uptime", _layout(("magic", 1, 1, "u8", None), ("seconds", 2, 4, "le", UPTIME),
                             ("session_ready", 6, 1, "u8", None))),
    0x38: ("ancs_enable", _layout(("status", 1, 1, "status", None), ("bonded", 2, 1, "u8", None))),
    0x39: ("running_app", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                  ("sub", 4, 1, "u8", None), ("app", 5, 1, "u8", None))),
    0x3A: ("wear_detection", _layout(("status", 1, 1, "status", None), ("enabled", 2, 1, "u8", None))),
    0x3B: ("raster_config", _layout(("status", 1, 1, "status", None), ("height", 2, 1, "u8", None),
                                    ("depth", 3, 1, "u8", None))),
    0x3C: ("notification_auto_display", _layout(("status", 1, 1, "status", None), ("enabled", 2, 1, "u8", None),
                                                ("seconds", 3, 1, "u8", None))),
    0x3D: ("language_set", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                   ("sub", 4, 1, "u8", None), ("language", 5, 1, "u8", None))),
    0x3E: ("burial_point", lambda d: (d.add("status", 1, 1, "status"), d.rest("counters", 2, USAGE))),
    0x3F: ("hardware", _decode_3f),
    0x47: ("unpair", _status_reply),
    0x4B: ("notification", _status_reply),
    0x4C: ("notification_clear", _status_reply),
    0x4D: ("mtu_set", _status_reply),
    0x4E: ("text_set", _decode_text_ack),
    0x4F: ("notification_auto_display_set", _layout(("status", 1, 1, "status", None),
                                                    ("enabled", 2, 1, "u8", None))),
    0x50: ("dashboard_lock", _layout(("length", 1, 2, "le", None), ("seq", 3, 1, "u8", None),
                                     ("sub", 4, 1, "u8", None), ("value", 5, 1, "u8", None))),
    0x51: ("quick_note_update_task", _framed_reply),
    0x52: ("transcribe", _framed_reply),
    0x53: ("transcribe_status", _framed_reply),
    0x54: ("evenai", _framed_reply),
    0x55: ("evenai_status", _framed_reply),
    0x56: ("evenai_exit", _framed_reply),
    0xF1: ("audio", _decode_f1),
    0xF4: ("debug_text", _decode_f4),
    0xF5: ("event", _decode_f5),
    0xF6: ("whitelist_app_add", _decode_whitelist_chunk),
}


def _text_reply(data):
    text = data.split(b"\x00")[0]
    if not text or any(b < 0x0A or b > 0x7E for b in text):
        return None
    if any(b != 0 for b in data[len(text):]):
        return None
    decoded = text.decode("ascii")
    for prefix, name, masks in _TEXT_REPLIES:
        if decoded.startswith(prefix):
            return decoded, name, masks
    return None


def decode(packet):
    data = bytes(getattr(packet, "data", packet))
    if not data:
        return Decoded(data, "empty")
    text = _text_reply(data)
    if text is not None:
        d = Decoded(data, text[1], text_reply=True)
        d.text, d.text_masks = text[0], text[2]
        d.fields["text"] = d.text
        return d
    if data[:3] == b"NN\x00" and len(data) == 3:
        return Decoded(data, "unknown_command")
    if len(data) >= 3 and data[1] == ERROR and data[2:3].isalpha():
        d = Decoded(data, "error")
        d.add("status", 1, 1, "status")
        d.add("message", 2, len(data) - 2, "ascii")
        return d
    name, decoder = DECODERS.get(data[0], ("0x%02X" % data[0], None))
    d = Decoded(data, name)
    if decoder is not None:
        decoder(d)
    return d


def normalise(packet, keep=()):
    d = decode(packet)
    if d.text is not None:
        text = d.text
        for pattern, category in d.text_masks:
            if category not in keep:
                text = re.sub(pattern, "<%s>" % category, text)
        if d.name == "debug_text":
            return "F4 %r" % text
        return "%r (%d B)" % (text, len(d.data))
    out = ["%02X" % b for b in d.data]
    for offset, length, category in d.spans.values():
        if category is not None and category not in keep:
            if category == AUDIO or category == USAGE:
                out[offset:offset + length] = ["<%s %d B>" % (category, length)]
                continue
            for i in range(offset, offset + length):
                out[i] = ".."
    return " ".join(out)


def transcript(packets, keep=(), skip=(0xF1,), directions=("tx", "rx")):
    lines = []
    for p in packets:
        if p.dir not in directions or (p.data and p.data[0] in skip):
            continue
        lines.append("%s %s" % (p.dir, p.hex if p.dir == "tx" else normalise(p.data, keep)))
    return lines


def events(packets):
    out = []
    for p in packets:
        if p.dir == "rx" and p.data[:1] == b"\xF5":
            d = decode(p.data)
            out.append((p.t, d["event_name"], d.get("level", d.get("charging"))))
    return out
