"""Master-to-slave ESB sync, 0x4A sync display, and a reboot of either lens. The slave gets the
master's clock but not its dashboard mode, weather or a master-only 0x4E text.
"""
from g1reg import Scenario, display, imu, lit_between, link, phone, ppm, proto
from g1reg.frames import Pred

LENSES = link.LENSES


def same_as(frame, what):
    return Pred(lambda f, s: f.sha1 == frame.sha1, "same content as %s (%s)" % (what, frame.describe()))


def settled_contents(stream, after, before, hold=0.3):
    """Contents held at least `hold` s; a redraw passes through half-drawn states."""
    changes = stream.changes(after, before)
    if not changes or changes[0].t > after:
        start = stream.last_before(after)
        if start is not None:
            changes = [start] + changes
    out = []
    for i, frame in enumerate(changes):
        until = changes[i + 1].t if i + 1 < len(changes) else before
        if until - max(frame.t, after) >= hold:
            out.append(frame)
    return out


class EsbSync(Scenario):
    name = "esb_sync"
    seconds = 46                        # a link stall shows in the log up to 5.9 s late
    END = 42.0
    description = "0x06 / 0x4E / 0x18 / 0x4A 02 to the master only: what the slave shows (clock yes; mode, weather, text no)"
    SETTINGS_AT = 12.0
    TIME = 1762950896                   # 2025-11-12 12:34:56 local
    DON_AT = 16.0
    KEEPALIVE = (22.0, 32.0)
    TEXT_AT = 26.0
    TEXT = "Text sent to the master lens only."
    EXIT_AT = 33.0
    SYNC_AT = 37.0                      # 4A 02; bit 0 calls an unset DFU callback
    DATE = (28, 208, 110, 28)           # date row

    def build(self, tl):
        tl.at(self.DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl, heartbeat_seconds=0)
        for t in self.KEEPALIVE:
            tl.at(t, "both", phone.send(proto.device_info_get()))
        tl.at(self.SETTINGS_AT, "master", phone.send(proto.dashboard_pane_mode(0x05, 1, 0)))
        tl.at(self.SETTINGS_AT, "master", phone.send(proto.dashboard_time_weather(0x06, self.TIME, icon=0x10,
                                                                                   temperature=20)))
        for packet in proto.text_set(0x07, self.TEXT):
            tl.at(self.TEXT_AT, "master", phone.send(packet))
        tl.at(self.EXIT_AT, "master", phone.send(proto.bitmap_hide()))
        tl.at(self.SYNC_AT, "master", phone.send(b"\x4A\x02"))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        for lens in LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            link.check_paired(c, lens, after=link.ENABLE_AT)
            c.phone_lacks("disconnected", lens)
            c.phone_lacks("link dropped", lens)
        slave_tx = sorted({p.data[:1].hex().upper() for p in run.log.packets_of("slave", "tx")})
        c.equal(slave_tx, ["2C", "4D"], "commands the slave's phone sent", "slave")
        master_replies = [proto.normalise(p.data) for p in run.log.packets_of("master", "rx", self.SETTINGS_AT)
                          if p.data[0] in (0x06, 0x18, 0x4A, 0x4E)]
        c.ref_equal("replies_master", master_replies, lens="master")
        link.check_answered(c, "master", proto.text_set(0x07, self.TEXT)[0], b"\x4E\xC9\x07\x01\x00", self.TEXT_AT - 0.5,
                            within=1.0)
        link.check_answered(c, "master", b"\x4A\x02", b"\x4A\xC9", self.SYNC_AT - 0.5, within=1.0)

        dashboards = {}
        for lens in LENSES:
            frames = run.frames[lens]
            first = c.frame_settles(lens, lit_between(1000, 640 * 480), self.DON_AT, self.TEXT_AT, hold=1.0)
            if first is None:
                continue
            c.true(first.t < self.DON_AT + 8.0, "the dashboard came up %.2f s after don" % (first.t - self.DON_AT), lens)
            dashboards[lens] = frames.last_before(self.TEXT_AT - 0.2)
            c.ref_frame("dashboard_" + lens, dashboards[lens], lens=lens)
        if len(dashboards) == 2:
            date = [ppm.crop(dashboards[lens].pixels, *self.DATE) for lens in LENSES]
            c.true(date[0] == date[1] and ppm.lit(date[0]) > 0, "the date row differs between the lenses "
                   "(the slave has its own clock, not the master's)")
            c.ref_equal("same_dashboard_on_both", dashboards["master"].sha1 == dashboards["slave"].sha1)

        text = c.frame_settles("master", lit_between(100, 640 * 480), self.TEXT_AT, self.EXIT_AT, hold=1.0)
        if text is not None:
            c.true(text.t < self.TEXT_AT + 2.0, "the text came up %.2f s after 0x4E" % (text.t - self.TEXT_AT), "master")
            c.ref_frame("text_master", run.frames["master"].last_before(self.EXIT_AT - 0.2), lens="master")
        c.log_has("persist task [running]: 16", "master", after=self.TEXT_AT, before=self.TEXT_AT + 1.0)
        c.log_has("slave recv wrong up package", "slave", after=self.TEXT_AT, before=self.TEXT_AT + 2.0)
        if "slave" in dashboards:
            c.frame_holds("slave", same_as(dashboards["slave"], "the slave's dashboard"), self.TEXT_AT, self.EXIT_AT)

        for lens in LENSES:
            c.frame_appears(lens, lit_between(0, 0), self.EXIT_AT, self.EXIT_AT + 2.0)
            if lens in dashboards:
                back = c.frame_settles(lens, same_as(dashboards[lens], "the dashboard before the text"), self.EXIT_AT,
                                       self.SYNC_AT, hold=1.0)
                if back is not None:
                    c.true(back.t < self.EXIT_AT + 3.0, "the dashboard came back %.2f s after 0x18"
                           % (back.t - self.EXIT_AT), lens)

        c.log_has("loss package new_data_pkg->package_id 0", "slave", after=self.SYNC_AT, before=self.SYNC_AT + 1.0)
        if "slave" in dashboards:
            blank = c.frame_appears("slave", lit_between(0, 0), self.SYNC_AT, self.SYNC_AT + 1.0)
            if blank is not None:
                again = c.frame_settles("slave", same_as(dashboards["slave"], "the slave's dashboard"), blank.t,
                                        self.END, hold=1.0)
                if again is not None:
                    c.true(again.t < blank.t + 2.0, "the slave's dashboard was back %.2f s after its panel was cleared"
                           % (again.t - blank.t), "slave")
                    c.frame_holds("slave", same_as(dashboards["slave"], "the slave's dashboard"), again.t,
                                  self.END - 0.5)
        if "master" in dashboards:
            shown = {f.sha1 for f in settled_contents(run.frames["master"], self.SYNC_AT, self.END - 0.5)}
            c.equal(shown, {dashboards["master"].sha1}, "contents on the master's panel after 4A 02", "master")
        for lens in LENSES:
            c.log_lacks("sys reboot because", lens=lens)


class EsbReboot(Scenario):
    lens = None
    seconds = 50
    DON_AT = 8.0
    REBOOT_AT = 18.0
    AGAIN_AT = 19.0
    DON_AGAIN_AT = 28.0
    ASK_AT = (30.0, 40.0)
    KEEPALIVE = (22.0, 32.0, 42.0)

    @property
    def other(self):
        return "slave" if self.lens == "master" else "master"

    def build(self, tl):
        tl.at(self.DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl, heartbeat_seconds=0)
        for t in self.KEEPALIVE:
            tl.at(t, self.other, phone.send(proto.device_info_get()))
        tl.at(self.REBOOT_AT, self.lens, phone.send(proto.reboot()))
        tl.at(self.AGAIN_AT, self.lens, phone.send(proto.mtu_set()))
        tl.at(self.AGAIN_AT, self.lens, phone.send(proto.device_info_get()))
        tl.at(self.DON_AGAIN_AT, self.lens, imu.gesture("don"))
        for t in self.ASK_AT:
            tl.at(t, self.lens, phone.send(proto.device_info_get()))
        tl.at(self.seconds - 1.0, "both", display.frame_counter("frames_at_end"))

    def check(self, run):
        c = run.check
        lens, other = self.lens, self.other
        if not link.check_esb(c, before=self.REBOOT_AT):
            return {}
        c.boots(lens, 2)
        c.boots(other, 1)
        for each in LENSES:
            c.no_fatal(each)
            link.check_paired(c, each, after=link.ENABLE_AT)
        dashboards = {}
        for each in LENSES:
            first = c.frame_settles(each, lit_between(1000, 640 * 480), self.DON_AT, self.REBOOT_AT, hold=1.0)
            if first is not None:
                dashboards[each] = run.frames[each].last_before(self.REBOOT_AT - 0.1)
                c.ref_frame("dashboard_" + each, dashboards[each], lens=each)
        c.log_has("sys reboot because reboot cmd", lens, after=self.REBOOT_AT, before=self.REBOOT_AT + 1.0)
        banners = run.log.boots(lens)
        if len(banners) == 2:
            c.true(self.REBOOT_AT < banners[1].t < self.REBOOT_AT + 1.0, "second boot at %.2f s" % banners[1].t, lens)
        dropped = c.phone_has("link dropped: the lens was reset", lens, self.REBOOT_AT, self.REBOOT_AT + 1.5)
        if dropped is not None:
            connect = link.check_reconnected(c, lens, dropped.t, bonded=True)
            if connect is not None:
                link.check_answered(c, lens, proto.mtu_set(), b"\x4D\xC9", connect.t, within=link.PAIR_WITHIN)
                link.check_session(c, lens, connect.t)
        c.phone_lacks("disconnected", other)
        c.phone_lacks("link dropped", other)
        cleared = run.frames[lens].first(Pred(lambda f, s: f.n < 10 and f.lit == 0, "the boot's first frames"),
                                         self.REBOOT_AT, self.REBOOT_AT + 1.5)
        c.true(cleared is not None, "the rebooted lens did not clear its panel within 1.5 s", lens)
        return dashboards


class EsbRebootMaster(EsbReboot):
    """The ESB link may or may not come back after the reboot, depending on the seed; both outcomes
    are checked.
    """
    name = "esb_reboot_master"
    description = "#r reboots the master mid-session: reconnect; the ESB link comes back (dashboards back after don) or not"
    lens = "master"

    def check(self, run):
        c = run.check
        dashboards = super().check(run)
        if not dashboards:
            return
        c.frame_holds("master", lit_between(0, 0), self.REBOOT_AT + 1.0, self.DON_AGAIN_AT + 2.0)
        wake = c.log_has("IMU:wakeup:dashboard", "master", after=self.DON_AGAIN_AT + 1.0, before=self.DON_AGAIN_AT + 9.0)
        failed = run.log.findall(link.ESB_SYNC_FAILED, "master", "app", self.REBOOT_AT + 5.0)
        if failed:
            c.note("esb_reboot_master: the ESB link did not come back after the reboot (%d '%s' lines from %.1f s)"
                   % (len(failed), link.ESB_SYNC_FAILED, failed[0].t))
            c.true(failed[-1].t > self.seconds - 6.0, "the sync failures stopped at %.1f s: the link came back late"
                   % failed[-1].t, "master")
            c.frame_holds("master", lit_between(0, 0), self.REBOOT_AT + 1.0, self.seconds - 0.5)
            c.log_lacks("loss package", lens="slave", after=self.REBOOT_AT)
            if "slave" in dashboards:
                shown = {f.sha1 for f in settled_contents(run.frames["slave"], self.REBOOT_AT, self.seconds - 0.5)}
                c.equal(shown, {dashboards["slave"].sha1}, "contents on the slave's panel after the master's reboot",
                        "slave")
            return
        c.note("esb_reboot_master: the ESB link came back after the reboot")
        loss = c.log_has("loss package new_data_pkg->package_id 1 ", "slave", after=self.REBOOT_AT,
                         before=self.REBOOT_AT + 4.0)
        if loss is not None:
            c.log_has("dashboard:imu-trigger-off-imm", "slave", after=loss.t, before=loss.t + 1.0)
            dark = c.frame_settles("slave", lit_between(0, 0), loss.t, self.DON_AGAIN_AT, hold=1.0)
            if dark is not None:
                c.true(dark.t < loss.t + 1.0, "the slave's panel was dark only %.2f s after the loss" % (dark.t - loss.t),
                       "slave")
                c.frame_holds("slave", lit_between(0, 0), dark.t, self.DON_AGAIN_AT + 2.0)
        if wake is None:
            return
        c.log_has("IMU:wakeup:dashboard", "slave", after=wake.t - 1.0, before=wake.t + 1.0)
        for each in LENSES:
            if each in dashboards:
                back = c.frame_settles(each, same_as(dashboards[each], "the dashboard before the reboot"), wake.t,
                                       self.seconds, hold=1.0)
                if back is not None:
                    c.true(back.t < wake.t + 2.0, "the dashboard was back %.2f s after the wakeup"
                           % (back.t - wake.t), each)


class EsbRebootSlave(EsbReboot):
    """The rebooted slave returns to the dashboard state but its panel stays dark."""
    name = "esb_reboot_slave"
    description = "#r reboots the slave mid-session: reconnect; the slave's state goes back to the dashboard, its panel stays dark"
    lens = "slave"

    def check(self, run):
        c = run.check
        dashboards = super().check(run)
        if not dashboards:
            return
        failed = run.log.findall(link.ESB_SYNC_FAILED, "master", "app", self.REBOOT_AT + 5.0)
        if failed:
            c.note("esb_reboot_slave: %d '%s' lines from %.1f s" % (len(failed), link.ESB_SYNC_FAILED, failed[0].t))
        if "master" in dashboards:
            shown = {f.sha1 for f in settled_contents(run.frames["master"], self.REBOOT_AT, self.seconds - 0.5)}
            c.equal(shown, {dashboards["master"].sha1}, "contents on the master's panel after the slave's reboot",
                    "master")
        c.log_has("loss package", "slave", after=self.REBOOT_AT, before=self.REBOOT_AT + 3.0)
        wake = c.log_has("IMU:wakeup:dashboard", "slave", after=self.REBOOT_AT, before=self.REBOOT_AT + 4.0)
        if wake is not None:
            c.log_has("sync display resume", "slave", after=wake.t - 0.5, before=wake.t + 1.0)
            c.log_has("turn on -2v for panel.", "slave", after=wake.t - 1.0, before=wake.t + 1.0)
        c.frame_holds("slave", lit_between(0, 0), self.REBOOT_AT + 1.5, self.seconds - 0.5)
        counter = c.value("frames_at_end", "slave")
        c.true(counter is not None and counter < 20, "the slave's panel model counted %s frames since its reboot"
               % counter, "slave")


SCENARIOS = [EsbSync(), EsbRebootMaster(), EsbRebootSlave()]
