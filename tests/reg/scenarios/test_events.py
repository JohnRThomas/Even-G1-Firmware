"""Unsolicited F5 events and 22 dashboard status from taps, head moves, long presses and wear
changes. A single tap on the dashboard is reported as 22 08 by the master only, not as F5 01.
"""
from g1reg import Scenario, imu, lit_between, link, monitor, phone, proto, touch

LENSES = link.LENSES
DON_AT = 8.0
DASHBOARD = lit_between(1000, 640 * 480)
BLANK = lit_between(0, 0)
TAP_GAP = 0.2                   # 0.2 s apart: one multi-tap; 0.4 s: separate
TAP_MS = 80


def _taps(tl, t, lens, count):
    for i in range(count):
        tl.at(t + i * TAP_GAP, lens, touch.tap(TAP_MS))


def _describe(packet):
    d = proto.decode(packet.data)
    if d.name == "event":
        return d["event_name"] if d.get("level") is None else "%s %d" % (d["event_name"], d["level"])
    return proto.normalise(packet.data)


def _unsolicited(run, lens, after, before):
    """The master's 21 quick-note packet is excluded; the references lack it."""
    return [p for p in run.log.packets_of(lens, "rx", after, before) if p.data[:1] in (b"\xF5", b"\x22")]


def _start(tl):
    tl.at(DON_AT, "both", imu.gesture("don"))
    link.bring_up(tl)


def _common(c, run):
    if not link.check_esb(c):
        return False
    for lens in LENSES:
        c.boots(lens, 1)
        c.no_fatal(lens)
        c.phone_lacks("disconnected", lens)
        c.phone_lacks("link dropped", lens)
        link.check_paired(c, lens, after=link.ENABLE_AT)
        link.check_session(c, lens, link.ENABLE_AT)
        link.check_state(c, lens, "end")
    return True


def _expect_events(c, run, lens, names, after, before):
    """In order; others may come between."""
    t = after
    for name in names:
        found = next((p for p in run.log.packets_of(lens, "rx", t, before)
                      if p.data[:1] == b"\xF5" and proto.decode(p.data)["event_name"] == name), None)
        if found is None:
            c.fail("no F5 %s event between %.2f and %.2f s" % (name, t, before), lens, (after, before),
                   "\n".join(repr(p) for p in _unsolicited(run, lens, after, before)) or "nothing from the lens")
            return None
        c.checks += 1
        t = found.t
    return True


class Gestures(Scenario):
    name = "events_gestures"
    seconds = 53
    description = "taps, double tap, head up/down, triple tap (silent mode) on the dashboard -> 22 / F5 events, 2B"
    STATE_AT = 52.0
    # the window of a step ends at the next step
    STEPS = [
        (20.0, "master", ("tap", 1), "tap_master"),
        (23.0, "slave", ("tap", 1), "tap_slave"),
        (26.0, "master", ("tap", 2), "double_tap_master"),
        (30.0, "both", ("imu", "head_up"), "head_up"),
        (34.0, "both", ("imu", "head_down"), "head_down"),
        (38.0, "both", ("imu", "head_up"), "head_up_again"),
        (42.0, "master", ("tap", 3), "triple_tap_on"),
        (46.0, "master", ("tap", 3), "triple_tap_off"),
    ]
    SILENT_GET = (44.5, 48.5)

    def build(self, tl):
        _start(tl)
        for t, lens, (kind, arg), _ in self.STEPS:
            if kind == "tap":
                _taps(tl, t, lens, arg)
            else:
                tl.at(t, lens, imu.gesture(arg))
        for t in self.SILENT_GET:
            tl.at(t, "both", phone.send(proto.silent_mode_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def _window(self, label):
        times = [s[0] for s in self.STEPS] + [self.STATE_AT]
        i = [s[3] for s in self.STEPS].index(label)
        return times[i], times[i + 1]

    def check(self, run):
        c = run.check
        if not _common(c, run):
            return

        for _, _, _, label in self.STEPS:
            after, before = self._window(label)
            for lens in LENSES:
                c.ref_equal("%s_%s" % (label, lens), [_describe(p) for p in _unsolicited(run, lens, after, before)],
                            lens=lens, message="what the %s lens sent after %s" % (lens, label))

        after, before = self._window("tap_master")
        c.log_has("#############################single click", "master", after=after, before=after + 1.5)
        c.packet("master", "rx", "22 08", after, before)
        c.true(not [p for p in run.log.packets_of("master", "rx", after, before) if p.data[:2] == b"\xF5\x01"],
               "F5 01 after a single tap on the dashboard", "master")
        after, before = self._window("tap_slave")
        c.log_has("#############################single click", "slave", after=after, before=after + 1.5)
        c.equal([p.hex for p in _unsolicited(run, "slave", after, before)], [], "what the slave sent after its tap",
                "slave")

        after, before = self._window("double_tap_master")
        c.log_has("#############################double click", "master", after=after, before=after + 1.5)
        _expect_events(c, run, "master", ["double_tap", "dashboard_close"], after, before)
        _expect_events(c, run, "slave", ["dashboard_close"], after, before)

        for label, master_events, marker in (("head_up", ["head_up", "dashboard_open"], "look up####"),
                                             ("head_down", ["head_down", "dashboard_close"], "bow head####"),
                                             ("head_up_again", ["head_up", "dashboard_open"], "look up####")):
            after, before = self._window(label)
            c.log_has(marker, "master", after=after, before=after + 3.0)
            _expect_events(c, run, "master", master_events, after, before)
            _expect_events(c, run, "slave", master_events[1:], after, before)
            if label != "head_down":
                c.packet("master", "rx", "22 0A", after, before)
            c.true(not [p for p in run.log.packets_of("slave", "rx", after, before)
                        if p.data[:2] in (b"\xF5\x02", b"\xF5\x03")], "head events from the slave", "slave")

        after, before = self._window("triple_tap_on")
        c.log_has("#############################triple click", "master", after=after, before=after + 1.5)
        c.log_has("#############################enter not disturb", "master", after=after, before=after + 2.0)
        _expect_events(c, run, "master", ["silent_mode_on", "dashboard_close"], after, before)
        _expect_events(c, run, "slave", ["dashboard_close"], after, before)
        after, before = self._window("triple_tap_off")
        c.log_has("#############################exit not disturb", "master", after=after, before=after + 2.0)
        _expect_events(c, run, "master", ["silent_mode_off"], after, before)
        for t, mode in zip(self.SILENT_GET, (0x0C, 0x0A)):
            for lens in LENSES:
                _, reply = link.check_answered(c, lens, proto.silent_mode_get(), b"\x2B\x69", t, within=1.0)
                if reply is not None:
                    d = proto.decode(reply.data)
                    c.equal((d["mode"], d["wear_state"]), (mode, 0x06), "2B at %.1f s (silent mode, wear state)" % t,
                            lens)
                    c.ref_equal("silent_mode_%g_%s" % (t, lens), proto.normalise(reply.data), lens=lens)

        for lens in LENSES:
            frames = run.frames[lens]
            for t, pred, what in ((19.9, DASHBOARD, "the dashboard"), (25.9, DASHBOARD, "the dashboard"),
                                  (29.9, BLANK, "nothing after the double tap"),
                                  (33.9, DASHBOARD, "the dashboard after head up"),
                                  (37.9, BLANK, "nothing after head down"),
                                  (41.9, DASHBOARD, "the dashboard after head up"),
                                  (45.9, BLANK, "nothing in silent mode"),
                                  (51.9, DASHBOARD, "the dashboard after silent mode")):
                shown = frames.last_before(t)
                c.true(shown is not None and pred(shown, frames), "%s on the panel at %.1f s: %s"
                       % (what, t, shown.describe() if shown else "no frame"), lens)
            picture = c.frame_appears(lens, lit_between(100, 999), 46.0, 50.0)
            if picture is not None:
                shown = frames.last_before(picture.t + 0.3)
                c.ref_close("exit_silent_picture_lit_" + lens, shown.lit, rel=0.05, lens=lens,
                            message="lit pixels of the exit-silent-mode picture")


class LongPress(Scenario):
    name = "events_long_press"
    seconds = 48
    description = "long press on the master (quick note) and on the slave (Even AI: F5 17, F5 18 on release)"
    STATE_AT = 47.0
    MASTER_PRESS, MASTER_RELEASE = 20.0, 22.0
    SLAVE_PRESS, SLAVE_RELEASE = 36.0, 38.0

    def build(self, tl):
        _start(tl)
        tl.at(self.MASTER_PRESS, "master", touch.press())
        tl.at(self.MASTER_RELEASE, "master", touch.release())
        tl.at(self.SLAVE_PRESS, "slave", touch.press())
        tl.at(self.SLAVE_RELEASE, "slave", touch.release())
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        if not _common(c, run):
            return
        windows = {"master_long_press": (self.MASTER_PRESS, self.SLAVE_PRESS),
                   "slave_long_press": (self.SLAVE_PRESS, self.STATE_AT)}
        for label, (after, before) in windows.items():
            for lens in LENSES:
                c.ref_equal("%s_%s" % (label, lens), [_describe(p) for p in _unsolicited(run, lens, after, before)],
                            lens=lens, message="what the %s lens sent after the %s" % (lens, label.replace("_", " ")))
        for lens, press, release in (("master", self.MASTER_PRESS, self.MASTER_RELEASE),
                                     ("slave", self.SLAVE_PRESS, self.SLAVE_RELEASE)):
            c.log_has("turn on the mic and start to speak!", lens, after=press, before=press + 1.5)
            c.log_has("#############################Long press end", lens, after=release, before=release + 1.5)
        for lens in LENSES:
            c.true(not [p for p in run.log.packets_of(lens, "rx", self.MASTER_PRESS) if p.data[:2] == b"\xF5\x12"],
                   "F5 12 after a long press", lens)
        after, before = windows["master_long_press"]
        c.true(not [p for p in run.log.packets_of("master", "rx", after, before) if p.data[:2] in (b"\xF5\x17", b"\xF5\x18")],
               "F5 17/18 after the master's long press", "master")
        record = c.packet("master", "rx", "21", self.MASTER_RELEASE, self.MASTER_RELEASE + 2.0)
        if record is not None:
            d = proto.decode(record.data)
            c.equal((d["length"], d["count"], d.get("record1")), (15, 1, 1),
                    "quick-note records announced after the release (length, count, first id)", "master")
        press = c.packet("slave", "rx", "F5 17", self.SLAVE_PRESS, self.SLAVE_RELEASE)
        c.packet("slave", "rx", "F5 18", self.SLAVE_RELEASE, self.SLAVE_RELEASE + 1.5)
        if press is not None:
            c.true(press.t - self.SLAVE_PRESS < 1.5, "F5 17 %.2f s after the press" % (press.t - self.SLAVE_PRESS),
                   "slave")
        c.true(not [p for p in run.log.packets_of("master", "rx", self.SLAVE_PRESS) if p.data[:2] in (b"\xF5\x17", b"\xF5\x18")],
               "F5 17/18 from the master", "master")


class Wear(Scenario):
    """Wear is the ESB RSSI between the lenses (worn above 50, not worn below 40), only with wear
    detection on. No don: with the dashboard up the not-worn count is 60 s, not 3 s.
    """
    name = "events_wear"
    seconds = 48
    description = "wear detection on (27 01), ESB RSSI 30 -> F5 07 not worn, 60 -> F5 06 worn; 2B / 3A read back"
    STATE_AT = 47.0
    WEAR_ON_AT = 18.0
    OFF_AT = 22.0                   # head off
    READ_OFF_AT = 33.0
    ON_AT = 35.0                    # the model's default
    READ_ON_AT = 44.0
    RSSI = "sysbus.radio RssiSample %d"

    def build(self, tl):
        link.bring_up(tl)
        tl.at(self.WEAR_ON_AT, "both", phone.send(proto.wear_detection_set(True)))
        tl.at(self.WEAR_ON_AT + 0.5, "both", phone.send(proto.wear_detection_get()))
        tl.at(self.OFF_AT, "both", monitor(self.RSSI % 30))
        tl.at(self.ON_AT, "both", monitor(self.RSSI % 60))
        for t in (self.READ_OFF_AT, self.READ_ON_AT):
            tl.at(t, "both", phone.send(proto.silent_mode_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        if not _common(c, run):
            return
        for lens in LENSES:
            _, reply = link.check_answered(c, lens, proto.wear_detection_set(True), b"\x27\xC9", self.WEAR_ON_AT)
            _, reply = link.check_answered(c, lens, proto.wear_detection_get(), b"\x3A\xC9", self.WEAR_ON_AT)
            if reply is not None:
                c.equal(proto.decode(reply.data)["enabled"], 1, "wear detection after 27 01", lens)
            for label, (after, before) in (("wear_on", (self.WEAR_ON_AT, self.OFF_AT)),
                                           ("off_head", (self.OFF_AT, self.ON_AT)),
                                           ("on_head", (self.ON_AT, self.STATE_AT))):
                c.ref_equal("%s_%s" % (label, lens), [_describe(p) for p in _unsolicited(run, lens, after, before)],
                            lens=lens, message="what the %s lens sent (%s)" % (lens, label))
            off = c.packet(lens, "rx", "F5 07", self.OFF_AT, self.READ_OFF_AT)
            if off is not None:
                c.log_has("EVENT_UNWARED_OUTBOX", lens, after=self.OFF_AT, before=off.t + 0.5)
            on = c.packet(lens, "rx", "F5 06", self.ON_AT, self.READ_ON_AT)
            if on is not None:
                c.log_has("EVENT_ENTER_WARED", lens, after=self.ON_AT, before=on.t + 0.5)
            for t, state in ((self.READ_OFF_AT, 0x07), (self.READ_ON_AT, 0x06)):
                _, reply = link.check_answered(c, lens, proto.silent_mode_get(), b"\x2B\x69", t, within=1.0)
                if reply is not None:
                    c.equal(proto.decode(reply.data)["wear_state"], state, "2B wear state at %.0f s" % t, lens)


SCENARIOS = [Gestures(), LongPress(), Wear()]
