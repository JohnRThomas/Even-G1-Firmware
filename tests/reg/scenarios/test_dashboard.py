"""0x06 dashboard settings on both panels (the slave must match the master) and the 22 08 / 22 0A
status. Pane content (sub 3/4/5/7) may wait for the next periodic redraw.
"""
from g1reg import Scenario, imu, link, lit_between, phone, ppm, proto, touch

DON_AT = 14.0
FIRST_AT = 21.0
STEP = 2.0
SETTLE = 0.4
REDRAW = 1.5                     # periodic redraws are <= ~1.4 s apart
TAP_SETTLE = 1.0
CHUNK_GAP = 0.04
LENSES = link.LENSES
T_1435 = 1762958100              # local time sent as UTC
T_2105 = 1762981500
DARK = lit_between(0, 0)
DASHBOARD = lit_between(1000, 640 * 480)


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


def shown(c, run, name, after, before, region=None):
    frames = {}
    for lens in LENSES:
        frame, seconds = run.frames[lens].dominant(after, before)
        if frame is None:
            c.fail("%s: nothing on the panel" % name, lens, (after, before))
            return None
        c.true(seconds >= 0.5 * (before - after), "%s: no content stayed on the panel (longest %.2f s of %.2f s, %s)"
               % (name, seconds, before - after, frame.describe()), lens, (after, before))
        c.true(frame.lit >= 500, "%s: the panel is dark (%s)" % (name, frame.describe()), lens, (after, before))
        frames[lens] = frame
    c.ref_frame(name, frames["master"], lens="master", region=region)
    differing = ppm.diff_pixels(frames["master"].pixels, frames["slave"].pixels, region)
    c.true(differing == 0, "%s: the slave's panel differs from the master's in %d pixels (%s / %s)"
           % (name, differing, frames["master"].describe(), frames["slave"].describe()), "slave", (after, before))
    return frames["master"]


def head_up_status(c, down_at, up_at, key, mode=None, pane=None):
    for lens in LENSES:
        c.frame_appears(lens, DARK, down_at, up_at)
    status = c.packet("master", "rx", b"\x22\x0A", up_at, up_at + 4.0)
    if status is None:
        return None
    d = proto.decode(status.data)
    c.ref_equal(key, proto.normalise(status.data), lens="master")
    if mode is not None:
        c.equal([d["dashboard_mode"], d["pane"]], [mode, pane], "22 0A dashboard mode and pane after head up",
                "master")
    for lens in LENSES:
        c.frame_appears(lens, DASHBOARD, status.t - 1.0, status.t + 2.0)
    return d


def chart(w=184, h=82):
    """1 bpp, MSB first, rows byte-padded: 1886 bytes"""
    out = bytearray()
    for y in range(h):
        bits = []
        for x in range(w):
            line = int((h - 1) * (0.5 + 0.4 * (((x // 23) % 2) * 2 - 1) * ((x % 23) / 23.0 - 0.5)))
            bits.append(x in (0, w - 1) or y in (0, h - 1) or abs(y - line) <= 1)
        out += _pack(bits)
    return bytes(out)


def map_background(w=376, h=136):
    out = bytearray()
    for y in range(h):
        out += _pack([x in (0, 1, w - 2, w - 1) or y in (0, 1, h - 2, h - 1) or x // 4 == y // 2 or x % 47 == 0
                      for x in range(w)])
    return bytes(out)


def arrow():
    """An arrow pointing up."""
    out = bytearray()
    for y in range(32):
        out += _pack([(abs(x - 16) <= y // 2 and y < 24) or (12 <= x < 20 and y >= 24) for x in range(32)])
    return bytes(out)


def _pack(bits):
    out = bytearray()
    for i in range(0, len(bits), 8):
        byte = 0
        for j in range(8):
            byte = (byte << 1) | (1 if i + j < len(bits) and bits[i + j] else 0)
        out.append(byte)
    return out


def stock(number, code, company, price, change, rate, status, mode=1):
    """mode, pane 1, stocks mode 2, item, set, TLVs (7: chart, u16 len)"""
    body = bytes((mode, 1, 2, number, 1))
    for tag, text in ((1, code), (2, company), (3, price), (4, change), (5, rate)):
        text = text.encode()
        body += bytes((tag, len(text))) + text
    image = chart()
    return body + bytes((6, 1, status, 7)) + len(image).to_bytes(2, "little") + image


def news(number, source, text, mode=1):
    """mode, pane 2, news mode 2, item, set, TLVs (2: text, u16 len)"""
    source, text = source.encode(), text.encode()
    return (bytes((mode, 2, 2, number, 1, 1, len(source))) + source + b"\x02" + len(text).to_bytes(2, "little")
            + text)


class Steps(Scenario):
    """steps(): (time, frame name or None, packets, tap on the master)."""
    HEAD = None
    REGION = None
    MODE_PANE = None

    def steps(self):
        raise NotImplementedError

    def more(self, tl):
        pass

    def more_checks(self, c, run):
        pass

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        for t, _, packets, tap in self.steps():
            send_both(tl, t, packets, gap=CHUNK_GAP)
            if tap:
                tl.at(t, "master", touch.tap())
        if self.HEAD:
            tl.at(self.HEAD[0], "both", imu.gesture("head_down"))
            tl.at(self.HEAD[1], "both", imu.gesture("head_up"))
        self.more(tl)

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        for lens in LENSES:
            common(c, lens)
        steps = self.steps()
        dashboard_up(c, run, steps[0][0])
        taps = []
        for i, (t, name, packets, tap) in enumerate(steps):
            end = steps[i + 1][0] if i + 1 < len(steps) else (self.HEAD[0] if self.HEAD else self.seconds - 0.2)
            for lens in LENSES:
                for packet in packets:
                    _, reply = link.check_answered(c, lens, packet, packet[:5], t, within=2.0)
                    if reply is not None:
                        c.equal(reply.data[-1], 0, "status of the reply %s" % reply.hex, lens)
            if tap:
                sent = [p for p in run.log.packets_of("master", "rx", t, t + 1.5) if p.data[:2] == b"\x22\x08"]
                d = proto.decode(sent[0].data) if sent else None
                taps.append([d["dashboard_mode"], d["pane"], d["page"]] if d else None)
            if name:
                done = t + (2 * CHUNK_GAP * (len(packets) - 1) + L_TO_R if packets else 0.0)
                pane_data = any(p[:1] == b"\x06" and len(p) > 4 and p[4] in (3, 4, 5, 7) for p in packets)
                settle = TAP_SETTLE if tap else (REDRAW if pane_data else SETTLE)
                shown(c, run, name, done + settle, end, self.REGION)
        if taps:
            c.ref_equal("tap_status", taps, lens="master", message="[mode, pane, page] of 22 08 after each tap")
        if self.HEAD:
            mode, pane = self.MODE_PANE if self.MODE_PANE else (None, None)
            head_up_status(c, self.HEAD[0], self.HEAD[1], "status_head_up", mode, pane)
        self.more_checks(c, run)


class DashboardTime(Steps):
    name = "dashboard_time"
    seconds = 52
    description = "0x06 sub 1: 14:35 without weather, a spread of weather icons, no weather again, F + 12 h; 22 05; 22 0A"
    # No weather keeps the last one drawn.
    WEATHER = [(0xFF, 0xFF), (1, 20), (3, 5), (5, 12), (7, 25), (10, 31), (13, 0), (16, 38), (0xFF, 0xFF)]
    HEAD = (FIRST_AT + 21.0, FIRST_AT + 25.0)
    MODE_PANE = (0, 0)
    STATUS_AT = FIRST_AT + 0.7

    def steps(self):
        out = []
        for i, (icon, temp) in enumerate(self.WEATHER):
            packets = [proto.dashboard_time_weather(2 + i, T_1435, icon=icon, temperature=temp)]
            if i == 0:
                packets.insert(0, proto.dashboard_pane_mode(1, 0, 0))
                name = "full_notes_no_weather"
            else:
                name = "icon%d" % icon if icon != 0xFF else "no_weather_keeps_last"
            out.append((FIRST_AT + STEP * i, name, packets, False))
        out.append((FIRST_AT + STEP * len(self.WEATHER), "fahrenheit_12h",
                    [proto.dashboard_time_weather(20, T_2105, icon=1, temperature=20, fahrenheit=True,
                                                  twelve_hour=True)], False))
        return out

    def more(self, tl):
        send(tl, self.STATUS_AT, "master", proto.status_get(30))

    def more_checks(self, c, run):
        _, status = link.check_answered(c, "master", proto.status_get(30), b"\x22\x05", self.STATUS_AT, within=1.5)
        if status is not None:
            d = proto.decode(status.data)
            c.equal([d["unread"], d["low_power"]], [0, 0], "22 05 unread count and low power", "master")
            c.ref_equal("status_get_reply", proto.normalise(status.data), lens="master")
        shown(c, run, "after_head_up", self.HEAD[1] + 3.0, self.seconds - 0.2)


class DashboardPanes(Steps):
    name = "dashboard_panes"
    seconds = 56
    description = "0x06 sub 6: full/dual x panes 0..5, then minimal; a tap after each -> 22 08; 22 0A on head up"
    MODES = [(0, p) for p in range(6)] + [(1, p) for p in range(6)] + [(2, 0)]
    HEAD = (FIRST_AT + 1.0 + STEP * 13, FIRST_AT + 4.0 + STEP * 13)
    MODE_PANE = MODES[-1]

    def steps(self):
        out = [(FIRST_AT, None, [proto.dashboard_time_weather(1, T_1435, icon=1, temperature=20)], False)]
        for i, (mode, pane) in enumerate(self.MODES):
            t = FIRST_AT + 1.0 + STEP * i
            out.append((t, "mode%d_pane%d" % (mode, pane), [proto.dashboard_pane_mode(2 + i, mode, pane)], False))
            out.append((t + 1.0, None, [], True))
        return out

    def more_checks(self, c, run):
        for i, (mode, pane) in enumerate(self.MODES):
            t = FIRST_AT + 2.0 + STEP * i
            sent = [p for p in run.log.packets_of("master", "rx", t, t + 1.0) if p.data[:2] == b"\x22\x08"]
            if sent:
                c.equal(proto.decode(sent[0].data)["dashboard_mode"], mode, "22 08 mode after the tap", "master")


class DashboardCalendar(Steps):
    name = "dashboard_calendar"
    seconds = 52
    description = "0x06 sub 3: one event, five paged with taps, full mode, none; 0x58 -> NN; 0x50 lock; 22 0A"
    ONE = [("Team meeting", "15:00-16:00", "Room 4")]
    # two events per page
    FIVE = [("Team meeting", "15:00-16:00", "Room 4"), ("Dentist", "17:30-18:00", "Main St 12"),
            ("Call Anna", "19:00-19:15", "Phone"), ("Gym", "20:00-21:00", "Downtown"),
            ("Book club", "21:30-22:30", "Library")]
    NEXT_UP_AT = FIRST_AT + 13.5
    LOCK_AT = FIRST_AT + 19.5
    HEAD = (FIRST_AT + 22.0, FIRST_AT + 26.0)
    MODE_PANE = (0, 3)
    NEXT_UP = proto.framed(0x58, 40, 0x01, b"\x00")     # no handler: answered NN

    def steps(self):
        F = FIRST_AT
        return [
            (FIRST_AT, "dual_calendar_loading", [proto.dashboard_time_weather(1, T_1435, icon=1, temperature=20),
                                                 proto.dashboard_pane_mode(2, 1, 3)], False),
            (F + 2.0, "one_event", proto.dashboard_calendar(3, self.ONE, mode=1, pane=3), False),
            (F + 4.0, "five_events_page1", proto.dashboard_calendar(4, self.FIVE, mode=1, pane=3), False),
            (F + 6.0, "five_events_page2", [], True),
            (F + 8.0, "five_events_page3", [], True),
            (F + 10.0, "five_events_page1_again", [], True),
            (F + 12.0, "full_calendar", [proto.dashboard_pane_mode(5, 0, 3)], False),
            (F + 15.0, "no_events", proto.dashboard_calendar(6, [], mode=0, pane=3), False),
        ]

    def more(self, tl):
        send_both(tl, self.NEXT_UP_AT, self.NEXT_UP)
        send(tl, self.LOCK_AT, "master", proto.dashboard_lock_set(41))

    def more_checks(self, c, run):
        for lens in LENSES:
            _, reply = link.check_answered(c, lens, self.NEXT_UP, b"NN", self.NEXT_UP_AT, within=1.5)
            if reply is not None:
                c.equal(proto.decode(reply.data).name, "unknown_command", "reply to 0x58", lens)
        lock = c.packet("master", "rx", b"\x50\x06", self.LOCK_AT, self.LOCK_AT + 2.0)
        if lock is not None:
            c.ref_equal("lock_reply_master", proto.normalise(lock.data), lens="master")
            c.equal(len([p for p in run.log.packets_of("master", "rx", self.LOCK_AT, self.HEAD[0])
                         if p.data[:1] == b"\x50"]), 1, "0x50 packets from the master after the lock", "master")


class DashboardStocks(Steps):
    name = "dashboard_stocks"
    seconds = 50
    description = "0x06 sub 4 (two stocks, 11 chunks each) and sub 5 (two news), dual and full, paged with taps"

    def steps(self):
        F = FIRST_AT
        s1 = stock(1, "GME.XNYS", "GameStop Corp", "21.36", "-0.09", "-0.42%", 2)
        s2 = stock(2, "AAPL.XNAS", "Apple Inc", "270.10", "+1.25", "+0.46%", 1)
        n1 = news(1, "CBS News", "Sunny afternoon with a light wind from the west, highs near 20 degrees.")
        n2 = news(2, "BBC", "Second headline of the day for the news pane of the regression test.")
        return [
            (FIRST_AT, None, [proto.dashboard_time_weather(1, T_1435, icon=1, temperature=20),
                              proto.dashboard_pane_mode(2, 1, 1)], False),
            (F + 1.0, "stock1_dual", proto.dashboard_pane_data(3, 4, s1), False),
            (F + 4.0, "stock1_dual_with_two", proto.dashboard_pane_data(20, 4, s2), False),
            (F + 7.0, "stock2_dual", [], True),
            (F + 9.0, "stock2_full", [proto.dashboard_pane_mode(40, 0, 1)], False),
            (F + 11.0, None, [proto.dashboard_pane_mode(41, 1, 2)], False),
            (F + 12.0, "news1_dual", proto.dashboard_pane_data(42, 5, n1), False),
            (F + 14.0, "news1_dual_with_two", proto.dashboard_pane_data(43, 5, n2), False),
            (F + 16.0, "news2_dual", [], True),
            (F + 18.0, "news2_full", [proto.dashboard_pane_mode(44, 0, 2)], False),
            (F + 20.0, "news1_full", [], True),
        ]

    HEAD = (FIRST_AT + 22.0, FIRST_AT + 25.0)
    MODE_PANE = (0, 2)


class DashboardCanvas(Steps):
    name = "dashboard_canvas"
    seconds = 40
    description = "0x06 sub 7 map pane in dual mode: mode 0, 376x136 background in 36 chunks, 32x32 icon at two places"
    # the map pane in dual mode
    REGION = (200, 180, 440, 180)
    ICON_AT = [(0xAC, 0x34), (0x40, 0x10)]

    def steps(self):
        F = FIRST_AT
        bg = proto.dashboard_pane_data(4, 7, b"\x01\x04\x02\x01" + map_background())
        return [
            (FIRST_AT, "map_pane", [proto.dashboard_time_weather(1, T_1435, icon=1, temperature=20),
                                    proto.dashboard_pane_mode(2, 1, 4), proto.dashboard_pane_data(3, 7, b"\x01\x04\x00")[0]],
             False),
            (F + 2.0, "background", bg, False),
            (F + 7.0, "icon_%02x_%02x" % self.ICON_AT[0], [proto.dashboard_canvas_icon(50, *self.ICON_AT[0], arrow())],
             False),
            (F + 10.0, "icon_%02x_%02x" % self.ICON_AT[1], [proto.dashboard_canvas_icon(51, *self.ICON_AT[1], arrow())],
             False),
        ]

    HEAD = (FIRST_AT + 13.0, FIRST_AT + 15.5)
    MODE_PANE = (1, 4)


SCENARIOS = [DashboardTime(), DashboardPanes(), DashboardCalendar(), DashboardStocks(), DashboardCanvas()]
