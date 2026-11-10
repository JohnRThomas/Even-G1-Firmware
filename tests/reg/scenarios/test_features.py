"""App feature screens. The dashboard is closed first: while it is up most screens are dropped
silently. Frames are compared where the clock is fixed or in regions without it.
"""
from g1reg import Scenario, imu, lit_between, link, phone, ppm, proto, region_nonblank
from g1reg.frames import Pred

DON_AT = 8.0
HEAD_DOWN_AT = 14.0
START = 17.0
LENSES = link.LENSES


def session(tl, seconds, keepalive_from=22.0):
    tl.at(DON_AT, "both", imu.gesture("don"))
    tl.at(HEAD_DOWN_AT, "both", imu.gesture("head_down"))
    link.bring_up(tl, heartbeat_seconds=0)
    t = keepalive_from
    while t < seconds:
        tl.at(t, "both", phone.send(proto.device_info_get()))
        t += 10.0


def check_session(c, run):
    if not link.check_esb(c):
        return False
    for lens in LENSES:
        c.boots(lens, 1)
        c.no_fatal(lens)
        link.check_paired(c, lens, after=link.ENABLE_AT)
        c.phone_lacks("disconnected", lens)
        c.phone_lacks("link dropped", lens)
        c.frame_holds(lens, lit_between(0, 0), HEAD_DOWN_AT + 1.5, START)
    return True


def same_as(frame, what):
    return Pred(lambda f, s: f.sha1 == frame.sha1, "same content as %s (%s)" % (what, frame.describe()))


def replies(run, lens, cmds, after, before=None, events=()):
    return [proto.normalise(p.data) for p in run.log.packets_of(lens, "rx", after, before)
            if p.data[0] in cmds or (p.data[0] == 0xF5 and p.data[1:2] and p.data[1] in events)]


class Teleprompter(Scenario):
    """The master needs a 0x25 sub 4 heartbeat every 2 s, else it stops the screen after 10 s."""
    name = "teleprompter"
    seconds = 39
    description = "0x09/0x24/0x25: teleprompter start, mark position, pause/resume, exit; acks and frames"
    INIT_AT = START
    SYNC_FROM, SYNC_EVERY, SYNC_UNTIL = START + 1.0, 2.0, 35.0
    POSITION_AT = 23.0
    PAUSE_AT = 26.0
    RESUME_AT = 29.0
    EXIT_AT = 33.0
    TEXT = (110, 195, 530, 160)         # text and progress bar, not the clock/timer column

    def build(self, tl):
        session(tl, self.seconds)
        tl.at(self.INIT_AT, "both", phone.send(proto.vector("0x09_teleprompter_init")))
        beat, t = 1, self.SYNC_FROM
        while t < self.SYNC_UNTIL:
            tl.at(t, "master", phone.send(proto.teleprompter_sync(0x10 + beat, beat)))
            beat, t = beat + 1, t + self.SYNC_EVERY
        tl.at(self.POSITION_AT, "both", phone.send(proto.vector("0x09_teleprompter_position")))
        tl.at(self.PAUSE_AT, "both", phone.send(proto.vector("0x24_teleprompter_pause")))
        tl.at(self.RESUME_AT, "both", phone.send(proto.teleprompter_suspend(0x05, False, 1762981210349, 10)))
        tl.at(self.EXIT_AT, "both", phone.send(proto.vector("0x09_teleprompter_exit")))

    def check(self, run):
        c = run.check
        if not check_session(c, run):
            return
        init = proto.vector("0x09_teleprompter_init")
        for lens in LENSES:
            frames = run.frames[lens]
            c.log_has("persist task [running]: 9", lens, after=self.INIT_AT, before=self.INIT_AT + 1.0)
            link.check_answered(c, lens, init, init[:9] + b"\x00", self.INIT_AT - 0.5, within=1.5)
            link.check_answered(c, lens, proto.vector("0x09_teleprompter_position"), b"\x09\x10\x00\x01\x02\x00",
                                self.POSITION_AT - 0.5, within=1.0)
            link.check_answered(c, lens, proto.vector("0x24_teleprompter_pause"), b"\x24\x12\x00\x03\x06\x01",
                                self.PAUSE_AT - 0.5, within=1.0)
            link.check_answered(c, lens, proto.vector("0x09_teleprompter_exit"), b"\x09\x06\x00\x02\x05\x01",
                                self.EXIT_AT - 0.5, within=1.0)
            c.ref_equal("replies_" + lens, replies(run, lens, (0x09, 0x24), self.INIT_AT - 0.5), lens=lens)
            c.log_lacks("disconnection between the AR Glasses and the Bluetooth application", lens=lens)

            shown = c.frame_settles(lens, lit_between(500, 640 * 480), self.INIT_AT, self.POSITION_AT, hold=0.3)
            if shown is not None:
                c.true(shown.t < self.INIT_AT + 2.0, "the teleprompter came up %.2f s after 0x09"
                       % (shown.t - self.INIT_AT), lens)
            c.ref_frame("text_" + lens, frames.last_before(self.POSITION_AT - 0.1), lens=lens, region=self.TEXT)
            paused = frames.last_before(self.RESUME_AT - 0.1)
            c.frame_holds(lens, same_as(paused, "the paused page"), self.PAUSE_AT + 1.0, self.RESUME_AT - 0.1)
            c.ref_frame("paused_" + lens, paused, lens=lens)
            later = frames.last_before(self.EXIT_AT - 0.1)
            c.true(later.sha1 != paused.sha1, "still the paused page at %.2f s, %.1f s after the resume: %s"
                   % (later.t, later.t - self.RESUME_AT, later.describe()), lens)
            c.log_has("temeprompter:self exit", lens, after=self.EXIT_AT, before=self.EXIT_AT + 1.5)
            c.frame_holds(lens, lit_between(0, 0), self.EXIT_AT + 1.0, self.seconds - 0.5)
        for tx in [p for p in run.log.packets_of("master", "tx", self.INIT_AT) if p.data[:1] == b"\x25"]:
            c.packet("master", "rx", tx.data, tx.t, tx.t + 1.0)


def overview_map():
    """RLE (count, value) pairs of two 136x136 1-bpp planes, LSB first."""
    grid = bytearray(2312)
    for y in range(136):
        for b in range(17):
            if y % 34 == 0:
                grid[y * 17 + b] = 0xFF
            elif b % 4 == 0:
                grid[y * 17 + b] = 0x01
    route = bytearray(2312)
    for y in range(20, 120):
        route[y * 17 + 8] = 0x18
    for b in range(8, 15):
        route[20 * 17 + b] = 0xFF
    raw, out, i = bytes(grid) + bytes(route), bytearray(), 0
    while i < len(raw):
        j = i
        while j < len(raw) and raw[j] == raw[i] and j - i < 255:
            j += 1
        out += bytes((j - i, raw[i]))
        i = j
    return bytes(out)


def panoramic_map():
    """Two raw 488x136 1-bpp planes."""
    grid = bytearray(8296)
    for y in range(136):
        for b in range(61):
            if y % 40 == 5:
                grid[y * 61 + b] = 0xFF
            elif b % 10 == 0:
                grid[y * 61 + b] = 0x01
    route = bytearray(8296)
    for y in range(30, 110):
        route[y * 61 + 30] = 0x3C
    return bytes(grid) + bytes(route)


class Navigation(Scenario):
    """Synthetic maps (the vectors' are partly zero). The screen ends 5 s after the arrived page."""
    name = "navigation"
    seconds = 43
    description = "0x0A init, sync, trip status, overview + panoramic maps, arrived, exit: acks and the pages"
    INIT_AT = START
    SYNC_FROM, SYNC_UNTIL = START + 0.5, 37.0
    TRIP_AT = 18.0
    OVERVIEW_AT, OVERVIEW_GAP = 18.5, 0.05
    PANORAMIC_AT, PANORAMIC_GAP = 19.5, 0.04     # after the last overview ack
    ARRIVED_AT = 29.0
    EXIT_AT = 37.0
    AUTO_EXIT = 5.0
    GENERATING_TEXT = (60, 255, 320, 40)    # not the turning arrow

    def build(self, tl):
        session(tl, self.seconds)
        tl.at(self.INIT_AT, "both", phone.send(proto.vector("0x0a_init")))
        beat, t = 1, self.SYNC_FROM
        while t < self.SYNC_UNTIL:
            tl.at(t, "master", phone.send(proto.nav_sync(0x20 + beat // 2, beat)))
            beat, t = beat + 2, t + 1.0
        tl.at(self.TRIP_AT, "both", phone.send(proto.vector("0x0a_trip_status")))
        for i, packet in enumerate(proto.nav_overview_map(0x78, overview_map())):
            tl.at(self.OVERVIEW_AT + self.OVERVIEW_GAP * i, "both", phone.send(packet))
        self.panoramic = proto.nav_panoramic_map(0x81, b"\x00" + panoramic_map())
        for i, packet in enumerate(self.panoramic):
            tl.at(self.PANORAMIC_AT + self.PANORAMIC_GAP * i, "both", phone.send(packet))
        tl.at(self.ARRIVED_AT, "both", phone.send(proto.vector("0x0a_arrived")))
        tl.at(self.EXIT_AT, "both", phone.send(proto.vector("0x0a_exit")))

    def check(self, run):
        c = run.check
        if not check_session(c, run):
            return
        maps_in = self.PANORAMIC_AT + self.PANORAMIC_GAP * (len(self.panoramic) - 1)
        for lens in LENSES:
            frames = run.frames[lens]
            c.log_has("persist task [running]: 10", lens, after=self.INIT_AT, before=self.INIT_AT + 1.0)
            link.check_answered(c, lens, proto.vector("0x0a_init"), b"\x0A\x06\x00\x6D\x00\x00", self.INIT_AT - 0.5,
                                within=1.0)
            link.check_answered(c, lens, proto.vector("0x0a_arrived"), b"\x0A\x1A\x00\xAE\x06\x00",
                                self.ARRIVED_AT - 0.5, within=1.0)
            link.check_answered(c, lens, proto.vector("0x0a_exit"), b"\x0A\x06\x00\xB2\x05\x01",
                                self.EXIT_AT - 0.5, within=1.0)
            answers = [r for r in replies(run, lens, (0x0A,), self.INIT_AT - 0.5) if r[12:14] != "04"]
            c.ref_equal("replies_" + lens, answers, lens=lens, message="0x0A replies (without the syncs)")

            c.frame_appears(lens, lit_between(300, 2000), self.INIT_AT, self.INIT_AT + 2.0)
            c.ref_frame("route_generating_" + lens, frames.last_before(self.OVERVIEW_AT), lens=lens,
                        region=self.GENERATING_TEXT)
            trip = c.frame_settles(lens, lit_between(2000, 640 * 480), maps_in, self.ARRIVED_AT, hold=1.0)
            if trip is not None:
                c.true(trip.t < maps_in + 2.0, "the trip page came %.2f s after the last map chunk"
                       % (trip.t - maps_in), lens)
                page = frames.last_before(self.ARRIVED_AT - 0.1)
                c.frame_holds(lens, same_as(page, "the trip page"), trip.t + 1.0, self.ARRIVED_AT - 0.1)
                c.ref_frame("trip_" + lens, page, lens=lens)
            arrived = frames.last_before(self.ARRIVED_AT + 3.0)
            c.frame_holds(lens, same_as(arrived, "the arrived page"), self.ARRIVED_AT + 1.0,
                          self.ARRIVED_AT + self.AUTO_EXIT - 0.5)
            c.ref_frame("arrived_" + lens, arrived, lens=lens)
            c.log_has("navigation:self exit", lens, after=self.ARRIVED_AT + self.AUTO_EXIT - 1.0,
                      before=self.ARRIVED_AT + self.AUTO_EXIT + 2.0)
            c.frame_holds(lens, lit_between(0, 0), self.ARRIVED_AT + self.AUTO_EXIT + 1.5, self.seconds - 0.5)

        # beat 00 once the screen has ended
        stopped = None
        for tx in [p for p in run.log.packets_of("master", "tx", self.INIT_AT) if p.data[:1] == b"\x0A" and p.data[4] == 4]:
            rx = c.packet("master", "rx", tx.data[:5], tx.t, tx.t + 1.0)
            if rx is None:
                continue
            if rx.data[5] == 0 and stopped is None:
                stopped = rx
            c.equal(rx.data[:6], tx.data[:5] + (b"\x00" if stopped else tx.data[5:6]),
                    "reply to the sync at %.2f s" % tx.t, "master")
        if c.true(stopped is not None, "every sync was answered with its beat; the screen never ended", "master"):
            c.true(self.ARRIVED_AT + self.AUTO_EXIT - 1.0 < stopped.t < self.ARRIVED_AT + self.AUTO_EXIT + 2.5,
                   "the first sync answered with beat 00 at %.2f s" % stopped.t, "master")


class Translate(Scenario):
    """0x0F is the original, 0x0D the translation; the original is not drawn."""
    name = "translate"
    seconds = 35
    description = "0x1C/0x0E/0x0F/0x0D/0x18: translate screen with original and translation; acks and the page"
    CONTROL_AT = START
    MIC_ON_AT = 17.5
    # A second 0F/0D before the slave confirms loses the master's first ack.
    ORIGINAL_CLEAR_AT, TRANSLATION_CLEAR_AT = 18.0, 19.0
    ORIGINAL_AT, TRANSLATION_AT = 20.0, 21.0
    MIC_OFF_AT = 27.0
    EXIT_AT = 28.0
    TEXT = (110, 195, 530, 160)
    LANGUAGES = (0, 300, 105, 45)       # "KR>EN"

    def build(self, tl):
        session(tl, self.seconds)
        tl.at(self.CONTROL_AT, "both", phone.send(proto.vector("0x1c_translate_control")))
        tl.at(self.MIC_ON_AT, "master", phone.send(proto.vector("0x0e_mic_on")))
        tl.at(self.ORIGINAL_CLEAR_AT, "both", phone.send(proto.vector("0x0f_translate_src_clear")))
        tl.at(self.TRANSLATION_CLEAR_AT, "both", phone.send(proto.vector("0x0d_translate_dst_clear")))
        tl.at(self.ORIGINAL_AT, "both", phone.send(proto.vector("0x0f_translate_src_text")))
        tl.at(self.TRANSLATION_AT, "both", phone.send(proto.vector("0x0d_translate_dst_text")))
        tl.at(self.MIC_OFF_AT, "master", phone.send(proto.vector("0x0e_mic_off")))
        tl.at(self.EXIT_AT, "both", phone.send(proto.vector("0x18_exit")))

    def check(self, run):
        c = run.check
        if not check_session(c, run):
            return
        for lens in LENSES:
            frames = run.frames[lens]
            link.check_answered(c, lens, proto.vector("0x1c_translate_control"), b"\x1C\xC9", self.CONTROL_AT - 0.5,
                                within=1.0)
            c.log_has("persist task [running]: 11", lens, after=self.ORIGINAL_CLEAR_AT,
                      before=self.ORIGINAL_CLEAR_AT + 1.0)
            link.check_answered(c, lens, proto.vector("0x0f_translate_src_text"), b"\x0F\xC9\x01\x01\x00",
                                self.ORIGINAL_AT - 0.3, within=1.0)
            link.check_answered(c, lens, proto.vector("0x0d_translate_dst_text"), b"\x0D\xC9\x01\x01\x00",
                                self.TRANSLATION_AT - 0.3, within=1.0)
            link.check_answered(c, lens, proto.vector("0x18_exit"), b"\x18\xC9", self.EXIT_AT - 0.5, within=1.0)
            c.ref_equal("replies_" + lens, replies(run, lens, (0x0D, 0x0E, 0x0F, 0x1C, 0x18), self.CONTROL_AT - 0.5),
                        lens=lens)

            c.frame_appears(lens, region_nonblank(110, 255, 100, 35), self.TRANSLATION_AT, self.TRANSLATION_AT + 3.0)
            page = frames.last_before(self.MIC_OFF_AT - 0.2)
            c.ref_frame("translation_" + lens, page, lens=lens, region=self.TEXT)
            c.ref_frame("languages_" + lens, page, lens=lens, region=self.LANGUAGES)
            text = ppm.crop(page.pixels, *self.TEXT)
            c.frame_holds(lens, Pred(lambda f, s: ppm.crop(f.pixels, *self.TEXT) == text, "the same text column"),
                          self.TRANSLATION_AT + 2.0, self.EXIT_AT)
            c.log_has("translate:self exit", lens, after=self.EXIT_AT, before=self.EXIT_AT + 1.5)
            c.frame_holds(lens, lit_between(0, 0), self.EXIT_AT + 1.0, self.seconds - 0.5)

        link.check_answered(c, "master", proto.vector("0x0e_mic_on"), b"\x0E\xC9\x01", self.MIC_ON_AT - 0.5, within=1.0)
        link.check_answered(c, "master", proto.vector("0x0e_mic_off"), b"\x0E\xC9\x00", self.MIC_OFF_AT - 0.5,
                            within=1.0)
        audio = [p for p in run.log.packets_of("master", "rx", self.TRANSLATION_AT, self.MIC_OFF_AT) if p.data[:1] == b"\xF1"]
        c.true(len(audio) >= 20, "%d F1 audio packets from the master with the microphone on" % len(audio), "master")
        c.equal([p.t for p in run.log.packets_of(None, "rx", self.MIC_OFF_AT + 1.0) if p.data[:1] == b"\xF1"], [],
                "F1 audio after 0E 00")
        c.equal([p.t for p in run.log.packets_of("slave", "rx") if p.data[:1] == b"\xF1"], [], "F1 audio from the slave",
                "slave")


class QuickNote(Scenario):
    """0x51 action 1, enable 1 opens a prompt that closes by itself ~4 s later."""
    name = "quicknote"
    seconds = 36
    description = "0x1E note shown in the dashboard's note pane; 0x51 prompt screen, closes by itself"
    NOTE_AT = START
    HEAD_UP_AT = 18.0
    HEAD_DOWN_AGAIN_AT = 23.0
    PROMPT_AT = 25.0
    PROMPT_SHOWN = 4.0

    def build(self, tl):
        session(tl, self.seconds)
        tl.at(self.NOTE_AT, "both", phone.send(proto.vector("0x1e_quicknote_add")))
        tl.at(self.HEAD_UP_AT, "both", imu.gesture("head_up"))
        tl.at(self.HEAD_DOWN_AGAIN_AT, "both", imu.gesture("head_down"))
        tl.at(self.PROMPT_AT, "both", phone.send(proto.quick_note_update_task(0x30, 1, True)))

    def check(self, run):
        c = run.check
        if not check_session(c, run):
            return
        prompt = proto.quick_note_update_task(0x30, 1, True)
        for lens in LENSES:
            frames = run.frames[lens]
            note = proto.vector("0x1e_quicknote_add")
            link.check_answered(c, lens, note, note[:9] + b"\x00", self.NOTE_AT - 0.5, within=1.0)
            link.check_answered(c, lens, prompt, prompt[:5] + b"\xC9", self.PROMPT_AT - 0.5, within=1.0)
            c.ref_equal("replies_" + lens, replies(run, lens, (0x1E, 0x51), self.NOTE_AT - 0.5), lens=lens)

            c.log_has("IMU:wakeup:dashboard", lens, after=self.HEAD_UP_AT, before=self.HEAD_UP_AT + 3.0)
            dashboard = c.frame_settles(lens, lit_between(1000, 640 * 480), self.HEAD_UP_AT, self.HEAD_DOWN_AGAIN_AT,
                                        hold=1.0)
            if dashboard is not None:
                shown = frames.last_before(self.HEAD_DOWN_AGAIN_AT - 0.1)
                c.frame_holds(lens, same_as(shown, "the dashboard"), dashboard.t + 1.0, self.HEAD_DOWN_AGAIN_AT - 0.1)
                c.ref_frame("dashboard_note_" + lens, shown, lens=lens)
            c.frame_holds(lens, lit_between(0, 0), self.HEAD_DOWN_AGAIN_AT + 1.5, self.PROMPT_AT)

            c.log_has("persist task [running]: 18", lens, after=self.PROMPT_AT, before=self.PROMPT_AT + 1.0)
            page = c.frame_settles(lens, lit_between(100, 640 * 480), self.PROMPT_AT, self.PROMPT_AT + 3.0, hold=1.0)
            if page is not None:
                c.ref_frame("prompt_" + lens, frames.last_before(page.t + 1.0), lens=lens)
            end = c.log_has("prompt:self exit", lens, after=self.PROMPT_AT + self.PROMPT_SHOWN - 1.0,
                            before=self.PROMPT_AT + self.PROMPT_SHOWN + 3.0)
            if end is not None:
                c.frame_holds(lens, lit_between(0, 0), end.t + 1.0, self.seconds - 0.5)


class Countdown(Scenario):
    """`07 <u32 LE seconds> <enable>`; only an hourglass reaches the panel. After a stop, either
    panel
    may keep the time's-up page.
    """
    name = "countdown"
    seconds = 36
    description = "0x07 countdown: 5 s runs out by itself, 90 s stopped by the phone; acks and the pages"
    SHORT_AT, SHORT_S = START, 5
    LONG_AT, LONG_S = 26.0, 90
    STOP_AT = 30.0

    def build(self, tl):
        session(tl, self.seconds)
        tl.at(self.SHORT_AT, "both", phone.send(proto.countdown_set(self.SHORT_S, True)))
        tl.at(self.LONG_AT, "both", phone.send(proto.countdown_set(self.LONG_S, True)))
        tl.at(self.STOP_AT, "both", phone.send(proto.countdown_set(0, False)))

    def check(self, run):
        c = run.check
        if not check_session(c, run):
            return
        ended = {}
        for lens in LENSES:
            frames = run.frames[lens]
            for t, request in ((self.SHORT_AT, proto.countdown_set(self.SHORT_S, True)),
                               (self.LONG_AT, proto.countdown_set(self.LONG_S, True)),
                               (self.STOP_AT, proto.countdown_set(0, False))):
                link.check_answered(c, lens, request, b"\x07\xC9", t - 0.5, within=1.0)
            c.ref_equal("replies_" + lens, replies(run, lens, (0x07,), self.SHORT_AT - 0.5), lens=lens)

            c.log_has("persist task [running]: 2", lens, after=self.SHORT_AT, before=self.SHORT_AT + 1.0)
            page = c.frame_settles(lens, lit_between(50, 640 * 480), self.SHORT_AT, self.SHORT_AT + 3.0, hold=1.0)
            if page is not None:
                c.ref_frame("countdown_" + lens, frames.last_before(page.t + 1.0), lens=lens)
                c.frame_holds(lens, same_as(page, "the countdown page"), page.t, self.SHORT_AT + self.SHORT_S - 0.3)
            ended[lens] = c.log_has("countdown:ts is over", lens, after=self.SHORT_AT + self.SHORT_S - 0.5,
                                    before=self.SHORT_AT + self.SHORT_S + 3.0)
            c.log_has("persist task [running]: 2", lens, after=self.LONG_AT, before=self.LONG_AT + 1.0)
            c.frame_settles(lens, same_as(page, "the countdown page") if page else lit_between(50, 640 * 480),
                            self.LONG_AT, self.STOP_AT, hold=1.0)
            c.log_has("countdown:trigger-off-imm", lens, after=self.STOP_AT, before=self.STOP_AT + 1.5)

        # the slave keeps the time's-up page
        time_up = None
        if ended.get("slave") is not None:
            time_up = c.frame_settles("slave", lit_between(1000, 640 * 480), ended["slave"].t - 0.5, self.LONG_AT,
                                      hold=1.0)
            if time_up is not None:
                c.ref_frame("time_up_slave", run.frames["slave"].last_before(self.LONG_AT - 0.2), lens="slave")
                c.frame_holds("slave", same_as(time_up, "the time's-up page"), time_up.t, self.LONG_AT)
        if ended.get("master") is not None:
            c.frame_holds("master", lit_between(0, 0), ended["master"].t + 2.0, self.LONG_AT)
        for lens in LENSES:
            after = run.frames[lens].last_before(self.seconds - 0.5)
            c.true(after.lit == 0 or (time_up is not None and after.sha1 == time_up.sha1),
                   "after enable 0 the panel shows neither nothing nor the time's-up page: %s" % after.describe(),
                   lens)
            c.frame_holds(lens, same_as(after, "the panel's last content"), self.STOP_AT + 1.0, self.seconds - 0.5)


SCENARIOS = [Teleprompter(), Navigation(), Translate(), QuickNote(), Countdown()]
