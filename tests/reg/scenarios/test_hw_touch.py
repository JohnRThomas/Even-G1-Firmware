"""Touch bars of both lenses to the panel and the phone. Presses within 0.305 s form one gesture;
held 0.46 s is a long press, ending with key event 5 if released after 1.1 s. Double tap action 0
closes the dashboard; 4 also opens it.
"""
from g1reg import Scenario, imu, lit_between, link, phone, proto, query, region_blank, region_nonblank, touch
from g1reg.log import BOOT_BANNER

LENSES = link.LENSES
DON_AT = 8.0
TAP_MS = 80
TAP_GAP = 0.2                   # one gesture (< 0.305 s)
DECIDED_WITHIN = 1.5            # 0.3 s settle + 0.25 s wake + load
EVENT_WITHIN = 2.0

DASHBOARD = lit_between(1000, 640 * 480)
DARK = lit_between(0, 0)
# Centred icon and word, nothing over the dashboard panes.
PICTURE = lit_between(50, 1000) & region_blank(0, 0, 220, 480) & region_blank(400, 0, 240, 480)
# Text rows mid-panel, blank where the clock digits are; ref frames skip the animated icon.
EVEN_AI_TEXT = (100, 0, 540, 480)
LISTENING = region_blank(60, 235, 100, 35) & region_nonblank(200, 318, 240, 22)

TOUCH_EVENTS = {"single_tap", "double_tap", "silent_mode_on", "silent_mode_off", "dashboard_open",
                "dashboard_close", "long_press_held", "long_press_released", "feature_double_tap"}


def taps(tl, t, lens, count):
    for i in range(count):
        tl.at(t + TAP_GAP * i, lens, touch.tap(TAP_MS))


def last_release(t, count):
    """The model presses 20 ms after Tap."""
    return t + TAP_GAP * (count - 1) + 0.02 + TAP_MS / 1000.0


def gesture_packets(run, lens, after, before):
    out = []
    for p in run.log.packets_of(lens, "rx", after, before):
        d = proto.decode(p.data)
        if d.name == "event" and d["event_name"] in TOUCH_EVENTS:
            out.append(d["event_name"])
        elif d.name == "status_tap":
            out.append("status_tap " + proto.normalise(p.data))
    return out


def pin_events(c, run, label, after, before):
    for each in LENSES:
        c.ref_equal("events_%s_%s" % (label, each), gesture_packets(run, each, after, before), lens=each,
                    message="gesture packets after the %s (%s lens)" % (label, each))


def event_from(c, lens, event, after, within=EVENT_WITHIN):
    return c.packet(lens, "rx", bytes((0xF5, event)), after, after + within)


def common(c, lens, boots=1):
    c.boots(lens, boots)
    c.no_fatal(lens)
    link.check_paired(c, lens, after=link.ENABLE_AT)


class HwTouch(Scenario):
    name = "hw_touch"
    seconds = 46
    description = "taps on both lenses: single, double closes / opens the dashboard, triple silent on / off, long press"
    SINGLE = 18.0
    DOUBLE_CLOSE = 21.0             # seeded action 0
    SET_ACTION = 23.0
    DOUBLE_OPEN = 25.0
    DOUBLE_CLOSE_2 = 28.0           # action 4
    TRIPLE_ON = 31.0
    READ_ON = 34.0
    TRIPLE_OFF = 36.0
    READ_OFF = 39.0
    PRESS, RELEASE = 40.0, 43.0

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        taps(tl, self.SINGLE, "master", 1)
        taps(tl, self.DOUBLE_CLOSE, "master", 2)
        tl.at(self.SET_ACTION, "master", phone.send(proto.double_tap_action(0, 4)))
        taps(tl, self.DOUBLE_OPEN, "slave", 2)
        taps(tl, self.DOUBLE_CLOSE_2, "master", 2)
        taps(tl, self.TRIPLE_ON, "master", 3)
        tl.at(self.READ_ON, "both", phone.send(proto.silent_mode_get()))
        taps(tl, self.TRIPLE_OFF, "master", 3)
        tl.at(self.READ_OFF, "both", phone.send(proto.silent_mode_get()))
        tl.at(self.PRESS, "slave", touch.press())
        tl.at(self.RELEASE, "slave", touch.release())

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        for each in LENSES:
            common(c, each)
            c.frame_holds(each, DASHBOARD, self.SINGLE - 2.0, self.SINGLE)

        def decided(marker, lens, t, count):
            end = last_release(t, count)
            return c.log_has(marker, lens, after=end, before=end + DECIDED_WITHIN)

        decided("#####single click", "master", self.SINGLE, 1)
        c.log_has("key event trigger, type 1", "master", after=self.SINGLE, before=self.SINGLE + DECIDED_WITHIN + 0.5)
        for each in LENSES:
            c.log_has("ui_DashBoard_task(): received key press event", each, after=self.SINGLE,
                      before=self.SINGLE + DECIDED_WITHIN + 1.0)
            c.frame_holds(each, DASHBOARD, self.SINGLE, self.DOUBLE_CLOSE)
        c.packet("master", "rx", b"\x22\x08", self.SINGLE, self.SINGLE + EVENT_WITHIN)
        pin_events(c, run, "single", self.SINGLE, self.DOUBLE_CLOSE)

        decided("#####double click", "master", self.DOUBLE_CLOSE, 2)
        event_from(c, "master", 0x00, self.DOUBLE_CLOSE)
        self.dark(c, self.DOUBLE_CLOSE, self.SET_ACTION)
        pin_events(c, run, "double_close", self.DOUBLE_CLOSE, self.SET_ACTION)

        _, reply = link.check_answered(c, "master", proto.double_tap_action(0, 4), b"\x26", self.SET_ACTION,
                                       within=1.0)
        if reply is not None:
            c.ref_equal("double_tap_action_reply", proto.normalise(reply.data), lens="master")
        decided("#####double click", "slave", self.DOUBLE_OPEN, 2)
        for each in LENSES:
            if c.frame_appears(each, DASHBOARD, self.DOUBLE_OPEN, self.DOUBLE_OPEN + 2.5) is not None:
                c.ref_frame("dashboard_after_double_tap_" + each,
                            run.frames[each].last_before(self.DOUBLE_CLOSE_2 - 0.1), lens=each)
        pin_events(c, run, "double_open", self.DOUBLE_OPEN, self.DOUBLE_CLOSE_2)

        decided("#####double click", "master", self.DOUBLE_CLOSE_2, 2)
        self.dark(c, self.DOUBLE_CLOSE_2, self.TRIPLE_ON)
        pin_events(c, run, "double_close_2", self.DOUBLE_CLOSE_2, self.TRIPLE_ON)

        decided("#####triple click", "master", self.TRIPLE_ON, 3)
        c.log_has("#####enter not disturb", "master", after=self.TRIPLE_ON, before=self.TRIPLE_ON + 3.0)
        event_from(c, "master", 0x04, self.TRIPLE_ON)
        self.picture(c, run, "silent_on", self.TRIPLE_ON, self.READ_ON)
        pin_events(c, run, "triple_on", self.TRIPLE_ON, self.TRIPLE_OFF)
        self.silent_mode(c, "on", self.READ_ON, 0x0C)

        decided("#####triple click", "master", self.TRIPLE_OFF, 3)
        c.log_has("#####exit not disturb", "master", after=self.TRIPLE_OFF, before=self.TRIPLE_OFF + 3.0)
        event_from(c, "master", 0x05, self.TRIPLE_OFF)
        self.picture(c, run, "silent_off", self.TRIPLE_OFF, self.READ_OFF)
        pin_events(c, run, "triple_off", self.TRIPLE_OFF, self.PRESS)
        self.silent_mode(c, "off", self.READ_OFF, 0x0A)

        held = c.log_has("turn on the mic and start to speak!", "slave", after=self.PRESS + 0.46,
                         before=self.PRESS + 1.5)
        c.log_has("key event trigger, type 4", "slave", after=self.PRESS, before=self.PRESS + 1.5)
        event_from(c, "slave", 0x17, self.PRESS)
        for each in LENSES:
            shown = c.frame_appears(each, LISTENING, self.PRESS, self.PRESS + 3.0)
            if shown is not None:
                c.ref_frame("even_ai_listening_" + each, run.frames[each].last_before(self.RELEASE), lens=each,
                            region=EVEN_AI_TEXT)
        ended = c.log_has("#####Long press end", "slave", after=self.RELEASE + 0.3, before=self.RELEASE + 1.5)
        c.log_has("key event trigger, type 5", "slave", after=self.RELEASE, before=self.RELEASE + 1.5)
        event_from(c, "slave", 0x18, self.RELEASE)
        c.log_lacks("Short press end", lens="slave", after=self.PRESS, before=run.seconds)
        if held is not None and ended is not None:
            c.note("long press: key event 4 %.2f s after the press, key event 5 %.2f s after the release"
                   % (held.t - self.PRESS, ended.t - self.RELEASE))
        pin_events(c, run, "long_press", self.PRESS, run.seconds)

    @staticmethod
    def dark(c, after, before):
        for each in LENSES:
            dark = c.frame_appears(each, DARK, after, after + 2.5)
            if dark is not None:
                c.frame_holds(each, DARK, dark.t, before)

    @staticmethod
    def picture(c, run, label, after, before):
        for each in LENSES:
            shown = c.frame_appears(each, PICTURE, after, before)
            if shown is not None:
                # The icon draws in over ~0.5 s; compare the finished picture.
                c.ref_frame("%s_%s" % (label, each), run.frames[each].last(PICTURE, shown.t, before), lens=each)

    @staticmethod
    def silent_mode(c, label, t, mode):
        for each in LENSES:
            _, reply = link.check_answered(c, each, proto.silent_mode_get(), b"\x2B", t, within=1.0)
            if reply is not None:
                c.equal(proto.decode(reply.data)["mode"], mode, "0x2B silent mode %s" % label, each)
                c.ref_equal("silent_mode_%s_%s" % (label, each), proto.normalise(reply.data), lens=each)


class HwTouchReboot(Scenario):
    name = "hw_touch_reboot"
    seconds = 42
    description = "five taps reboot the master through the PMIC watchdog; a stored setting reads back after it"
    READ_BEFORE = 16.0
    SET = 17.0
    READ_SET = 19.0
    TAPS = 22.0
    MTU_AGAIN = 25.5
    READ_AFTER = 34.0
    ACTION = 1

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.READ_BEFORE, "both", phone.send(proto.hardware_get(5)))
        tl.at(self.SET, "master", phone.send(proto.double_tap_action(0, self.ACTION)))
        tl.at(self.READ_SET, "both", phone.send(proto.hardware_get(5)))
        taps(tl, self.TAPS, "master", 5)
        tl.at(self.MTU_AGAIN, "master", phone.send(proto.mtu_set()))
        tl.at(self.READ_AFTER, "both", phone.send(proto.hardware_get(5)))
        tl.at(self.READ_AFTER, "both", query("sysbus.twim1.npm1300 WatchdogResetCount", "wdt"))

    def check(self, run):
        c = run.check
        if not link.check_esb(c, before=self.TAPS):
            return
        common(c, "master", boots=2)
        common(c, "slave", boots=1)

        _, reply = link.check_answered(c, "master", proto.double_tap_action(0, self.ACTION), b"\x26", self.SET,
                                       within=1.0)
        if reply is not None:
            c.ref_equal("double_tap_action_reply", proto.normalise(reply.data), lens="master")
        for each in LENSES:
            self.setting(c, each, self.READ_BEFORE, 0)
            self.setting(c, each, self.READ_SET, self.ACTION)

        end = last_release(self.TAPS, 5)
        # Not log_order: refined UART times of neighbouring lines can step back by a few ms.
        lines = [c.log_has(marker, "master", after=end, before=end + DECIDED_WITHIN + 0.5)
                 for marker in ("5 click, reboot now", "reset_pmic_on", "reset_pmic_off",
                                "sys reboot because touch event, 5 click")]
        if all(lines):
            c.true([l.index for l in lines] == sorted(l.index for l in lines),
                   "the PMIC reset lines are out of order", "master", detail="\n".join(repr(l) for l in lines))
        app = run.log.boots("master")
        net = run.log.findall(BOOT_BANNER, "master", core="net")
        if len(app) == 2 and all(lines):
            c.true(lines[-1].t < app[1].t < lines[-1].t + 1.5, "the master booted again at %.2f s" % app[1].t,
                   "master")
        c.equal(len(net), 2, "net core boots of the master (both images reloaded)", "master")
        c.equal(len(run.log.findall(BOOT_BANNER, "slave", core="net")), 1, "net core boots of the slave", "slave")
        c.equal(c.value("wdt", "master"), 1, "nPM1300 WatchdogResetCount", "master")
        c.equal(c.value("wdt", "slave"), 0, "nPM1300 WatchdogResetCount", "slave")

        dropped = c.phone_has("link dropped: the lens was reset", "master", self.TAPS, self.TAPS + 4.0)
        if dropped is not None:
            connect = link.check_reconnected(c, "master", dropped.t, bonded=True)
            if connect is not None:
                link.check_answered(c, "master", proto.mtu_set(), b"\x4D\xC9", max(self.MTU_AGAIN, connect.t),
                                    within=link.PAIR_WITHIN)
                link.check_session(c, "master", connect.t)
        c.phone_lacks("disconnected", "slave")
        c.phone_lacks("link dropped", "slave")

        for each in LENSES:
            self.setting(c, each, self.READ_AFTER, self.ACTION, label="after_reboot")

    @staticmethod
    def setting(c, lens, t, value, label=None):
        _, reply = link.check_answered(c, lens, proto.hardware_get(5), b"\x3F\x05", t, within=1.5)
        if reply is None:
            return
        c.equal(proto.decode(reply.data).get("value"), value, "0x3F sub 5 (double tap action) at %g s" % t, lens)
        c.ref_equal("hardware_get_5_%s_%s" % (label or "%g" % t, lens), proto.normalise(reply.data), lens=lens)


SCENARIOS = [HwTouch(), HwTouchReboot()]
