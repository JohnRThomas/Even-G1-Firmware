"""Phone link keep-alive, drops and reconnects. F5 11 after a reconnect depends on the 1 s monitor
tick, so 4D FB is queued with each reconnect. The unbond case is not named link_unpair so
`-k pair` selects pair only.
"""
import re

from g1reg import Scenario, imu, lit_between, link, monitor, phone, proto

ENABLE = link.ENABLE_AT
LENSES = link.LENSES


def _common(c, run, lens, boots=1):
    c.boots(lens, boots)
    c.no_fatal(lens)
    c.log_lacks("disconnect because invalid mac", lens=lens)
    c.phone_lacks("pairing failed", lens)
    paired = link.check_paired(c, lens, after=ENABLE)
    session = link.check_session(c, lens, ENABLE)
    return paired, session


def _session_again(c, lens, connect, mtu_after):
    _, reply = link.check_answered(c, lens, proto.mtu_set(), b"\x4D\xC9", max(mtu_after, connect.t),
                                   within=link.PAIR_WITHIN)
    return link.check_session(c, lens, connect.t, within=link.SESSION_WITHIN + (reply.t - connect.t if reply else 0))


def _reason(line):
    match = re.search(r"reason (0x[0-9A-Fa-f]{2})", line.text) if line is not None else None
    return match.group(1) if match else None


class Keepalive(Scenario):
    name = "link_keepalive"
    seconds = 82
    description = "heartbeat (master) and the app's 2C 01 keep-alive (slave) keep both links up for 68 s"
    frames = False
    KEEPALIVE = [22, 32, 42, 52, 62, 72]
    STATE_AT = 81.0

    def build(self, tl):
        # Heartbeats are logged only at debug level.
        tl.execute("both", monitor("logLevel 0 sysbus.vcentral"))
        link.bring_up(tl, lenses="master")
        link.bring_up(tl, lenses="slave", heartbeat_seconds=0)
        for t in self.KEEPALIVE:
            tl.at(t, "slave", phone.send(proto.device_info_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        for lens in LENSES:
            _common(c, run, lens)
            c.phone_lacks("disconnected", lens)
            c.phone_lacks("link dropped", lens)
            link.check_state(c, lens, "end")

        late_tx = run.log.packets_of("master", "tx", ENABLE + 3.0)
        c.equal([p.hex for p in late_tx], [], "packets from the master's phone after the bring-up", "master")
        sent = run.log.model_lines(re.compile(r"^heartbeat [0-9A-F]{2}"), "master", "vcentral")
        answered = run.log.model_lines("heartbeat answered", "master", "vcentral")
        span = self.STATE_AT - ENABLE - 1.5
        c.true(len(sent) >= int(span // 10) - 1, "%d heartbeats from the master's phone in %.0f s" % (len(sent), span),
               "master", detail="\n".join(repr(m) for m in sent))
        c.true(len(answered) >= len(sent) - 1, "%d of %d heartbeats answered" % (len(answered), len(sent)), "master")
        c.ref_close("heartbeats_master", len(sent), abs_tol=1, lens="master", message="heartbeats sent")
        heartbeat_bytes = sorted({m.text.split(" ", 1)[1][:9] for m in sent})
        c.equal(heartbeat_bytes, ["25 06 00 "], "heartbeat packets (25 06 00 SEQ 04 SEQ)", "master")

        c.equal(len(run.log.model_lines(re.compile(r"^heartbeat"), "slave", "vcentral")), 0,
                "heartbeats from the slave's phone (HeartbeatSeconds 0)", "slave")
        replies = []
        for t in self.KEEPALIVE:
            _, rx = link.check_answered(c, "slave", proto.device_info_get(), b"\x2C\x66", t, within=2.0)
            replies.append(proto.normalise(rx.data) if rx else None)
        c.ref_equal("keepalive_replies_slave", replies, lens="slave")


class Silence(Scenario):
    name = "link_silence"
    seconds = 64
    description = "no heartbeat: Android phone (master) dropped 30 s after its last packet, reconnects bonded; iOS (slave) kept"
    frames = False
    STATE_AT = 63.0
    # After the latest possible drop and reconnect.
    MTU_AGAIN_AT = 48.0

    def build(self, tl):
        link.bring_up(tl, os={"master": proto.ANDROID, "slave": proto.IOS}, heartbeat_seconds=0)
        tl.at(self.MTU_AGAIN_AT, "master", phone.send(proto.mtu_set()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        for lens in LENSES:
            _common(c, run, lens)
            link.check_state(c, lens, "end")
            c.phone_lacks("link dropped", lens)

        drop = c.phone_has("disconnected: the lens closed the link", "master", ENABLE)
        if drop is not None:
            c.true(drop.t < self.MTU_AGAIN_AT - 1.0, "the drop at %.2f s came too late for this timeline" % drop.t,
                   "master")
            c.equal(_reason(drop), "0x13", "reason the lens closed the link with "
                    "(BT_HCI_ERR_REMOTE_USER_TERM_CONN, ble_drop_silent_phone)", "master")
            last = run.log.packets_of("master", "tx", ENABLE, drop.t)
            if c.true(last, "the master's phone sent nothing before the drop", "master"):
                silence = drop.t - last[-1].t
                # 1 s monitor loop after 30 s
                c.true(30.0 < silence <= 33.0, "dropped %.2f s after the last packet (%s), expected 30..33 s"
                       % (silence, last[-1]), "master")
                c.ref_close("silence_before_drop_master", round(silence, 2), abs_tol=1.5, lens="master",
                            message="seconds from the last packet to the drop")
            # 0x16, or 0x22 ~2 s later if the phone's LL_TERMINATE_IND ack was missed
            gone = c.log_has("ancs_disconnected(): from %s (reason 0x" % link.PHONE, "master",
                             after=drop.t - 0.5, before=drop.t + link.RECONNECT_WITHIN)
            if gone is not None:
                c.true(_reason(gone) in ("0x16", "0x22"), "the lens reported reason %s" % _reason(gone), "master")
                c.note("master: the lens reported the end of the link with reason %s" % _reason(gone))
            connect = link.check_reconnected(c, "master", drop.t, bonded=True)
            if connect is not None:
                _session_again(c, "master", connect, self.MTU_AGAIN_AT)
            c.equal(len(run.log.phone_lines("disconnected", "master")), 1, "drops of the master's link", "master")

        c.phone_lacks("disconnected", "slave")
        last = run.log.packets_of("slave", "tx")
        if c.true(last, "the slave's phone sent its bring-up", "slave"):
            c.true(self.STATE_AT - last[-1].t > 45.0, "the slave's phone was silent for only %.1f s"
                   % (self.STATE_AT - last[-1].t), "slave")
        _, info = link.check_answered(c, "slave", proto.device_info_get(proto.IOS), b"\x2C\x66", ENABLE, within=1.0)
        if info:
            c.ref_equal("device_info_ios_slave", proto.normalise(info.data), lens="slave")


class Disconnect(Scenario):
    name = "link_disconnect"
    seconds = 36
    description = "the phone closes the link (Disconnect / Bluetooth off+on); both reconnect bonded and answer again"
    frames = False
    CLOSE_AT = 20.0
    BLUETOOTH_ON_AT = 21.0
    ASK_AT = 30.0
    STATE_AT = 35.0

    def build(self, tl):
        link.bring_up(tl)
        tl.at(self.CLOSE_AT, "master", phone.monitor("Disconnect"))
        tl.at(self.CLOSE_AT, "master", phone.send(proto.mtu_set()))
        tl.at(self.CLOSE_AT, "slave", phone.disable())                      # drops queued packets too
        tl.at(self.BLUETOOTH_ON_AT, "slave", phone.enable())
        tl.at(self.BLUETOOTH_ON_AT, "slave", phone.send(proto.mtu_set()))
        tl.at(self.ASK_AT, "both", phone.send(proto.device_info_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        for lens in LENSES:
            _common(c, run, lens)
            closed = c.phone_has("disconnected: the phone closed the link", lens, self.CLOSE_AT, self.CLOSE_AT + 1.0)
            c.log_has("ancs_disconnected(): from %s (reason 0x13)" % link.PHONE, lens,
                      after=self.CLOSE_AT, before=self.CLOSE_AT + 1.0)
            c.phone_lacks("disconnected", lens, ENABLE, self.CLOSE_AT - 0.01)
            if closed is None:
                continue
            since = self.BLUETOOTH_ON_AT if lens == "slave" else closed.t
            if lens == "slave":
                c.phone_lacks("connected to ", lens, closed.t, self.BLUETOOTH_ON_AT)
            connect = link.check_reconnected(c, lens, since, bonded=True)
            if connect is not None:
                _session_again(c, lens, connect, self.CLOSE_AT)
            _, rx = link.check_answered(c, lens, proto.device_info_get(), b"\x2C\x66", self.ASK_AT, within=2.0)
            if rx:
                c.ref_equal("device_info_after_reconnect_" + lens, proto.normalise(rx.data), lens=lens)
            c.equal(len(run.log.phone_lines("connected to ", lens)), 2, "connections", lens)
            link.check_state(c, lens, "end")


class Unpair(Scenario):
    name = "link_unbond"
    seconds = 38
    description = "0x47 to both lenses: 47 C9, bond deleted, link closed; the phone pairs afresh and the session works"
    frames = False
    UNPAIR_AT = 20.0
    MTU_AGAIN_AT = 21.0
    ASK_AT = 32.0
    STATE_AT = 37.0

    def build(self, tl):
        link.bring_up(tl)
        tl.at(self.UNPAIR_AT, "both", phone.send(proto.unpair()))
        tl.at(self.MTU_AGAIN_AT, "both", phone.send(proto.mtu_set()))
        tl.at(self.ASK_AT, "both", phone.send(proto.device_info_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        t0 = self.UNPAIR_AT
        for lens in LENSES:
            _common(c, run, lens)
            _, reply = link.check_answered(c, lens, proto.unpair(), b"\x47", t0, within=1.0)
            if reply:
                c.ref_equal("unpair_reply_" + lens, proto.normalise(reply.data), lens=lens)
            c.log_has("*****will unbond current bt connection*****", lens, after=t0, before=t0 + 1.0)
            c.log_has("bond_deleted conn: %s" % link.PHONE, lens, after=t0, before=t0 + 1.0)
            c.log_has("bt_conn_disconnect because recv unpair", lens, after=t0, before=t0 + 1.0)
            closed = c.phone_has("disconnected: the lens closed the link", lens, t0, t0 + 2.0)
            if closed is None:
                continue
            c.equal(_reason(closed), "0x13", "reason the lens closed the link with", lens)
            c.true(closed.t < self.MTU_AGAIN_AT, "the link closed at %.2f s, after the 4D FB was queued" % closed.t, lens)
            connect = link.check_reconnected(c, lens, closed.t, bonded=False)
            if connect is not None:
                _session_again(c, lens, connect, self.MTU_AGAIN_AT)
            _, rx = link.check_answered(c, lens, proto.device_info_get(), b"\x2C\x66", self.ASK_AT, within=2.0)
            if rx:
                c.ref_equal("device_info_after_repair_" + lens, proto.normalise(rx.data), lens=lens)
            c.equal(len(run.log.phone_lines("pairing: complete", lens)), 2, "pairings", lens)
            link.check_state(c, lens, "end")


class Reboot(Scenario):
    name = "link_reboot"
    seconds = 44
    description = "#r reboots the slave mid-session: reconnect with the bond, F5 11, 2C answered, dashboard state back"
    DON_AT = 8.0
    REBOOT_AT = 20.0
    ASK_AT = 34.0
    STATE_AT = 43.0
    # A master reboot stalls ESB sync for 10+ s.
    LENS = "slave"

    def build(self, tl):
        tl.at(self.DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.REBOOT_AT, self.LENS, phone.send(proto.reboot()))
        tl.at(self.ASK_AT, self.LENS, phone.send(proto.device_info_get()))
        link.query_state(tl, self.STATE_AT, "end")

    def check(self, run):
        c = run.check
        lens, other, t0 = self.LENS, "master", self.REBOOT_AT
        if not link.check_esb(c, before=t0):
            return
        for each in LENSES:
            _common(c, run, each, boots=2 if each == lens else 1)
            link.check_state(c, each, "end")

        c.phone_lacks("disconnected", other)
        c.phone_lacks("link dropped", other)

        c.packet(lens, "tx", proto.reboot(), t0, t0 + 1.0)
        c.log_has("sys reboot because reboot cmd", lens, after=t0, before=t0 + 1.0)
        banners = run.log.boots(lens)
        if len(banners) == 2:
            c.true(t0 < banners[1].t < t0 + 1.5, "second boot at %.2f s" % banners[1].t, lens)
        dropped = c.phone_has("link dropped: the lens was reset", lens, t0, t0 + 1.5)
        if dropped is None:
            return
        connect = link.check_reconnected(c, lens, dropped.t, bonded=True)
        if connect is not None:
            session = link.check_session(c, lens, connect.t)
            if session is not None:
                c.ref_close("session_after_reconnect_" + lens, round(session.t - connect.t, 2), abs_tol=6.0,
                            lens=lens, message="seconds from the reconnect to F5 11")
        _, rx = link.check_answered(c, lens, proto.device_info_get(), b"\x2C\x66", self.ASK_AT, within=2.0)
        if rx:
            c.ref_equal("device_info_after_reboot_" + lens, proto.normalise(rx.data), lens=lens)

        # The slave's panel is not checked: the ESB display sync after its reboot is unreliable.
        wake = c.log_has("IMU:wakeup:dashboard: trigger_on_screen -> 1", lens, after=dropped.t, before=dropped.t + 8.0)
        if wake is not None:
            c.log_has("sync display resume", lens, after=dropped.t, before=wake.t + 1.0)
            c.log_has("turn on -2v for panel.", lens, after=wake.t - 0.5, before=wake.t + 1.0)
        shown = c.frame_appears(other, lit_between(1000, 640 * 480), self.DON_AT, self.STATE_AT)
        if shown is not None:
            end = run.frames[other].last_before(self.STATE_AT)
            c.true(end.lit >= 1000, "the master's panel at the end: %s" % end.describe(), other)
            c.ref_close("lit_master", end.lit, rel=0.05, lens=other, message="lit pixels of the master's dashboard")


SCENARIOS = [Keepalive(), Silence(), Disconnect(), Unpair(), Reboot()]
