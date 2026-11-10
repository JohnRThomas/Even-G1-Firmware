"""Master's light sensor, powered only with the panel: lux gates F5 12 and the #i base; a 0x01
brightness reaches the panel only at its next power-up.
"""
import re

from g1reg import Scenario, display, imu, light, link, monitor, phone, proto, query

LENS = "master"
DON_AT = 8.0
LEVEL = (0.342, 0.0, 0.940)          # pitch about -20 degrees
LOOK_UP = (0.988, 0.0, 0.156)        # pitch about -81 degrees
LIGHT = light.PERIPHERAL
JOURNAL_LINE = re.compile(r"^#(\d+) t=(\d+):(\d+):([\d.]+) op=0x([0-9A-F]{2}) (known|UNKNOWN) (.*)$")
# the resume's brightness writes (LUM 36, CUR 46)
BRIGHTNESS_SEQUENCE = [r"06", r"A9", r"36 [0-9A-F]{4}", r"46 [0-9A-F]{2}", r"31 04", r"A3", r"97"]


def parse_journal(text):
    entries = []
    for line in (text or "").split("\n"):
        m = JOURNAL_LINE.match(line.strip())
        if not m:
            continue
        _, hours, minutes, seconds, op, _, detail = m.groups()
        t = int(hours) * 3600 + int(minutes) * 60 + float(seconds)
        window = re.match(r"pixel-window (x=\d+ y=\d+ bytes=\d+)", detail)
        payload = re.match(r"payload\[\d+\]=([0-9A-F]+)", detail)
        if window:
            entry = op + " " + window.group(1)
        elif payload:
            entry = op + " " + payload.group(1)
        else:
            entry = op if detail == "no payload" else op + " " + detail
        entries.append((t, entry))
    return entries


def find_sequence(entries, patterns):
    for i in range(len(entries) - len(patterns) + 1):
        if all(re.fullmatch(p, entries[i + k][1]) for k, p in enumerate(patterns)):
            return i
    return None


def text_reply(c, lens, request, prefix, after, within=2.0):
    _, rx = link.check_answered(c, lens, request, prefix, after, within)
    return proto.decode(rx.data).text if rx else None


def brightness_events(run, lens, after=None, before=None):
    return [p for p in run.log.packets_of(lens, "rx", after, before) if p.data[:2] == b"\xF5\x12"]


def no_brightness_event(c, run, lens, after, before, why):
    found = brightness_events(run, lens, after, before)
    return c.true(not found, "F5 12 between %.2f and %.2f s although %s" % (after, before, why), lens,
                  (after, before), "\n".join(repr(p) for p in found))


def brightness_event(c, run, lens, level, after, before):
    p = c.packet(lens, "rx", b"\xF5\x12", after, before)
    if p is not None:
        c.equal(p.data[2], level, "brightness level in F5 12 at %.2f s" % p.t, lens)
    return p


def common(c, run):
    for lens in link.LENSES:
        c.boots(lens, 1)
        c.no_fatal(lens)
    session = link.check_session(c, LENS, link.ENABLE_AT)
    c.equal(len(brightness_events(run, "slave")), 0, "F5 12 events from the slave", "slave")
    return session


class Light(Scenario):
    name = "hw_light_lux"
    seconds = 47
    description = "lux gates F5 12 and the #i base; 0x01 sets the level, LUM/CUR follow at the next panel power-up"
    frames = False

    DARK_IB_AT = 18.0
    SET_DARK_AT = 19.0
    GET_DARK_AT = 20.0
    LUX_ON_AT = 23.0
    BRIGHT_IB_AT = 27.0
    CLEAR_SET_AT = 27.9
    SET_BRIGHT_AT = 28.0
    JOURNAL_SET_AT = 29.5
    GET_BRIGHT_AT = 29.0
    HEAD_DOWN_AT = 31.0
    OFF_IB_AT = 33.5
    CLEAR_UP_AT = 34.9
    LOOK_UP_AT = 35.0
    # The resume lands 1.0-1.2 s after the pose and leaves the 1024-entry journal within ~50 ms, so
    # poll it every 25 ms.
    JOURNAL_UP_AT = tuple(round(35.85 + 0.025 * i, 3) for i in range(22))
    LUX_OFF_AT = 40.0
    SET_DARK2_AT = 41.5
    DARK2_IB_AT = 43.0
    LEVEL_DARK, LEVEL_BRIGHT, LEVEL_DARK2 = 30, 4, 20

    def build(self, tl):
        tl.execute(LENS, light.lux(0))
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.DARK_IB_AT, LENS, phone.send(proto.lux_base()))
        tl.at(self.SET_DARK_AT, LENS, phone.send(proto.brightness_set(self.LEVEL_DARK)))
        tl.at(self.GET_DARK_AT, LENS, phone.send(proto.brightness_get()))
        tl.at(self.LUX_ON_AT, LENS, light.lux(300))
        tl.at(self.BRIGHT_IB_AT, LENS, phone.send(proto.lux_base()))
        tl.at(self.CLEAR_SET_AT, LENS, monitor(display.PERIPHERAL + " ClearJournal"))
        tl.at(self.SET_BRIGHT_AT, LENS, phone.send(proto.brightness_set(self.LEVEL_BRIGHT)))
        tl.at(self.GET_BRIGHT_AT, LENS, phone.send(proto.brightness_get()))
        tl.at(self.JOURNAL_SET_AT, LENS, display.journal("journal_set"))
        tl.at(self.HEAD_DOWN_AT, "both", imu.set(*LEVEL))
        tl.at(self.OFF_IB_AT, LENS, phone.send(proto.lux_base()))
        tl.at(self.CLEAR_UP_AT, LENS, monitor(display.PERIPHERAL + " ClearJournal"))
        tl.at(self.LOOK_UP_AT, "both", imu.set(*LOOK_UP))
        for i, t in enumerate(self.JOURNAL_UP_AT):
            tl.at(t, LENS, display.journal("journal_up%d" % i))
        tl.at(self.LUX_OFF_AT, LENS, light.lux(0))
        tl.at(self.SET_DARK2_AT, LENS, phone.send(proto.brightness_set(self.LEVEL_DARK2)))
        tl.at(self.DARK2_IB_AT, LENS, phone.send(proto.lux_base()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        session = common(c, run)
        start = session.t if session else link.ENABLE_AT

        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.DARK_IB_AT), "base: 0",
                "#i reply with Lux 0 and the panel on", LENS)
        _, ack = link.check_answered(c, LENS, proto.brightness_set(self.LEVEL_DARK), b"\x01", self.SET_DARK_AT, 1.0)
        if ack:
            c.ref_equal("brightness_set_reply", proto.normalise(ack.data), LENS)
        _, got = link.check_answered(c, LENS, proto.brightness_get(), b"\x29", self.GET_DARK_AT, 1.0)
        if got:
            c.equal((proto.decode(got.data)["level"], proto.decode(got.data)["auto"]), (self.LEVEL_DARK, 0),
                    "0x29 after 0x01 %d" % self.LEVEL_DARK, LENS)
            c.ref_equal("brightness_get_reply", proto.normalise(got.data), LENS)
        no_brightness_event(c, run, LENS, start, self.LUX_ON_AT, "the sensor reads 0 (Lux 0)")

        first = brightness_event(c, run, LENS, self.LEVEL_DARK, self.LUX_ON_AT, self.LUX_ON_AT + 4.0)
        if first:
            c.ref_close("first_report_after_lux_on", round(first.t - self.LUX_ON_AT, 2), abs_tol=1.5, lens=LENS,
                        message="seconds from Lux 300 to F5 12")
            c.ref_equal("brightness_event", proto.normalise(first.data), LENS)
        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.BRIGHT_IB_AT), "base: 3840",
                "#i reply with Lux 300 (30000 x 128000 / 1e6)", LENS)
        brightness_event(c, run, LENS, self.LEVEL_BRIGHT, self.SET_BRIGHT_AT, self.SET_BRIGHT_AT + 3.0)
        _, got = link.check_answered(c, LENS, proto.brightness_get(), b"\x29", self.GET_BRIGHT_AT, 1.0)
        if got:
            c.equal(proto.decode(got.data)["level"], self.LEVEL_BRIGHT, "0x29 after 0x01 %d" % self.LEVEL_BRIGHT, LENS)
        self.check_journal_after_set(c, run)

        c.log_has("bow head####", LENS, after=self.HEAD_DOWN_AT, before=self.HEAD_DOWN_AT + 2.0)
        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.OFF_IB_AT), "base: 80000",
                "#i reply with the panel off (sensor not ready)", LENS)
        c.log_has("look up####", LENS, after=self.LOOK_UP_AT, before=self.LOOK_UP_AT + 2.0)
        self.check_journal_after_look_up(c, run)

        _, ack = link.check_answered(c, LENS, proto.brightness_set(self.LEVEL_DARK2), b"\x01", self.SET_DARK2_AT, 1.0)
        no_brightness_event(c, run, LENS, self.LUX_OFF_AT + 1.0, self.seconds, "the sensor reads 0 again")
        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.DARK2_IB_AT), "base: 0",
                "#i reply with Lux 0 again", LENS)
        c.ref_equal("brightness_events", [(e[1], e[2]) for e in proto.events(brightness_events(run, LENS))], LENS)

    def check_journal_after_set(self, c, run):
        entries = parse_journal(run.query("journal_set", LENS))
        written = [e for t, e in entries if t >= self.SET_BRIGHT_AT and re.match(r"(36|46) ", e)]
        c.true(not written, "0x01 at %.1f s wrote panel brightness registers at once" % self.SET_BRIGHT_AT, LENS,
               (self.SET_BRIGHT_AT, self.JOURNAL_SET_AT), " | ".join(written))

    def check_journal_after_look_up(self, c, run):
        for i in range(len(self.JOURNAL_UP_AT)):
            entries = [e for e in parse_journal(run.query("journal_up%d" % i, LENS)) if e[0] >= self.LOOK_UP_AT]
            at = find_sequence(entries, BRIGHTNESS_SEQUENCE)
            if at is not None:
                sequence = [e for _, e in entries[at:at + len(BRIGHTNESS_SEQUENCE)]]
                # level <= 5: LUM = (14 + 4 x (63 - 14) / 6) x 111, CUR 0
                c.equal(sequence[2:4], ["36 13F2", "46 00"], "LUM/CUR written at the resume for level %d"
                        % self.LEVEL_BRIGHT, LENS)
                c.ref_equal("resume_brightness_sequence", sequence, LENS)
                return
        c.fail("no brightness register sequence (%s) in the panel journals after the head-up at %.1f s"
               % (" ".join(BRIGHTNESS_SEQUENCE), self.LOOK_UP_AT), LENS, (self.LOOK_UP_AT, self.JOURNAL_UP_AT[-1]),
               "first entries of each journal:\n" + "\n".join(
                   " | ".join(e for _, e in parse_journal(run.query("journal_up%d" % i, LENS))[:12])
                   for i in range(len(self.JOURNAL_UP_AT))))


class LightDelay(Scenario):
    name = "hw_light_delay"
    seconds = 35
    description = "FaultConversionDelay 15 s: no F5 12 and #i base 0 until the first conversion, then F5 12"
    frames = False

    DELAY_MS = 15000
    RESULT_AT = (16.0, 22.0, 26.0, 33.0)
    EARLY_IB_AT = 20.0
    SET_AT = 21.0
    LATE_IB_AT = 33.5
    LEVEL = 12

    def build(self, tl):
        tl.execute(LENS, light.lux(300))
        tl.execute(LENS, monitor("%s FaultConversionDelay %d" % (LIGHT, self.DELAY_MS)))
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        for i, t in enumerate(self.RESULT_AT):
            tl.at(t, LENS, query(LIGHT + " ResultRegister", "result%d" % i))
        tl.at(self.EARLY_IB_AT, LENS, phone.send(proto.lux_base()))
        tl.at(self.SET_AT, LENS, phone.send(proto.brightness_set(self.LEVEL)))
        tl.at(self.LATE_IB_AT, LENS, phone.send(proto.lux_base()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        session = common(c, run)
        start = session.t if session else link.ENABLE_AT
        results = [c.value("result%d" % i, LENS) for i in range(len(self.RESULT_AT))]
        c.ref_equal("result_register", results, LENS, message="opt3001 result register at %s s" % (self.RESULT_AT,))
        done = next((t for t, r in zip(self.RESULT_AT, results) if r), None)
        if not c.true(done is not None, "no conversion completed by %.0f s: %s" % (self.RESULT_AT[-1], results), LENS):
            return
        last_empty = max([t for t, r in zip(self.RESULT_AT, results) if t < done] or [start])
        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.EARLY_IB_AT), "base: 0",
                "#i reply before the first conversion", LENS)
        link.check_answered(c, LENS, proto.brightness_set(self.LEVEL), b"\x01", self.SET_AT, 1.0)
        no_brightness_event(c, run, LENS, start, last_empty, "no conversion had completed")
        event = brightness_event(c, run, LENS, self.LEVEL, last_empty, done + 1.5)
        if event:
            c.ref_close("first_report_at", round(event.t, 1), abs_tol=2.0, lens=LENS,
                        message="time of the first F5 12")
        c.equal(text_reply(c, LENS, proto.lux_base(), b"base: ", self.LATE_IB_AT), "base: 3840",
                "#i reply after the first conversion", LENS)


SCENARIOS = [Light(), LightDelay()]
