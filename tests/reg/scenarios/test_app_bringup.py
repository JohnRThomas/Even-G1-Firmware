"""The app's post-connect bring-up, per lens: every request answered with the right echo and length.
"""
import re

from g1reg import Scenario, link, phone, proto

ENABLE = link.ENABLE_AT
START = 20.0
STEP = 0.4                      # the app waits for each reply
REPLY_WITHIN = 1.0
SECONDS = 41
STATE_AT = 40.0

# Fixed wall-clock time for 06 sub 1.
TIME_S, TIME_MS = 0x6914F54E, 0x19A79DE3A0D


def _time_weather(seq, later_s=0):
    return proto.dashboard_time_weather(seq, TIME_S + later_s, TIME_MS + 1000 * later_s, icon=0xFF,
                                        temperature=0xFF, fahrenheit=True, twelve_hour=True)


WHITELIST = proto.whitelist_set(proto.whitelist_json([("nodomain.freeyourgadget.gadgetb", "Gadgetbridge"),
                                                      ("com.discord", "Discord"),
                                                      ("com.google.android.gm", "Gmail")]))


def _ok20(packet):
    """Fixed 20-byte reply."""
    return packet, packet[:1], 20


def _echo(packet, length=None, prefix=None):
    """Echoes the request's first bytes."""
    return packet, prefix if prefix is not None else packet[:5], length or len(packet)


def _hardware_set(packet):
    """26 06 00 SEQ sub C9"""
    return packet, bytes((0x26, 0x06, 0x00, packet[3], packet[4], proto.OK)), 20


# (request, reply prefix or None, reply length) per (offset from START, requests).
NO_REPLY = None
PLAN = {
    "master": [
        (0.0, [
            (proto.burial_point_get(), NO_REPLY, 0),            # 286 B reply exceeds the MTU
            _ok20(proto.uptime_get()),
            (proto.build_info(), b"net build time: ", 200),
            _echo(proto.running_app_get(0x02), 6),
            _echo(proto.running_app_get(0x04), 6),
            _ok20(proto.brightness_get()),
            _ok20(proto.silent_mode_get()),
            _ok20(proto.device_info_get()),
            _ok20(proto.raster_config_get()),
            _hardware_set(proto.display_height_depth(0x00, 3, 3)),
            _echo(proto.dashboard_pane_mode(0x08, 1, 1), 6),
            _echo(_time_weather(0x09), 6),
            _echo(proto.status_get(0x0A), 8),
        ]),
        (6.0, [
            _ok20(proto.brightness_get()),
            _ok20(proto.silent_mode_get()),
            _ok20(proto.device_info_get()),
            _echo(proto.dashboard_pane_mode(0x0B, 1, 1), 6),
            _echo(_time_weather(0x0C, 4), 6),
            _echo(proto.status_get(0x0D), 8),
        ]),
        (9.0, [
            _echo(proto.quick_note_set(0x0F, 1), 10),
            _echo(proto.quick_note_set(0x10, 2), 10),
            _echo(proto.quick_note_set(0x11, 3), 10),
            _echo(proto.quick_note_set(0x12, 4), 10),
            _echo(proto.quick_note_record_info(0x16), 6, prefix=b"\x1E\x06\x00\x00\x01"),
        ]),
        (11.5, [
            _echo(proto.running_app_get(0x17), 6),
            _ok20(proto.head_up_angle_get()),
            _ok20(proto.wear_detection_get()),
            _ok20(proto.anti_shake_get()),
        ]),
        (14.0, [
            _echo(proto.language_set(0x1A, 2), 6),
            _echo(proto.language_set(0x1B, 2), 6),
        ]),
        (16.0, [  # cloud settings sync
            _ok20(proto.head_up_angle_get()),
            _ok20(proto.head_up_angle_set(0x14, 1)),
            _ok20(proto.notification_auto_display_set(True, 6)),
            _hardware_set(proto.mic_on_head_up(0x00, on=False)),
            _echo(proto.head_up_action_get(0x00), 6),
            _ok20(proto.hardware_get(5)),
            _ok20(proto.hardware_get(7)),
        ]),
    ],
    "slave": [
        (0.0, [
            _ok20(proto.uptime_get()),
            (proto.build_info(), b"net build time: ", 200),
            _echo(proto.running_app_get(0x02), 6),
            _echo(proto.running_app_get(0x04), 6),
            _ok20(proto.silent_mode_get()),
            _ok20(proto.device_info_get()),
            _hardware_set(proto.display_height_depth(0x00, 3, 3)),
            _echo(proto.dashboard_pane_mode(0x08, 1, 1), 6),
            _echo(_time_weather(0x09), 6),
        ]),
        (6.0, [
            _ok20(proto.silent_mode_get()),
            _ok20(proto.device_info_get()),
            _echo(proto.dashboard_pane_mode(0x0B, 1, 1), 6),
            _echo(_time_weather(0x0C, 4), 6),
        ]),
        (9.0, [
            _echo(proto.quick_note_set(0x0F, 1), 10),
            _echo(proto.quick_note_set(0x10, 2), 10),
            _echo(proto.quick_note_set(0x11, 3), 10),
            _echo(proto.quick_note_set(0x12, 4), 10),
        ]),
        (11.5, [
            _echo(proto.running_app_get(0x17), 6),
            _ok20(proto.wear_detection_get()),
        ]),
        (14.0, [
            _echo(proto.language_set(0x1A, 2), 6),
            _echo(proto.language_set(0x1B, 2), 6),
        ]),
        (16.0, [  # cloud settings sync
            (WHITELIST[0], b"\x04\xCB", 2),
            (WHITELIST[1], b"\x04\xC9", 2),
            _ok20(proto.notification_auto_display_get()),
            _ok20(proto.notification_auto_display_set(True, 6)),
        ]),
    ],
}


def _schedule(lens):
    out = []
    for offset, requests in PLAN[lens]:
        for i, (request, prefix, length) in enumerate(requests):
            out.append((START + offset + i * STEP, request, prefix, length))
    return out


BUILD_VERSION = re.compile(r"\[Build Info: Ver:v(\d+\.\d+\.\d+) ")


class AppBringup(Scenario):
    name = "app_bringup"
    seconds = SECONDS
    description = "the app's bring-up after connect (app_sequence.md 3/4), per lens, answered; transcript = vendor"
    frames = False

    def build(self, tl):
        link.bring_up(tl)
        for lens in link.LENSES:
            for t, request, _, _ in _schedule(lens):
                tl.at(t, lens, phone.send(request))
        link.query_state(tl, STATE_AT, "end")

    def check(self, run):
        c = run.check
        for lens in link.LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            c.phone_lacks("disconnected", lens)
            c.phone_lacks("link dropped", lens)
            link.check_paired(c, lens, after=ENABLE)
            link.check_answered(c, lens, proto.mtu_set(), b"\x4D\xC9", ENABLE, within=link.PAIR_WITHIN)
            session = link.check_session(c, lens, ENABLE)
            if session is not None:
                c.true(session.t < START, "F5 11 at %.2f s, after the bring-up started" % session.t, lens)
            link.check_state(c, lens, "end")
            self._requests(c, run, lens)
            packets = run.log.packets_of(lens, after=START - 0.01)
            c.ref_equal("transcript_" + lens, proto.transcript(packets, skip=(0xF1, 0xF5)), lens=lens,
                        message="normalised bring-up transcript")
            names = [name for _, name, _ in proto.events(run.log.packets_of(lens, "rx", ENABLE))]
            c.ref_equal("events_" + lens, names, lens=lens, message="F5 events from the phone's enable on")
        self._device_info(c, run)
        self._burial_point(c, run)

    def _requests(self, c, run, lens):
        schedule = _schedule(lens)
        sent = run.log.packets_of(lens, "tx", START - 0.01)
        c.equal([p.hex for p in sent], [r.hex(" ").upper() for _, r, _, _ in schedule],
                "requests the phone sent from %.1f s on" % START, lens)
        replies = run.log.packets_of(lens, "rx", START - 0.01)
        used = set()
        for tx, (_, request, prefix, length) in zip(sent, schedule):
            if prefix is NO_REPLY:
                continue
            reply = next((p for p in replies if p.index not in used and tx.t <= p.t <= tx.t + REPLY_WITHIN
                          and p.data.startswith(prefix)), None)
            if reply is None:
                c.fail("no reply starting with %s to %s within %.1f s" % (prefix.hex(" ").upper(), tx.hex, REPLY_WITHIN),
                       lens, (tx.t, tx.t + REPLY_WITHIN),
                       "\n".join(repr(p) for p in replies if tx.t <= p.t <= tx.t + REPLY_WITHIN and p.data[:1] != b"\xF1"))
                continue
            used.add(reply.index)
            c.equal(len(reply.data), length, "length of the reply to %s" % tx.hex, lens)

    def _device_info(self, c, run):
        version = {}
        for lens in link.LENSES:
            line = c.log_has(BUILD_VERSION, lens, before=2.0)
            version[lens] = BUILD_VERSION.search(line.text).group(1) if line else None
        for lens in link.LENSES:
            infos = [p for p in run.log.packets_of(lens, "rx") if p.data[:2] == b"\x2C\x66"]
            c.equal(len(infos), 3, "2C replies (link-up, glass info, second glass info)", lens)
            for p in infos:
                d = proto.decode(p.data)
                expected_master = version["master"] if lens == "master" else "0.0.0"
                c.equal((d["master_version"], d["slave_version"]), (expected_master, version["slave"]),
                        "versions in the 2C reply at %.2f s (master's, slave's)" % p.t, lens)
                c.true(0 <= d["battery_left"] <= 100 and 0 <= d["battery_right"] <= 100,
                       "battery bytes out of range: %s" % p.hex, lens)
            if infos:
                c.ref_equal("device_info_battery_" + lens, proto.normalise(infos[-1].data, keep=(proto.BATTERY,)),
                            lens=lens, message="2C reply with the battery bytes kept")

    def _burial_point(self, c, run):
        tx = c.packet("master", "tx", proto.burial_point_get(), START - 0.01, START + 1.0)
        if tx is None:
            return
        c.log_has("Failed to send data over BLE connection: ret -12 len 286", "master", after=tx.t, before=tx.t + 1.0)
        late = [p for p in run.log.packets_of("master", "rx", tx.t) if p.data[:1] == b"\x3E"]
        c.equal([p.hex for p in late], [], "3E replies", "master")


app_bringup = AppBringup()
