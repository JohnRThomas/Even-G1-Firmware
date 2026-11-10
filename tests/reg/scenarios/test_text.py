"""Text pages on both lenses: 0x4E styles and the app's 0x54/0x55/0x56 Even AI flow. Every page
closes the dashboard; the master acks 0x4E only after the slave.
"""
from g1reg import Scenario, imu, link, lit_between, matches_ref, phone, ppm, proto, region_matches_ref, touch

DON_AT = 14.0                    # after the pairing
APPEAR_WITHIN = 2.0
HOLD = 1.0
ACK_WITHIN = 2.0
LENSES = link.LENSES
# Above style 3's animated box and the dashboard's fade-out dots.
REGION_STYLE3 = (0, 150, 640, 110)
# Right of the icon column (x 32..51).
REGION_AI = (56, 0, 584, 480)
BACKGROUND_EVENTS = ("battery", "charging", "paired", "worn", "not_worn")


def send(tl, t, lens, packets, gap=0.0):
    if isinstance(packets, (bytes, bytearray)):
        packets = [packets]
    for i, packet in enumerate(packets):
        tl.at(t + gap * i, lens, phone.send(packet))


L_TO_R = 0.25


def send_both(tl, t, packets, gap=0.0):
    """L first, then R: the master redraws both lenses over ESB, so the slave's copy must arrive
    first.
    """
    if isinstance(packets, (bytes, bytearray)):
        packets = [packets]
    send(tl, t, "slave", packets, gap)
    start = t + gap * max(0, len(packets) - 1) + L_TO_R
    send(tl, start, "master", packets, gap)
    return start + gap * max(0, len(packets) - 1)


def screen_events(run, lens, after, before):
    return [name for _, name, _ in proto.events(run.log.packets_of(lens, "rx", after, before))
            if name not in BACKGROUND_EVENTS]


def common(c, lens):
    c.boots(lens, 1)
    c.no_fatal(lens)
    c.phone_lacks("disconnected", lens)
    link.check_paired(c, lens, after=link.ENABLE_AT)


def dashboard_up(c, run, at):
    for lens in LENSES:
        c.frame_holds(lens, lit_between(1000, 640 * 480), at - 1.0, at)


def page(c, run, lens, name, sent_at, before, region=None):
    key = "%s_%s" % (name, lens)
    if region is None:
        frame = c.frame_settles(lens, None, sent_at, sent_at + APPEAR_WITHIN + HOLD, hold=HOLD)
        if frame is None:
            return None
        c.true(frame.t <= sent_at + APPEAR_WITHIN, "%s drawn only at %.2f s" % (name, frame.t), lens)
        c.ref_frame(key, frame, lens=lens)
        c.frame_holds(lens, matches_ref(key), frame.t, before)
        return frame
    frame = run.frames[lens].last_before(sent_at + APPEAR_WITHIN)
    if frame is None:
        return c.fail("%s: nothing on the panel" % name, lens)
    c.ref_frame(key, frame, lens=lens, region=region)
    c.frame_holds(lens, region_matches_ref(key, region), sent_at + APPEAR_WITHIN, before)
    return frame


# The slave's Even AI entry picture.
LISTENING_TEXT = (100, 255, 440, 90)
ANSWER_LINE = (100, 200, 440, 40)


def style3_page(c, run, lens, name, sent_at, before):
    """The slave may keep the entry picture if the master's sync arrives mid-entry; either passes.
    Record refs under a seed where it shows the answer.
    """
    if lens == "master":
        return page(c, run, lens, name, sent_at, before, region=REGION_STYLE3)
    frame = run.frames[lens].last_before(sent_at + APPEAR_WITHIN)
    if frame is None:
        return c.fail("%s: nothing on the panel" % name, lens)
    key = "%s_%s" % (name, lens)
    entry = (ppm.lit(frame.region(*LISTENING_TEXT)) > 0 and ppm.lit(frame.region(*ANSWER_LINE)) == 0)
    if entry:
        c.note("%s: the slave shows the Even AI entry picture instead of the answer (%s)" % (name, frame.describe()))
        c.frame_holds(lens, lit_between(500, 640 * 480), sent_at + APPEAR_WITHIN, before)
        return frame
    return page(c, run, lens, name, sent_at, before, region=REGION_STYLE3)


def dashboard_back(c, lens, after, within, name, back_within=4.0):
    dark = c.frame_appears(lens, lit_between(0, 0), after, after + within)
    if dark is None:
        return None
    dash = c.frame_settles(lens, lit_between(1000, 640 * 480), dark.t, dark.t + back_within, hold=HOLD)
    if dash is not None:
        c.ref_frame("%s_%s" % (name, lens), dash, lens=lens)
    return dash


def acked(c, lens, request, prefix, after, key):
    _, reply = link.check_answered(c, lens, request, prefix, after, within=ACK_WITHIN)
    if reply is not None:
        c.ref_equal(key, proto.normalise(reply.data), lens=lens)
    return reply


class Text(Scenario):
    name = "text"
    seconds = 40
    description = "0x4E style 7 to both lenses: C9, the page on both panels until 0x18, then the dashboard"
    TEXT_AT = 22.0
    EXIT_AT = 32.0
    TEXT = proto.vector("0x4e_text_style7")

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        send_both(tl, self.TEXT_AT, self.TEXT)
        send_both(tl, self.EXIT_AT, proto.bitmap_hide())

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        dashboard_up(c, run, self.TEXT_AT)
        for lens in LENSES:
            common(c, lens)
            acked(c, lens, self.TEXT, b"\x4E\xC9", self.TEXT_AT, "text_ack_" + lens)
            c.log_has("ENTER evenai INIT process", lens, after=self.TEXT_AT, before=self.TEXT_AT + 1.5)
            page(c, run, lens, "text", self.TEXT_AT, self.EXIT_AT - 0.05)
            acked(c, lens, proto.bitmap_hide(), b"\x18\xC9", self.EXIT_AT, "exit_ack_" + lens)
            c.log_has("evenai:self exit", lens, after=self.EXIT_AT, before=self.EXIT_AT + 1.5)
            dashboard_back(c, lens, self.EXIT_AT, 1.5, "dashboard_after_exit")
            c.ref_equal("events_" + lens, screen_events(run, lens, self.TEXT_AT, self.seconds), lens=lens,
                        message="events from the text on")
        master = run.log.packets_of("master", "rx", self.TEXT_AT)
        slave = run.log.packets_of("slave", "rx", self.TEXT_AT)
        m = next((p for p in master if p.data[:2] == b"\x4E\xC9"), None)
        s = next((p for p in slave if p.data[:2] == b"\x4E\xC9"), None)
        if m is not None and s is not None:
            c.true(m.t >= s.t, "the master acked the text at %.2f s, before the slave at %.2f s" % (m.t, s.t))
        status = c.packet("master", "rx", b"\x22\x0A", self.EXIT_AT, self.EXIT_AT + 5.0)
        if status is not None:
            c.ref_equal("status_after_exit", proto.normalise(status.data), lens="master")


class TextEvenAI(Scenario):
    name = "text_evenai"
    seconds = 60
    description = "0x4E Even AI: styles 3 + 4 (two pages, auto close); 3, 5 + tap -> F5 01 -> 5 page 2; 6 (network error)"
    AUTO1_AT = 22.0
    AUTO2_AT = 30.0
    CLOSE_AFTER = (6.0, 10.0)   # style 4 page -> dark
    AUTO3_AT = 41.0             # style 5 needs a running answer
    MANUAL1_AT = 45.0
    TAP_AT = 47.5
    MANUAL2_AT = 49.0
    ERROR_AT = 53.0

    AUTO1 = proto.text_set(2, "Even AI answer, page one of two.", style=3, page=1, page_count=2)
    AUTO2 = proto.text_set(3, "Even AI answer, page two of two.", style=4, page=2, page_count=2)
    AUTO3 = proto.text_set(4, "Second answer, page one of two.", style=3, page=1, page_count=2)
    MANUAL1 = proto.text_set(5, "Manual scroll, page one of two.", style=5, page=1, page_count=2)
    MANUAL2 = proto.text_set(6, "Manual scroll, page two of two.", style=5, page=2, page_count=2)
    ERROR = proto.text_set(7, "No network.", style=6)

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        for at, packets in ((self.AUTO1_AT, self.AUTO1), (self.AUTO2_AT, self.AUTO2), (self.AUTO3_AT, self.AUTO3),
                            (self.MANUAL1_AT, self.MANUAL1), (self.MANUAL2_AT, self.MANUAL2),
                            (self.ERROR_AT, self.ERROR)):
            send_both(tl, at, packets)
        tl.at(self.TAP_AT, "master", touch.tap())

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        dashboard_up(c, run, self.AUTO1_AT)
        for lens in LENSES:
            common(c, lens)
            for name, packets, at in (("auto1", self.AUTO1, self.AUTO1_AT), ("auto2", self.AUTO2, self.AUTO2_AT),
                                      ("auto3", self.AUTO3, self.AUTO3_AT), ("manual1", self.MANUAL1, self.MANUAL1_AT),
                                      ("manual2", self.MANUAL2, self.MANUAL2_AT), ("error", self.ERROR, self.ERROR_AT)):
                acked(c, lens, packets[0], b"\x4E\xC9", at, "ack_%s_%s" % (name, lens))
            style3_page(c, run, lens, "auto1", self.AUTO1_AT, self.AUTO2_AT - 0.05)
            last = page(c, run, lens, "auto2", self.AUTO2_AT, self.AUTO2_AT + self.CLOSE_AFTER[0], region=REGION_AI)
            if last is not None:
                dark = c.frame_appears(lens, lit_between(0, 0), self.AUTO2_AT + self.CLOSE_AFTER[0],
                                       self.AUTO2_AT + self.CLOSE_AFTER[1])
                if dark is not None:
                    c.ref_close("auto2_closed_after_" + lens, round(dark.t - self.AUTO2_AT, 2), abs_tol=1.5,
                                lens=lens, message="seconds from the style 4 page to its end")
                    c.log_has("evenai:self exit", lens, after=dark.t - 1.0, before=dark.t + 0.5)
            dashboard_back(c, lens, self.AUTO2_AT + self.CLOSE_AFTER[0], self.CLOSE_AFTER[1] - self.CLOSE_AFTER[0],
                           "dashboard_after_auto")
            style3_page(c, run, lens, "auto3", self.AUTO3_AT, self.MANUAL1_AT - 0.05)
            page(c, run, lens, "manual1", self.MANUAL1_AT, self.MANUAL2_AT - 0.05, region=REGION_AI)
            page(c, run, lens, "manual2", self.MANUAL2_AT, self.ERROR_AT - 0.05, region=REGION_AI)
            page(c, run, lens, "error", self.ERROR_AT, self.seconds - 0.1, region=REGION_AI)
            c.ref_equal("events_" + lens, screen_events(run, lens, self.AUTO1_AT, self.seconds), lens=lens,
                        message="events from the first page on")
        c.packet("master", "rx", b"\xF5\x01", self.TAP_AT, self.TAP_AT + 1.5)
        c.equal([p.hex for p in run.log.packets_of("master", "rx", self.TAP_AT, self.MANUAL2_AT)
                 if p.data[:2] == b"\x22\x08"], [], "22 08 after the tap (no dashboard)", "master")


class TextEvenAIApp(Scenario):
    name = "text_evenai_app"
    seconds = 48
    description = "the app's Even AI: 0x54 sub 1 on (listening), sub 3 answer, 0x55 beats, 0x56 (screen stays), sub 1 off -> dashboard"
    START_AT = 22.0
    ANSWER_AT = 25.0
    BEATS_AT = (28.0, 31.0)
    EXIT_AT = 34.0              # answered, but the answer stays
    OFF_AT = 38.0
    REGION = (56, 0, 584, 480)
    START = proto.evenai_status(1, 1)
    ANSWER = proto.vector("0x54_evenai_text")
    BEAT = proto.vector("0x55_evenai_heartbeat")
    EXIT = proto.vector("0x56_evenai_exit")
    OFF = proto.evenai_status(3, 0)

    def beat(self, i):
        return self.BEAT[:3] + bytes((self.BEAT[3] + i,)) + self.BEAT[4:]

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        send_both(tl, self.START_AT, self.START)
        send_both(tl, self.ANSWER_AT, self.ANSWER)
        for i, t in enumerate(self.BEATS_AT):
            send_both(tl, t, self.beat(i))
        send_both(tl, self.EXIT_AT, self.EXIT)
        send_both(tl, self.OFF_AT, self.OFF)

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        dashboard_up(c, run, self.START_AT)
        for lens in LENSES:
            common(c, lens)
            acked(c, lens, self.START, b"\x54\x07\x00", self.START_AT, "start_ack_" + lens)
            page(c, run, lens, "listening", self.START_AT, self.ANSWER_AT - 0.05, region=self.REGION)
            acked(c, lens, self.ANSWER, b"\x54\x0A\x00", self.ANSWER_AT, "answer_ack_" + lens)
            page(c, run, lens, "answer", self.ANSWER_AT, self.OFF_AT - 0.05, region=self.REGION)
            for i, t in enumerate(self.BEATS_AT):
                acked(c, lens, self.beat(i), b"\x55\x07\x00", t, "heartbeat_ack%d_%s" % (i + 1, lens))
            acked(c, lens, self.EXIT, b"\x56\x07\x00", self.EXIT_AT, "exit_ack_" + lens)
            acked(c, lens, self.OFF, b"\x54\x07\x00", self.OFF_AT, "off_ack_" + lens)
            dashboard_back(c, lens, self.OFF_AT, 2.5, "dashboard_after_off", back_within=8.0)
            c.ref_equal("events_" + lens, screen_events(run, lens, self.START_AT, self.seconds), lens=lens,
                        message="events from Even AI on")
        c.log_has("evenai_v2:self exit", "master", after=self.OFF_AT, before=self.OFF_AT + 2.5)


SCENARIOS = [Text(), TextEvenAI(), TextEvenAIApp()]
