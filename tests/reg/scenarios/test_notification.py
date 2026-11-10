"""Phone notifications: whitelist, chunked 4B, unread badge, 4C clear, and pop-up vs icon by the
auto-display setting. With the dashboard up a notification only bumps the badge.
"""
from g1reg import Scenario, imu, link, lit_between, matches_ref, phone, ppm, proto

DON_AT = 14.0
LENSES = link.LENSES
L = "slave"                       # the app's left lens
R = "master"                      # the right lens
CHUNK_GAP = 0.5
APP = ("com.example.chat", "Chat")
DARK = lit_between(0, 0)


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


def common(c, lens):
    c.boots(lens, 1)
    c.no_fatal(lens)
    c.phone_lacks("disconnected", lens)
    link.check_paired(c, lens, after=link.ENABLE_AT)


def dashboard_up(c, run, at):
    for lens in LENSES:
        c.frame_holds(lens, lit_between(1000, 640 * 480), at - 1.0, at)


def chunks_acked(c, lens, packets, at, more, done, key):
    replies = []
    for i, packet in enumerate(packets):
        expected = done if i == len(packets) - 1 else more
        _, reply = link.check_answered(c, lens, packet, expected, at + CHUNK_GAP * i - 0.01, within=1.0)
        replies.append(proto.normalise(reply.data) if reply is not None else None)
    c.ref_equal(key, replies, lens=lens)
    return replies


def both_show(c, run, name, after, before):
    frames = {}
    for lens in LENSES:
        frame, seconds = run.frames[lens].dominant(after, before)
        if frame is None or seconds < 0.5 * (before - after):
            c.fail("%s: no content stayed on the panel" % name, lens, (after, before))
            return None
        if frame.lit == 0:
            c.fail("%s: the panel is dark (%s)" % (name, frame.describe()), lens, (after, before))
            return None
        frames[lens] = frame
    c.ref_frame(name, frames["master"], lens="master")
    differing = ppm.diff_pixels(frames["master"].pixels, frames["slave"].pixels)
    c.true(differing == 0, "%s: the slave's panel differs from the master's in %d pixels" % (name, differing), "slave",
           (after, before))
    return frames["master"]


def status_get(c, at, seq, unread, key):
    _, reply = link.check_answered(c, R, proto.status_get(seq), b"\x22\x05", at, within=1.5)
    if reply is not None:
        c.equal(proto.decode(reply.data)["unread"], unread, "unread count in 22 05", R)
        c.ref_equal(key, proto.normalise(reply.data), lens=R)
    return reply


class Notification(Scenario):
    name = "notification"
    seconds = 46
    description = "4F on, whitelist (04 CB/C9, 2E), 4B in two chunks (CB/C9): badge 1 + 22 0A, 22 05; 4C clears it"
    AUTO_AT = 14.0
    AUTO_GET_AT = 15.0
    WHITELIST_AT = 16.0
    WHITELIST_GET_AT = 17.5
    NOTIFY_AT = 22.0
    STATUS1_AT = 27.0
    CLEAR_AT = 32.0
    STATUS2_AT = 36.0
    WHITELIST = proto.whitelist_set(proto.whitelist_json([("nodomain.freeyourgadget.gadgetb", "Gadgetbridge"), APP]))
    MESSAGE = proto.notification(7, APP[0], "Lunch at noon?", "Meet at the cafe on the corner.", display_name=APP[1])

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        send_both(tl, self.AUTO_AT, proto.notification_auto_display_set(True, 6))
        send(tl, self.AUTO_GET_AT, L, proto.notification_auto_display_get())
        send(tl, self.WHITELIST_AT, L, self.WHITELIST, gap=CHUNK_GAP)
        send(tl, self.WHITELIST_GET_AT, L, proto.whitelist_get())
        send(tl, self.NOTIFY_AT, L, self.MESSAGE, gap=CHUNK_GAP)
        send(tl, self.STATUS1_AT, R, proto.status_get(1))
        send(tl, self.CLEAR_AT, L, proto.notification_clear(7))
        send(tl, self.STATUS2_AT, R, proto.status_get(2))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        dashboard_up(c, run, self.NOTIFY_AT)
        for lens in LENSES:
            common(c, lens)
            _, reply = link.check_answered(c, lens, proto.notification_auto_display_set(True, 6), b"\x4F\xC9\x01",
                                           self.AUTO_AT, within=1.5)
            if reply is not None:
                c.ref_equal("auto_display_reply_" + lens, proto.normalise(reply.data), lens=lens)
        _, auto = link.check_answered(c, L, proto.notification_auto_display_get(), b"\x3C\xC9", self.AUTO_GET_AT,
                                      within=1.5)
        if auto is not None:
            d = proto.decode(auto.data)
            c.equal([d["enabled"], d["seconds"]], [1, 6], "3C after 4F 01 06", L)
        chunks_acked(c, L, self.WHITELIST, self.WHITELIST_AT, b"\x04\xCB", b"\x04\xC9", "whitelist_replies")
        whitelist = run.log.packets_of(L, "rx", self.WHITELIST_GET_AT, self.NOTIFY_AT - 0.1)
        c.ref_equal("whitelist_get_replies", [proto.normalise(p.data) for p in whitelist if p.data[:1] == b"\x2E"],
                    lens=L)
        chunks_acked(c, L, self.MESSAGE, self.NOTIFY_AT, b"\x4B\xCB", b"\x4B\xC9", "notification_replies")
        done = self.NOTIFY_AT + CHUNK_GAP * (len(self.MESSAGE) - 1)
        c.log_has("update pos to 10, uidtail 7 ", L, after=done, before=done + 1.5)
        badge = c.packet(R, "rx", b"\x22\x0A", done, done + 3.0)
        if badge is not None:
            c.equal(proto.decode(badge.data)["unread"], 1, "unread count in 22 0A after the notification", R)
            c.ref_equal("status_badge", proto.normalise(badge.data), lens=R)
        both_show(c, run, "dashboard_badge1", done + 2.0, self.CLEAR_AT)
        status_get(c, self.STATUS1_AT, 1, 1, "status_get_1")
        _, cleared = link.check_answered(c, L, proto.notification_clear(7), b"\x4C\xC9", self.CLEAR_AT, within=1.5)
        if cleared is not None:
            c.ref_equal("clear_reply", proto.normalise(cleared.data), lens=L)
        status_get(c, self.STATUS2_AT, 2, 0, "status_get_2")
        both_show(c, run, "dashboard_badge0", self.CLEAR_AT + 2.0, self.seconds - 0.2)
        c.ref_equal("rx_after_clear", proto.transcript(run.log.packets_of(R, "rx", self.CLEAR_AT, self.seconds),
                                                       skip=(0xF1, 0xF5)), lens=R)


class NotificationDisplay(Scenario):
    name = "notification_display"
    seconds = 58
    description = "head down: 4F on -> the notification pops up for ~6 s; 4F off -> only an icon, shown on head up; unknown app -> F6"
    WHITELIST_AT = 14.0
    AUTO_ON_AT = 15.0
    DOWN_AT = 22.0
    ON_AT = 25.0
    AUTO_OFF_AT = 35.0
    AUTO_GET_AT = 36.0
    OFF_AT = 38.0
    UP_AT = 46.0
    UNKNOWN_AT = 50.0
    STATUS_AT = 54.0
    WHITELIST = proto.whitelist_set(proto.whitelist_json([APP]))
    ON = proto.notification(11, APP[0], "Auto display on", "This one pops up while you look down.",
                            display_name=APP[1])
    OFF = proto.notification(12, APP[0], "Auto display off", "This one waits on the dashboard.", display_name=APP[1])
    UNKNOWN = proto.notification(13, "com.example.unknown", "Unknown app", "Not in the whitelist.",
                                 display_name="Unknown")

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        send(tl, self.WHITELIST_AT, L, self.WHITELIST, gap=CHUNK_GAP)
        send_both(tl, self.AUTO_ON_AT, proto.notification_auto_display_set(True, 6))
        tl.at(self.DOWN_AT, "both", imu.gesture("head_down"))
        send(tl, self.ON_AT, L, self.ON, gap=CHUNK_GAP)
        send_both(tl, self.AUTO_OFF_AT, proto.notification_auto_display_set(False, 15))
        send(tl, self.AUTO_GET_AT, L, proto.notification_auto_display_get())
        send(tl, self.OFF_AT, L, self.OFF, gap=CHUNK_GAP)
        tl.at(self.UP_AT, "both", imu.gesture("head_up"))
        send(tl, self.UNKNOWN_AT, L, self.UNKNOWN, gap=CHUNK_GAP)
        send(tl, self.STATUS_AT, R, proto.status_get(1))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        dashboard_up(c, run, self.DOWN_AT)
        for lens in LENSES:
            common(c, lens)
            c.frame_appears(lens, DARK, self.DOWN_AT, self.ON_AT)
        chunks_acked(c, L, self.WHITELIST, self.WHITELIST_AT, b"\x04\xCB", b"\x04\xC9", "whitelist_replies")
        chunks_acked(c, L, self.ON, self.ON_AT, b"\x4B\xCB", b"\x4B\xC9", "on_replies")
        chunks_acked(c, L, self.OFF, self.OFF_AT, b"\x4B\xCB", b"\x4B\xC9", "off_replies")
        _, auto = link.check_answered(c, L, proto.notification_auto_display_get(), b"\x3C\xC9", self.AUTO_GET_AT,
                                      within=1.5)
        if auto is not None:
            d = proto.decode(auto.data)
            c.equal([d["enabled"], d["seconds"]], [0, 15], "3C after 4F 00 0F", L)

        on_done = self.ON_AT + CHUNK_GAP
        c.log_has("IMU:wakeup:uncomplete msg", R, after=on_done, before=on_done + 3.0)
        for lens in LENSES:
            pop = c.frame_appears(lens, lit_between(1000, 640 * 480), on_done, on_done + 3.0)
            if pop is None:
                continue
            dark = c.frame_appears(lens, DARK, pop.t + 3.0, pop.t + 10.0)
            if dark is not None:
                c.ref_close("popup_seconds_" + lens, round(dark.t - pop.t, 1), abs_tol=1.5, lens=lens,
                            message="seconds the notification stayed up")
        both_show(c, run, "popup", on_done + 2.0, on_done + 4.5)

        off_done = self.OFF_AT + CHUNK_GAP
        both_show(c, run, "unread_icon", off_done + 2.0, self.UP_AT)
        for lens in LENSES:
            c.frame_holds(lens, lit_between(1, 999), off_done + 2.0, self.UP_AT)
        c.packet(R, "rx", b"\xF5\x02", self.UP_AT, self.UP_AT + 3.0)
        both_show(c, run, "notification_on_head_up", self.UP_AT + 3.0, self.UNKNOWN_AT)
        c.equal([p.hex for p in run.log.packets_of(R, "rx", self.UP_AT, self.UNKNOWN_AT) if p.data[:2] == b"\x22\x0A"],
                [], "22 0A after the head-up (the dashboard did not open)", R)

        unknown = [p for p in run.log.packets_of(L, "rx", self.UNKNOWN_AT, self.STATUS_AT) if p.data[:1] == b"\xF6"]
        c.true(unknown, "no F6 (whitelist_app_add) after the notification of an unknown app", L)
        c.ref_equal("unknown_app_replies", proto.transcript(run.log.packets_of(L, "rx", self.UNKNOWN_AT,
                                                                                  self.STATUS_AT),
                                                               skip=(0xF1, 0xF5)), lens=L)
        for lens in LENSES:
            c.frame_holds(lens, matches_ref("notification_on_head_up"), self.UNKNOWN_AT, self.seconds - 0.2)
        _, reply = link.check_answered(c, R, proto.status_get(1), b"\x22\x05", self.STATUS_AT, within=1.5)
        if reply is not None:
            c.equal(proto.decode(reply.data)["unread"], 0, "unread count in 22 05 (both were shown)", R)
            c.ref_equal("status_get", proto.normalise(reply.data), lens=R)


SCENARIOS = [Notification(), NotificationDisplay()]
