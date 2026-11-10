"""App-written settings survive a 5-tap watchdog reboot; the master forwards the brightness level
and 26 sub 5/7 to the slave.
"""
from g1reg import Scenario, imu, link, phone, proto, query, touch

LENSES = link.LENSES
DON_AT = 8.0
READ_SEEDED_AT = 18.0
SET_AT = 21.0
READ_SET_AT = 25.0
REBOOT_AT = 34.0
MTU_AGAIN_AT = 37.0
WDT_AT = 45.0
READ_AFTER_AT = 52.0
STEP = 0.4
SECONDS = 58
STATE_AT = 57.0

BRIGHTNESS, ANGLE, DOUBLE_TAP = 0x10, 40, 2
SETS = {
    "master": [proto.brightness_set(BRIGHTNESS, auto=False), proto.head_up_angle_set(ANGLE, 1),
               proto.silent_mode_set(True), proto.wear_detection_set(True),
               proto.double_tap_action(0x20, DOUBLE_TAP), proto.long_press_enable(0x21, True),
               proto.mic_on_head_up(0x22, on=False)],
    "slave": [proto.silent_mode_set(True), proto.wear_detection_set(True)],
}
SET_REPLIES = {0x01: (b"\x01\xC9", 20), 0x0B: (b"\x0B\xC9", 20), 0x03: (b"\x03\xC9", 20), 0x27: (b"\x27\xC9", 20),
               0x26: (None, 20)}
READS = [
    (proto.brightness_get(), ("level", "auto")),
    (proto.head_up_angle_get(), ("angle", "level")),
    (proto.silent_mode_get(), ("mode",)),
    (proto.wear_detection_get(), ("enabled",)),
    (proto.hardware_get(5), ("value",)),
    (proto.hardware_get(7), ("value",)),
    (proto.hardware_get(8), ("value",)),
]
EXPECTED = {
    "master": {"29": (BRIGHTNESS, 0), "32": (ANGLE, 1), "2B": (0x0C,), "3A": (1,),
               "3F 05": (DOUBLE_TAP,), "3F 07": (1,), "3F 08": (1,)},
    "slave": {"29": (BRIGHTNESS, 1), "2B": (0x0C,), "3A": (1,), "3F 05": (DOUBLE_TAP,), "3F 07": (1,)},
}
# load_usr_setting() resets silent mode to off on every boot.
AFTER_REBOOT = {lens: dict(values, **{"2B": (0x0A,)}) for lens, values in EXPECTED.items()}


def _key(request):
    return request.hex(" ").upper()


class SettingsPersist(Scenario):
    name = "settings_persist"
    seconds = SECONDS
    description = "01/0B/03/27/26 sub 5,7,8 set, both lenses rebooted by 5 taps, read back with 29/32/2B/3A/3F"
    frames = False

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        for start in (READ_SEEDED_AT, READ_SET_AT, READ_AFTER_AT):
            for i, (request, _) in enumerate(READS):
                tl.at(start + i * STEP, "both", phone.send(request))
        for lens in LENSES:
            for i, request in enumerate(SETS[lens]):
                tl.at(SET_AT + i * STEP, lens, phone.send(request))
        for i in range(5):
            tl.at(REBOOT_AT + i * 0.2, "both", touch.tap(80))
        tl.at(MTU_AGAIN_AT, "both", phone.send(proto.mtu_set()))
        tl.at(WDT_AT, "both", query("sysbus.twim1.npm1300 WatchdogResetCount", "watchdog_resets"))
        link.query_state(tl, STATE_AT, "end")

    def _read(self, c, run, lens, start, tag):
        values, replies = {}, []
        for i, (request, fields) in enumerate(READS):
            t = start + i * STEP
            prefix = request[:2] if request[0] == 0x3F else request[:1]     # 3F <sub> C9 <value>
            _, reply = link.check_answered(c, lens, request, prefix, t - 0.01, within=1.5)
            if reply is None:
                replies.append(None)
                continue
            d = proto.decode(reply.data)
            values[_key(request)] = tuple(d[f] for f in fields)
            replies.append(proto.normalise(reply.data))
        c.ref_equal("%s_%s" % (tag, lens), replies, lens=lens, message="read-backs (%s)" % tag)
        return values

    def check(self, run):
        c = run.check
        # "sync to slave failed" is normal for a while after the reboot.
        if not link.check_esb(c, before=REBOOT_AT):
            return
        for lens in LENSES:
            c.boots(lens, 2)
            c.no_fatal(lens)
            c.log_lacks("disconnect because invalid mac", lens=lens)
            c.phone_lacks("pairing failed", lens)
            link.check_paired(c, lens, after=link.ENABLE_AT)
            link.check_session(c, lens, link.ENABLE_AT)
            link.check_state(c, lens, "end")

            self._read(c, run, lens, READ_SEEDED_AT, "seeded")
            for i, request in enumerate(SETS[lens]):
                prefix, length = SET_REPLIES[request[0]]
                if prefix is None:                           # 26 len16 SEQ sub -> 26 06 00 SEQ sub C9
                    prefix = bytes((0x26, 0x06, 0x00, request[3], request[4], proto.OK))
                _, reply = link.check_answered(c, lens, request, prefix, SET_AT + i * STEP - 0.01, within=1.5)
                if reply is not None:
                    c.equal(len(reply.data), length, "length of the reply to %s" % _key(request), lens)
            before = self._read(c, run, lens, READ_SET_AT, "set")
            for key, value in EXPECTED[lens].items():
                c.equal(before.get(key), value, "%s right after the set" % key, lens)

            c.log_has("5 click, reboot now", lens, after=REBOOT_AT, before=REBOOT_AT + 3.0)
            banners = run.log.boots(lens)
            if len(banners) == 2:
                c.true(REBOOT_AT < banners[1].t < REBOOT_AT + 4.0, "second boot at %.2f s" % banners[1].t, lens)
                c.log_has("read user settings success!", lens, after=banners[1].t, before=banners[1].t + 3.0)
            c.equal(c.value("watchdog_resets", lens), 1, "npm1300 WatchdogResetCount", lens)
            dropped = c.phone_has("link dropped: the lens was reset", lens, REBOOT_AT, REBOOT_AT + 4.0)
            if dropped is not None:
                connect = link.check_reconnected(c, lens, dropped.t, bonded=True)
                if connect is not None:
                    link.check_answered(c, lens, proto.mtu_set(), b"\x4D\xC9", min(connect.t, MTU_AGAIN_AT),
                                        within=link.PAIR_WITHIN)
                    link.check_session(c, lens, connect.t, within=READ_AFTER_AT - connect.t)
            after = self._read(c, run, lens, READ_AFTER_AT, "after_reboot")
            for key, value in AFTER_REBOOT[lens].items():
                c.equal(after.get(key), value, "%s after the reboot" % key, lens)


settings_persist = SettingsPersist()
