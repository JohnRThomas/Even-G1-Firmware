"""Even AI from a slave long press to the answer on both panels, or a timeout. The master streams
the
mic while the dashboard or Even AI is up; 0x56 sub 8 does not leave Even AI.
"""
from collections import Counter

from g1reg import Scenario, imu, lit_between, link, pdm, phone, proto, region_blank, region_nonblank, touch

LENSES = link.LENSES
DON_AT = 8.0
EVENT_WITHIN = 2.0

DASHBOARD = lit_between(1000, 640 * 480)
# text rows in the middle, no clock digits
LISTENING = region_blank(60, 235, 100, 35) & region_nonblank(200, 318, 240, 22)
# animated icon at the left; ref frames leave it out
TEXT_AREA = (80, 0, 560, 480)

ANSWER = "Paris is the capital of France."
SEQ_ANSWER, SEQ_HEARTBEAT, SEQ_EXIT, SEQ_END = 0x10, 0x11, 0x12, 0x13
END_MODE = 2

FLOW_EVENTS = {"single_tap", "double_tap", "dashboard_open", "dashboard_close", "long_press_held",
               "long_press_released", "head_up", "head_down"}


def flow_events(run, lens, after, before):
    return [name for _, name, _ in proto.events(run.log.packets_of(lens, "rx", after, before)) if name in FLOW_EVENTS]


def audio(run, lens, after=None, before=None):
    return [p for p in run.log.packets_of(lens, "rx", after, before) if p.data[:1] == b"\xF1"]


def seq_gaps(packets):
    return [(a.data[1], b.data[1]) for a, b in zip(packets, packets[1:]) if (b.data[1] - a.data[1]) % 256 != 1]


def long_press(tl, lens, press, release):
    tl.at(press, lens, touch.press())
    tl.at(release, lens, touch.release())


def common(c, run, press):
    if not link.check_esb(c):
        return False
    for lens in LENSES:
        c.boots(lens, 1)
        c.no_fatal(lens)
        link.check_paired(c, lens, after=link.ENABLE_AT)
        c.frame_appears(lens, DASHBOARD, DON_AT, press)
    return True


def check_long_press(c, run, press, release, label):
    c.log_has("turn on the mic and start to speak!", "slave", after=press + 0.46, before=press + 1.5)
    c.packet("slave", "rx", b"\xF5\x17", press, press + EVENT_WITHIN)
    c.log_has("#####Long press end", "slave", after=release + 0.3, before=release + 1.5)
    c.packet("slave", "rx", b"\xF5\x18", release, release + EVENT_WITHIN)
    first = None
    for lens in LENSES:
        c.log_has("display_reflash_screen 20 done", lens, after=press, before=press + 3.0)
        shown = c.frame_appears(lens, LISTENING, press, press + 3.0)
        if shown is not None:
            c.frame_holds(lens, LISTENING, shown.t + 0.5, release)
            c.ref_frame("%s_listening_%s" % (label, lens), run.frames[lens].last_before(release), lens=lens,
                        region=TEXT_AREA)
            if lens == "master":
                first = shown
    return first


def check_microphone(c, run, start, end, label):
    packets = audio(run, "master", start, end)
    if c.true(packets, "no F1 from the master between %.1f and %.1f s" % (start, end), "master", (start, end)):
        c.equal(seq_gaps(packets), [], "sequence gaps in the master's F1 stream (%s)" % label, "master")
        c.equal(sorted({len(p.data) for p in packets}), [202], "F1 packet sizes (%s)" % label, "master")
        c.true(packets[-1].t - packets[0].t > (end - start) - 1.0 and len(packets) >= 8 * (end - start - 1.0),
               "%d F1 packets from %.2f to %.2f s" % (len(packets), packets[0].t, packets[-1].t), "master", (start, end))
        payload, _ = Counter(p.data[2:] for p in packets).most_common(1)[0]
        c.ref_equal("lc3_payload_%s" % label, payload.hex(" ").upper(), lens="master",
                    message="steady LC3 payload of the 1 kHz sine")
    c.equal(len(audio(run, "slave")), 0, "F1 packets from the slave", "slave")


class EvenAi(Scenario):
    name = "even_ai"
    seconds = 42
    description = "slave long press -> Even AI on both, F1 from the master; 0x54 answer shown, 0x55, 0x56, 0x54 sub 1 ends it"
    PRESS, RELEASE = 17.0, 20.0
    ANSWER_AT = 22.0
    HEARTBEAT_AT = 25.0
    EXIT_AT = 27.0
    END_AT = 30.0

    def build(self, tl):
        tl.execute("both", pdm.sine(8000, 1000))
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        long_press(tl, "slave", self.PRESS, self.RELEASE)
        for t, packet in self.packets():
            tl.at(t, "slave", phone.send(packet))         # the app's order: left, then right
            tl.at(t, "master", phone.send(packet))

    def packets(self):
        return ((self.ANSWER_AT, proto.evenai_answer(SEQ_ANSWER, ANSWER, progress=100)),
                (self.HEARTBEAT_AT, proto.evenai_heartbeat(SEQ_HEARTBEAT)),
                (self.EXIT_AT, proto.evenai_exit(SEQ_EXIT)),
                (self.END_AT, proto.evenai_status(SEQ_END, END_MODE)))

    def check(self, run):
        c = run.check
        if not common(c, run, self.PRESS):
            return
        check_long_press(c, run, self.PRESS, self.RELEASE, "even_ai")
        for lens in LENSES:
            c.ref_equal("events_long_press_" + lens, flow_events(run, lens, self.PRESS, self.ANSWER_AT), lens=lens,
                        message="F5 events from the press to the answer")
        answer, heartbeat, exit_packet, end = (packet for _, packet in self.packets())
        page = ~LISTENING & lit_between(100, 640 * 480)

        for lens in LENSES:
            self.reply(c, lens, answer, self.ANSWER_AT, "answer",
                       bytes((0x54, 0x0A, 0x00, SEQ_ANSWER, 0x03, 1, 0, 1, 0, proto.OK)))
            c.log_has("even_ai_v2 action change, id:3,status:0", lens, after=self.ANSWER_AT,
                      before=self.ANSWER_AT + 2.0)
            if c.frame_appears(lens, page, self.ANSWER_AT, self.ANSWER_AT + 2.0) is not None:
                c.ref_frame("even_ai_answer_" + lens, run.frames[lens].last_before(self.HEARTBEAT_AT - 0.1),
                            lens=lens, region=TEXT_AREA)

        for lens in LENSES:
            self.reply(c, lens, heartbeat, self.HEARTBEAT_AT, "heartbeat",
                       bytes((0x55, 0x07, 0x00, SEQ_HEARTBEAT, 0x05, proto.OK, 0x00)))

        for lens in LENSES:
            self.reply(c, lens, exit_packet, self.EXIT_AT, "exit", bytes((0x56, 0x07, 0x00, SEQ_EXIT, 0x08, 0x00, 0x00)))
            c.frame_holds(lens, page, self.ANSWER_AT + 2.0, self.END_AT)
            c.ref_frame("even_ai_answer_after_0x56_" + lens, run.frames[lens].last_before(self.END_AT - 0.1),
                        lens=lens, region=TEXT_AREA)
            c.log_lacks("evenai_v2:self exit", lens=lens, before=self.END_AT)
        c.log_has("STOP trigger Success", "master", after=self.EXIT_AT, before=self.EXIT_AT + 1.0)

        for lens in LENSES:
            self.reply(c, lens, end, self.END_AT, "end", bytes((0x54, 0x07, 0x00, SEQ_END, 0x01, proto.OK, END_MODE)))
            gone = c.log_has("evenai_v2:self exit", lens, after=self.END_AT, before=self.END_AT + 3.0)
            c.frame_appears(lens, lit_between(0, 0), self.END_AT, self.END_AT + 2.0)
            back = c.frame_appears(lens, DASHBOARD, self.END_AT, self.END_AT + 8.0)
            if back is not None:
                c.frame_holds(lens, DASHBOARD, back.t + 1.5, run.seconds - 0.5)
                c.ref_close("seconds_end_to_dashboard_" + lens, round(back.t - self.END_AT, 2), abs_tol=1.5,
                            lens=lens, message="seconds from 0x54 sub 1 to the dashboard")
            if gone is not None:
                c.ref_equal("events_after_end_" + lens, flow_events(run, lens, self.END_AT, run.seconds),
                            lens=lens, message="F5 events after Even AI ended")

        check_microphone(c, run, self.PRESS + 2.0, self.EXIT_AT, "even_ai")
        c.ref_equal("audio_with_dashboard_after_end", bool(audio(run, "master", self.END_AT + 4.0)), lens="master",
                    message="the master streams again once the dashboard is back")

    @staticmethod
    def reply(c, lens, request, t, label, expected):
        _, reply = link.check_answered(c, lens, request, request[:1], t, within=1.5)
        if reply is not None:
            c.equal(reply.data[:len(expected)], expected, "reply to the %s (%s)" % (label, request[:5].hex(" ")), lens)
            c.ref_equal("%s_reply_%s" % (label, lens), proto.normalise(reply.data), lens=lens)


class EvenAiTimeout(Scenario):
    name = "even_ai_timeout"
    seconds = 42
    description = "slave long press, the phone never answers: Even AI leaves by itself after 20 s, dashboard back"
    PRESS, RELEASE = 15.0, 18.0
    TIMEOUT = (18.0, 23.0)          # 20 s without a phone packet

    def build(self, tl):
        tl.execute("both", pdm.sine(8000, 1000))
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        long_press(tl, "slave", self.PRESS, self.RELEASE)

    def check(self, run):
        c = run.check
        if not common(c, run, self.PRESS):
            return
        shown = check_long_press(c, run, self.PRESS, self.RELEASE, "even_ai_timeout")
        for lens in LENSES:
            c.ref_equal("events_long_press_" + lens, flow_events(run, lens, self.PRESS, self.RELEASE + 2.0),
                        lens=lens, message="F5 events of the long press")
        c.equal([p.hex for p in run.log.packets_of(None, "tx", link.ENABLE_AT + 3.0)], [],
                 "packets from the phone after the bring-up")
        if shown is None:
            return
        lo, hi = shown.t + self.TIMEOUT[0], shown.t + self.TIMEOUT[1]
        for lens in LENSES:
            gone = c.log_has("evenai_v2:self exit", lens, after=shown.t + 5.0, before=hi)
            if gone is None:
                continue
            c.true(lo <= gone.t, "Even AI left %.2f s after its screen came up, expected %g..%g s"
                   % (gone.t - shown.t, self.TIMEOUT[0], self.TIMEOUT[1]), lens)
            c.ref_close("seconds_to_self_exit_" + lens, round(gone.t - shown.t, 1), abs_tol=1.5, lens=lens,
                        message="seconds from the listening screen to Even AI's own exit")
            c.frame_holds(lens, LISTENING, shown.t + 1.0, gone.t - 0.5)
            back = c.frame_appears(lens, DASHBOARD, gone.t, gone.t + 4.0)
            if back is not None:
                c.frame_holds(lens, DASHBOARD, back.t + 1.5, run.seconds - 0.5)
            c.ref_equal("events_after_exit_" + lens, flow_events(run, lens, gone.t - 0.5, run.seconds), lens=lens,
                        message="F5 events after Even AI left")
        check_microphone(c, run, self.PRESS + 2.0, shown.t + self.TIMEOUT[0], "even_ai_timeout")


SCENARIOS = [EvenAi(), EvenAiTimeout()]
