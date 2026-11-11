"""Master's IMU fusion: head-up / bow head against the 0x0B window, and wear detection (worn comes
from ESB, not the IMU). A head-up needs two in-window samples still moving >= 0.5 degree, so the
poses sit well inside the window.
"""
import re

from g1reg import Scenario, imu, lit_between, link, monitor, phone, proto

LENSES = link.LENSES
MASTER = "master"
DON_AT = 8.0
DASHBOARD_LIT = lit_between(1000, 640 * 480)
DARK = lit_between(0, 0)
OPEN_WITHIN = 6.0
CLOSE_WITHIN = 3.0

LEVEL = (0.342, 0.0, 0.940)     # pitch -20 degrees: head level
UP45 = (0.707, 0.0, 0.707)      # -45
UP70 = (0.940, 0.0, 0.342)      # -70
UP81 = (0.988, 0.0, 0.156)      # -81: where don ends
FLAT = (0.0, 0.0, 1.0)          # pitch 0

LOOK_UP = re.compile(r"look up#+,screen_id is (\d+), pitch_y is (-?\d+), "
                     r"pitch_threshold_bow_head is (-?\d+), pitch_threshold_level is (\d+)")
BOW_HEAD = "bow head####"
GESTURE_PACKETS = (b"\xF5\x02", b"\xF5\x03", b"\xF5\x1E", b"\xF5\x1F", b"\x22\x0A")


def gesture_packets(run, lens, after, before=None):
    return [proto.decode(p.data).name + ("" if p.data[0] != 0xF5 else ":" + proto.decode(p.data)["event_name"])
            for p in run.log.packets_of(lens, "rx", after, before) if p.data[:2] in GESTURE_PACKETS]


def look_up(c, after, before, threshold=None, angle=None):
    line = c.log_has(LOOK_UP, MASTER, after=after, before=before)
    if line is None:
        return None
    _, pitch, low, level = (int(v) for v in LOOK_UP.search(line.text).groups())
    if threshold is not None:
        c.equal((low, level), (threshold, angle), "look-up line at %.2f s: (pitch_threshold_bow_head, "
                "pitch_threshold_level)" % line.t, MASTER)
    return line


def no_look_up(c, after, before, why):
    found = c.run.log.findall(re.compile("look up#+"), MASTER, "app", after, before)
    c.true(not found, "look-up between %.1f and %.1f s although %s" % (after, before, why), MASTER, (after, before),
           "\n".join(repr(l) for l in found))
    events = [p for p in c.run.log.packets_of(MASTER, "rx", after, before) if p.data[:2] == b"\xF5\x02"]
    c.true(not events, "F5 02 between %.1f and %.1f s although %s" % (after, before, why), MASTER, (after, before),
           "\n".join(repr(p) for p in events))


def dashboard_opens(c, run, at, lenses=LENSES):
    for lens in lenses:
        c.frame_appears(lens, DASHBOARD_LIT, after=at, before=at + OPEN_WITHIN)


def dashboard_closes(c, run, at, until, lenses=LENSES):
    for lens in lenses:
        dark = c.frame_appears(lens, DARK, after=at, before=at + CLOSE_WITHIN)
        if dark is not None:
            c.frame_holds(lens, DARK, dark.t, until)


def common(c, run):
    for lens in LENSES:
        c.boots(lens, 1)
        c.no_fatal(lens)
        link.check_paired(c, lens, after=link.ENABLE_AT)
    session = link.check_session(c, MASTER, link.ENABLE_AT)
    look_up(c, DON_AT, DON_AT + 7.0, -6650, 0)
    dashboard_opens(c, run, DON_AT, LENSES)
    return session


class ImuHead(Scenario):
    name = "hw_imu_head"
    seconds = 51
    description = "head down/up (F5 03/02, look-up line, dashboard frames); 0x0B 30 vs 60 degrees moves the window"

    DOWN1_AT = 18.0
    UP1_AT = 22.0
    ANGLE30_AT, GET30_AT = 26.0, 27.0
    DOWN2_AT = 28.0
    UP45_30_AT = 32.0
    UP70_30_AT = 36.0
    DOWN3_AT = 40.0
    ANGLE60_AT, GET60_AT = 43.0, 44.0
    UP45_60_AT = 45.0

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.DOWN1_AT, "both", imu.set(*LEVEL))
        tl.at(self.UP1_AT, "both", imu.set(*UP81))
        tl.at(self.ANGLE30_AT, MASTER, phone.send(proto.head_up_angle_set(30, 1)))
        tl.at(self.GET30_AT, MASTER, phone.send(proto.head_up_angle_get()))
        tl.at(self.DOWN2_AT, "both", imu.set(*LEVEL))
        tl.at(self.UP45_30_AT, "both", imu.set(*UP45))
        tl.at(self.UP70_30_AT, "both", imu.set(*UP70))
        tl.at(self.DOWN3_AT, "both", imu.set(*LEVEL))
        tl.at(self.ANGLE60_AT, MASTER, phone.send(proto.head_up_angle_set(60, 1)))
        tl.at(self.GET60_AT, MASTER, phone.send(proto.head_up_angle_get()))
        tl.at(self.UP45_60_AT, "both", imu.set(*UP45))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        common(c, run)
        end = self.seconds - 0.5

        # seeded window -96.5..-66.5
        c.log_has(BOW_HEAD, MASTER, after=self.DOWN1_AT, before=self.DOWN1_AT + 2.0)
        c.packet(MASTER, "rx", b"\xF5\x03", self.DOWN1_AT, self.DOWN1_AT + 2.5)
        dashboard_closes(c, run, self.DOWN1_AT, self.UP1_AT)
        look_up(c, self.UP1_AT, self.UP1_AT + 2.0, -6650, 0)
        c.packet(MASTER, "rx", b"\xF5\x02", self.UP1_AT, self.UP1_AT + 2.5)
        dashboard_opens(c, run, self.UP1_AT)

        # 30 degrees, level 1: -78..-48
        _, ack = link.check_answered(c, MASTER, proto.head_up_angle_set(30, 1), b"\x0B", self.ANGLE30_AT, 1.0)
        if ack:
            c.equal(proto.decode(ack.data)["status"], "ok", "0x0B reply", MASTER)
        _, angle = link.check_answered(c, MASTER, proto.head_up_angle_get(), b"\x32", self.GET30_AT, 1.0)
        if angle:
            c.equal((proto.decode(angle.data)["magic"], proto.decode(angle.data)["angle"],
                     proto.decode(angle.data)["level"]), (0x6D, 30, 1), "0x32 after 0B 1E 01", MASTER)
            c.ref_equal("head_up_angle_30", proto.normalise(angle.data), MASTER)
        # -81 is now below the window: a bow head.
        c.log_has(BOW_HEAD, MASTER, after=self.ANGLE30_AT, before=self.ANGLE30_AT + 2.0)
        c.packet(MASTER, "rx", b"\xF5\x03", self.ANGLE30_AT, self.ANGLE30_AT + 2.5)
        dashboard_closes(c, run, self.ANGLE30_AT, self.UP70_30_AT)
        # Moving down through the window is no head-up.
        no_look_up(c, self.ANGLE30_AT, self.UP70_30_AT, "the head moved down / to -45 degrees, outside the window")
        look_up(c, self.UP70_30_AT, self.UP70_30_AT + 2.0, -4800, 30)
        c.packet(MASTER, "rx", b"\xF5\x02", self.UP70_30_AT, self.UP70_30_AT + 2.5)
        dashboard_opens(c, run, self.UP70_30_AT)

        # 60 degrees: -63..-33
        c.log_has(BOW_HEAD, MASTER, after=self.DOWN3_AT, before=self.DOWN3_AT + 2.0)
        dashboard_closes(c, run, self.DOWN3_AT, self.UP45_60_AT)
        _, angle = link.check_answered(c, MASTER, proto.head_up_angle_get(), b"\x32", self.GET60_AT, 1.0)
        if angle:
            c.equal(proto.decode(angle.data)["angle"], 60, "0x32 after 0B 3C 01", MASTER)
        look_up(c, self.UP45_60_AT, self.UP45_60_AT + 2.0, -3300, 60)
        c.packet(MASTER, "rx", b"\xF5\x02", self.UP45_60_AT, self.UP45_60_AT + 2.5)
        dashboard_opens(c, run, self.UP45_60_AT)

        for lens in LENSES:
            c.ref_equal("gesture_packets_" + lens, gesture_packets(run, lens, self.DOWN1_AT - 0.5), lens)
        shown = run.frames[MASTER].last_before(end)
        if shown is not None:
            c.ref_close("lit_master_end", shown.lit, rel=0.05, lens=MASTER, message="lit pixels at the end")


class ImuWear(Scenario):
    name = "hw_imu_wear"
    seconds = 45
    description = "wear detection 0x27/0x3A (worn comes from ESB, not the IMU); FaultNak on the master's IMU mid-run"

    GET_SEEDED_AT = 16.0
    FLAT_AT = 17.0
    WEAR_ON_AT, GET_ON_AT = 21.0, 22.0
    UP_WEAR_ON_AT = 26.0
    WEAR_OFF_AT, GET_OFF_AT = 30.0, 31.0
    LEVEL_AT = 32.0
    UP_AT = 35.0
    FAULT_AT = 40.0

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.GET_SEEDED_AT, "both", phone.send(proto.wear_detection_get()))
        tl.at(self.FLAT_AT, "both", imu.set(*FLAT))
        tl.at(self.WEAR_ON_AT, "both", phone.send(proto.wear_detection_set(True)))
        tl.at(self.GET_ON_AT, "both", phone.send(proto.wear_detection_get()))
        tl.at(self.UP_WEAR_ON_AT, "both", imu.set(*UP81))
        tl.at(self.WEAR_OFF_AT, "both", phone.send(proto.wear_detection_set(False)))
        tl.at(self.GET_OFF_AT, "both", phone.send(proto.wear_detection_get()))
        tl.at(self.LEVEL_AT, "both", imu.set(*LEVEL))
        tl.at(self.UP_AT, "both", imu.set(*UP81))
        tl.at(self.FAULT_AT, MASTER, monitor(imu.PERIPHERAL + " FaultNak true"))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        common(c, run)
        end = self.seconds - 0.5
        for lens in LENSES:
            _, rx = link.check_answered(c, lens, proto.wear_detection_get(), b"\x3A", self.GET_SEEDED_AT, 1.0)
            if rx:
                c.equal(proto.decode(rx.data)["enabled"], 0, "0x3A with the seeded settings", lens)
        c.log_has(BOW_HEAD, MASTER, after=self.FLAT_AT, before=self.FLAT_AT + 2.0)
        c.packet(MASTER, "rx", b"\xF5\x03", self.FLAT_AT, self.FLAT_AT + 2.5)
        dashboard_closes(c, run, self.FLAT_AT, self.WEAR_ON_AT)
        for lens in LENSES:
            off = [p for p in run.log.packets_of(lens, "rx", self.FLAT_AT, self.WEAR_ON_AT) if p.data[:2] == b"\xF5\x07"]
            c.true(not off, "F5 07 (not worn) after lying flat with wear detection off", lens,
                   (self.FLAT_AT, self.WEAR_ON_AT), "\n".join(repr(p) for p in off))
            _, ack = link.check_answered(c, lens, proto.wear_detection_set(True), b"\x27", self.WEAR_ON_AT, 1.0)
            if ack:
                c.equal(proto.decode(ack.data)["status"], "ok", "0x27 01 reply", lens)
            _, rx = link.check_answered(c, lens, proto.wear_detection_get(), b"\x3A", self.GET_ON_AT, 1.0)
            if rx:
                c.equal(proto.decode(rx.data)["enabled"], 1, "0x3A after 0x27 01", lens)
            _, rx = link.check_answered(c, lens, proto.wear_detection_get(), b"\x3A", self.GET_OFF_AT, 1.0)
            if rx:
                c.equal(proto.decode(rx.data)["enabled"], 0, "0x3A after 0x27 00", lens)
            off = [p for p in run.log.packets_of(lens, "rx", self.WEAR_ON_AT, self.FAULT_AT) if p.data[:2] == b"\xF5\x07"]
            c.ref_equal("not_worn_with_wear_detection_" + lens, bool(off), lens)
        on = run.log.findall(LOOK_UP, MASTER, "app", self.UP_WEAR_ON_AT, self.WEAR_OFF_AT)
        c.ref_equal("look_up_with_wear_detection_on", bool(on), MASTER)

        look_up(c, self.UP_AT, self.UP_AT + 2.0, -6650, 0)
        c.packet(MASTER, "rx", b"\xF5\x02", self.UP_AT, self.UP_AT + 2.5)
        dashboard_opens(c, run, self.UP_AT)

        # The failed sample reads are not logged (Zephyr's driver line is debug level): the TWIM
        # model NACKs them, and the fusion takes what they leave as a head-down.
        c.true(run.log.model_lines("Device at address 0x6B has FaultNak set", MASTER, "twim2"),
               "the twim2 model NACKed no IMU transfer", MASTER)
        c.log_lacks(BOW_HEAD, lens=MASTER, after=self.UP_AT, before=self.FAULT_AT)
        c.log_has(BOW_HEAD, MASTER, after=self.FAULT_AT, before=self.FAULT_AT + 2.0)
        c.packet(MASTER, "rx", b"\xF5\x03", self.FAULT_AT, self.FAULT_AT + 2.5)
        dashboard_closes(c, run, self.FAULT_AT, end)
        c.log_has("Cannot set sampling frequency for accelerometer ret -5 retry_time", MASTER,
                  after=self.FAULT_AT, before=self.seconds)


SCENARIOS = [ImuHead(), ImuWear()]
