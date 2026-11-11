"""Fuel gauge, battery events, temperature and charging case. 0x2C reports the other lens's own level
whatever the level of the lens answering.
"""
import re

from g1reg import Scenario, imu, lit_between, link, monitor, nfc, phone, pmic, proto, query, \
    region_nonblank

LENSES = link.LENSES
MASTER, SLAVE = "master", "slave"
DON_AT = 8.0
GAUGE_V = re.compile(r"fuel_gauge_update\(\): V: (-?[\d.]+), I: (-?[\d.]+), T: (-?[\d.]+)")
GAUGE_SOC = re.compile(r"Original soc (-?[\d.]+), New Soc (-?[\d.]+)")
BATTERY_PERCENT = re.compile(r"EVENT_STATE_BATTERY_PERCENT (\d+)")
LOW_BATTERY_ICON = (176, 319, 16, 21)        # the dashboard's empty battery
DASHBOARD_LIT = lit_between(1000, 640 * 480)
DARK = lit_between(0, 0)
LEVEL = (0.342, 0.0, 0.940)
LOOK_UP = (0.988, 0.0, 0.156)
NPM = pmic.PERIPHERAL
# The model encodes a charge current against the charge current setting; the nPM1300 charger
# driver (calc_current()) reads it against 1.25 x the setting, so -40 mA on the model reads -0.049 A.
CHARGE_READ_SCALE = 1.25


def event_level(soc, soc_flag=False):
    if soc == 93:
        return 0x5F if soc_flag else 0x5E
    if soc == 94:
        return 0x61 if soc_flag else 0x60
    return {95: 0x62, 96: 0x63}.get(soc, 100 if soc > 96 else soc)


def reported_level(soc):
    """0x2C's battery byte for a gauge SoC: the F5 0A mapping of the whole percent (93..96 up)."""
    return event_level(min(int(soc), 100), 93.5 <= soc < 94.0 or 94.5 <= soc < 95.0)


def gauge(run, lens, after=None, before=None):
    """[(t, volts, amps, celsius, soc)]"""
    out, pending = [], None
    for line in run.log.lines_of(lens, "app", after, before):
        m = GAUGE_V.search(line.text)
        if m:
            pending = (line.t, float(m.group(1)), float(m.group(2)), float(m.group(3)))
        m = GAUGE_SOC.search(line.text)
        if m and pending is not None:
            out.append(pending + (float(m.group(1)),))
            pending = None
    return out


def last_tick(ticks, t):
    before = [k for k in ticks if k[0] <= t]
    return before[-1] if before else None


def events_of(run, lens, name, after=None, before=None):
    return [(t, arg) for t, n, arg in proto.events(run.log.packets_of(lens, "rx", after, before)) if n == name]


def common(c, run, lenses=LENSES):
    for lens in lenses:
        c.boots(lens, 1)
        c.no_fatal(lens)
    return {lens: link.check_session(c, lens, link.ENABLE_AT) for lens in lenses}


class Sweep(Scenario):
    name = "hw_battery_sweep"
    seconds = 55
    description = "master 4200 -> 3400 mV (slave 3900): gauge lines, F5 0A, 0x2C (both lenses), #v, current +/-"
    frames = False

    SLAVE_MV = 3900
    STEPS = [(18.0 + 3.0 * i, mv) for i, mv in enumerate(range(4200, 3399, -100))]
    ASK_OFFSET = 2.5
    DISCHARGE_AT, DISCHARGE_ASK_AT = 46.0, 48.5
    CHARGE_AT, CHARGE_ASK_AT = 50.0, 52.5

    def build(self, tl):
        tl.execute(SLAVE, pmic.set("BatteryVoltageMilliVolts", self.SLAVE_MV))
        link.bring_up(tl)
        for t, mv in self.STEPS:
            tl.at(t, MASTER, pmic.set("BatteryVoltageMilliVolts", mv))
            tl.at(t + self.ASK_OFFSET, MASTER, phone.send(proto.device_info_get()))
            tl.at(t + self.ASK_OFFSET, MASTER, phone.send(proto.battery_line()))
        tl.at(self.STEPS[0][0] + self.ASK_OFFSET, SLAVE, phone.send(proto.device_info_get()))
        tl.at(self.DISCHARGE_AT, MASTER, pmic.set("BatteryCurrentMilliAmps", 50))
        tl.at(self.DISCHARGE_ASK_AT, MASTER, phone.send(proto.device_info_get()))
        tl.at(self.DISCHARGE_ASK_AT, MASTER, phone.send(proto.battery_line()))
        tl.at(self.CHARGE_AT, MASTER, pmic.set("BatteryCurrentMilliAmps", -40))
        tl.at(self.CHARGE_ASK_AT, MASTER, phone.send(proto.device_info_get()))
        tl.at(self.CHARGE_ASK_AT, MASTER, phone.send(proto.battery_line()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        common(c, run)
        ticks = gauge(run, MASTER)
        if not c.true(ticks, "no fuel-gauge lines from the master", MASTER):
            return
        first = self.STEPS[0][0]

        start = last_tick(ticks, first)
        c.true(start and start[4] >= 100, "master SoC before the sweep: %s" % (start,), MASTER)
        slave = last_tick(gauge(run, SLAVE), first)
        if c.true(slave is not None, "no fuel-gauge lines from the slave", SLAVE):
            c.ref_close("slave_soc", slave[4], abs_tol=1.0, lens=SLAVE, message="slave SoC at 3900 mV")

        # The SoC only goes down, gradually.
        socs = []
        for i, (t, mv) in enumerate(self.STEPS):
            end = self.STEPS[i + 1][0] if i + 1 < len(self.STEPS) else self.DISCHARGE_AT
            step = [k for k in ticks if t < k[0] <= end]
            if not c.true(step, "no gauge tick between %.1f and %.1f s" % (t, end), MASTER):
                continue
            c.true(abs(step[-1][1] * 1000 - mv) <= 10, "gauge voltage %.3f V for the %d mV step" % (step[-1][1], mv),
                   MASTER, (t, end))
            socs.append(round(step[-1][4], 1))
        for a, b in zip(ticks, ticks[1:]):
            if a[0] >= first and b[4] > a[4] + 0.01 and b[0] < self.DISCHARGE_AT:
                c.fail("SoC went up from %.2f to %.2f at %.2f s during the sweep" % (a[4], b[4], b[0]), MASTER)
                break
        c.ref_equal("soc_per_step_count", len(socs), MASTER)
        self.ref_socs(c, socs)

        lines = run.log.findall(BATTERY_PERCENT, MASTER, "app", first)
        events = events_of(run, MASTER, "battery", first)
        c.true(len(lines) >= 10, "only %d battery-percent events during the sweep" % len(lines), MASTER)
        for line in lines:
            soc = int(BATTERY_PERCENT.search(line.text).group(1))
            match = [e for e in events if line.t <= e[0] <= line.t + 1.0]
            if not c.true(match, "no F5 0A within 1 s of %r" % line.text, MASTER, (line.t, line.t + 1.0)):
                continue
            if soc not in (93, 94):          # 93/94 depend on battery_soc_flag
                c.equal(match[0][1], event_level(soc), "F5 0A argument for battery %d" % soc, MASTER)

        for t, mv in self.STEPS:
            ask = t + self.ASK_OFFSET
            _, info = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", ask, 1.5)
            _, text = link.check_answered(c, MASTER, proto.battery_line(), b"B:", ask, 1.5)
            # the reply may lag a gauge tick
            recent = [k for k in ticks if k[0] <= info.t][-2:] if info else []
            if info is None or text is None or not recent:
                continue
            d = proto.decode(info.data)
            c.true(any(d["battery_left"] == reported_level(k[4]) for k in recent),
                   "0x2C battery %d, gauge %s %%" % (d["battery_left"], [k[4] for k in recent]), MASTER,
                   (ask, ask + 1.5))
            c.true(any(d["voltage"] == int(k[1] * 100 - 200) & 0xFF for k in recent),
                   "0x2C voltage byte %d, gauge %s V" % (d["voltage"], [k[1] for k in recent]), MASTER,
                   (ask, ask + 1.5))
            # #v prints the whole percent, not 0x2C's mapped level
            expected = ["B:%d, V:%d, A:%d, T:%d" % (min(int(k[4]), 100), d["voltage"] + 200, d["current"] - 128,
                                                    d["temperature"]) for k in recent]
            c.true(proto.decode(text.data).text in expected, "#v reply after the %d mV step: %r, expected one of %s"
                   % (mv, proto.decode(text.data).text, expected), MASTER, (ask, ask + 1.5))
        _, early = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", link.ENABLE_AT, 2.0)
        _, late = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", self.STEPS[-1][0], 3.0)
        if early and late and slave:
            c.equal((proto.decode(early.data)["battery_left"], proto.decode(early.data)["battery_right"]),
                    (100, reported_level(slave[4])), "master 0x2C at full battery: own, slave", MASTER)
            c.equal(proto.decode(late.data)["battery_right"], reported_level(slave[4]),
                    "master 0x2C slave battery at the end of the sweep", MASTER)
        _, info = link.check_answered(c, SLAVE, proto.device_info_get(), b"\x2C\x66", first + self.ASK_OFFSET, 1.5)
        if info and slave:
            c.equal(proto.decode(info.data)["battery_left"], reported_level(slave[4]), "slave 0x2C own battery", SLAVE)

        # positive = discharging (model sign); a charge current reads CHARGE_READ_SCALE x the model's
        for at, ma in ((self.DISCHARGE_ASK_AT, 50), (self.CHARGE_ASK_AT, -40)):
            _, info = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", at, 1.5)
            _, text = link.check_answered(c, MASTER, proto.battery_line(), b"B:", at, 1.5)
            if info is not None:
                c.ref_equal("current_byte_%d" % ma, proto.decode(info.data)["current"], MASTER)
            if text is not None:
                c.ref_equal("battery_line_current_%d" % ma, re.sub(r"B:\d+, V:\d+", "B:.., V:..",
                                                                     proto.decode(text.data).text), MASTER)
            tick = last_tick(ticks, at)
            if tick:
                read = ma * CHARGE_READ_SCALE if ma < 0 else ma
                c.true(abs(abs(tick[2] * 1000) - abs(read)) <= 2, "gauge current %.3f A for %d mA on the model"
                       " (reads %.0f mA)" % (tick[2], ma, read), MASTER)
                c.ref_equal("gauge_current_sign_%d" % ma, 1 if tick[2] > 0 else -1 if tick[2] < 0 else 0, MASTER)

    @staticmethod
    def ref_socs(c, socs):
        try:
            reference = c.run.ref.get("soc_per_step")
        except Exception:
            reference = None
        if c.run.ref.recording or reference is None:
            c.ref_equal("soc_per_step", socs, MASTER)
            return
        c.checks += 1
        if len(reference) != len(socs) or any(abs(a - b) > 6.0 for a, b in zip(socs, reference)):
            c.fail("SoC at the end of each step %s, reference %s (tolerance 6 %%)" % (socs, reference), MASTER)


class Low(Scenario):
    """The gauge moves ~1.5 %/s: start low instead of sweeping."""
    name = "hw_battery_low"
    seconds = 22
    description = "master boots at 3500 mV (SoC <= 20 %): the dashboard shows the low-battery icon on both lenses"

    MASTER_MV = 3500

    def build(self, tl):
        tl.execute(MASTER, pmic.set("BatteryVoltageMilliVolts", self.MASTER_MV))
        tl.at(DON_AT, "both", imu.gesture("don"))

    def check(self, run):
        c = run.check
        for lens in LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
        ticks = gauge(run, MASTER)
        if c.true(ticks, "no fuel-gauge lines from the master", MASTER):
            soc = ticks[-1][4]
            c.true(soc <= 20, "master SoC %.2f at %d mV, expected <= 20 %%" % (soc, self.MASTER_MV), MASTER)
            c.ref_close("master_soc", soc, abs_tol=1.0, lens=MASTER)
        icon = region_nonblank(*LOW_BATTERY_ICON)
        for lens in LENSES:
            first = c.frame_appears(lens, DASHBOARD_LIT, DON_AT, DON_AT + 8.0)
            if first is None:
                continue
            shown = run.frames[lens].last_before(self.seconds - 0.5)
            c.true(icon(shown), "%s is false for the dashboard at the end: %s" % (icon, shown.describe()), lens)
            c.ref_close("lit_" + lens, shown.lit, rel=0.05, lens=lens, message="lit pixels of the dashboard")
            c.ref_frame("low_battery_icon_" + lens, shown, lens=lens, region=LOW_BATTERY_ICON)


class Stuck(Scenario):
    """Stuck = SoC bit-for-bit unchanged for 120 s. The slave, as a master reboot breaks ESB sync.
    The gauge's SoC still moves in its last bits (below the log's 0.01 %) over its first SETTLE_TICKS
    ticks, so the 120 s count from the last of them.
    """
    name = "hw_battery_stuck"
    seconds = 175
    description = "SoC 1.57 % that never changes (slave): PMIC watchdog reboot ~150 s; the master at 100 % runs on"
    frames = False

    STUCK, FULL = SLAVE, MASTER
    STUCK_MV = 3400
    SETTLE_TICKS = 4
    QUERY_AT = 174.0

    def build(self, tl):
        tl.execute(self.STUCK, pmic.set("BatteryVoltageMilliVolts", self.STUCK_MV))
        tl.at(self.QUERY_AT, "both", query(NPM + " WatchdogResetCount", "wdt_resets"))

    def check(self, run):
        c = run.check
        stuck, full = self.STUCK, self.FULL
        c.boots(full, 1)
        c.no_fatal(full)
        c.equal(c.value("wdt_resets", full), 0, "PMIC watchdog resets", full)
        # the gauge caps the SoC at 100; at 100 the firmware never takes it as stuck
        socs = sorted({k[4] for k in gauge(run, full)})
        c.equal(socs, [100.0], "SoC values at 4500 mV", full)
        c.boots(stuck, 2)
        banners = run.log.boots(stuck)
        ticks = gauge(run, stuck)
        if not c.true(ticks, "no fuel-gauge lines", stuck):
            return
        reboot = banners[1].t if len(banners) == 2 else None
        before = [k for k in ticks if reboot is None or k[0] < reboot]
        values = sorted({k[4] for k in before})
        c.true(len(values) == 1 and values[0] < 100, "SoC values before the reboot: %s" % values, stuck)
        c.ref_close("stuck_soc", values[0], abs_tol=0.5, lens=stuck)
        # the unfed PMIC watchdog (30 s) resets
        c.equal(c.value("wdt_resets", stuck), 1, "PMIC watchdog resets", stuck)
        if reboot is not None:
            stuck_at = before[min(self.SETTLE_TICKS, len(before)) - 1][0] + 120.0
            c.true(stuck_at < reboot <= stuck_at + 32.0, "reboot at %.1f s, the gauge stuck from %.1f s"
                   % (reboot, stuck_at), stuck)
            c.ref_close("reboot_at", round(reboot, 1), abs_tol=5.0, lens=stuck, message="reboot time")
            c.no_fatal(stuck, before=reboot)
            pmic_lines = [m for m in run.log.model_lines(lens=stuck, peripheral="npm1300") if "G1PMICRESET" in m.text]
            c.true(pmic_lines, "no G1PMICRESET line from the nPM1300 model", stuck)
            after = [k for k in ticks if k[0] > reboot]
            c.true(after and all(k[4] == values[0] for k in after), "after the reboot: %s" % after[:3], stuck)


class Temperature(Scenario):
    name = "hw_battery_temp"
    seconds = 48
    description = "65 C on the master: Abnormal temperature, F5 04, both dark, silent mode; 25 C + 0x03 0A recovers"

    HOT_AT = 20.0
    ASK_HOT_AT = 22.5
    COOL_AT = 24.0
    DOWN1_AT, UP1_AT = 26.0, 29.0
    ASK_COOL_AT = 32.0
    SILENT_OFF_AT = 34.0
    DOWN2_AT, UP2_AT = 37.0, 40.0
    ASK_END_AT = 45.0

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        link.bring_up(tl)
        tl.at(self.HOT_AT, MASTER, pmic.set("BatteryTemperatureCelsius", 65))
        tl.at(self.ASK_HOT_AT, "both", phone.send(proto.silent_mode_get()))
        tl.at(self.ASK_HOT_AT, MASTER, phone.send(proto.device_info_get()))
        tl.at(self.ASK_HOT_AT, MASTER, phone.send(proto.battery_line()))
        tl.at(self.COOL_AT, MASTER, pmic.set("BatteryTemperatureCelsius", 25))
        tl.at(self.DOWN1_AT, "both", imu.set(*LEVEL))
        tl.at(self.UP1_AT, "both", imu.set(*LOOK_UP))
        tl.at(self.ASK_COOL_AT, "both", phone.send(proto.silent_mode_get()))
        tl.at(self.SILENT_OFF_AT, "both", phone.send(proto.silent_mode_set(False)))
        tl.at(self.DOWN2_AT, "both", imu.set(*LEVEL))
        tl.at(self.UP2_AT, "both", imu.set(*LOOK_UP))
        tl.at(self.ASK_END_AT, "both", phone.send(proto.silent_mode_get()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        common(c, run)
        hot = self.HOT_AT
        for lens in LENSES:
            c.frame_appears(lens, DASHBOARD_LIT, DON_AT, hot)
        ticks = gauge(run, MASTER)
        tick = next((k for k in ticks if k[0] > hot), None)
        if c.true(tick is not None, "no gauge tick after %.0f s" % hot, MASTER):
            c.true(abs(tick[3] - 65.0) <= 0.5, "gauge temperature %.2f after BatteryTemperatureCelsius 65" % tick[3],
                   MASTER)
        line = c.log_has("Abnormal temperature", MASTER, after=hot, before=hot + 3.0)
        c.equal(len(run.log.findall("Abnormal temperature", MASTER)), 1, "Abnormal temperature lines", MASTER)
        c.log_lacks("Abnormal temperature", lens=SLAVE)
        if line is not None:
            ev = c.packet(MASTER, "rx", b"\xF5\x04", line.t - 1.0, line.t + 1.5)
            if ev:
                c.ref_equal("event_hot", proto.normalise(ev.data), MASTER)
            for lens in LENSES:
                dark = c.frame_appears(lens, DARK, hot, line.t + 3.0)
                if dark is not None:
                    c.frame_holds(lens, DARK, dark.t, self.SILENT_OFF_AT)
        for lens in LENSES:
            _, rx = link.check_answered(c, lens, proto.silent_mode_get(), b"\x2B", self.ASK_HOT_AT, 1.5)
            if rx:
                c.equal(proto.decode(rx.data)["mode"], 0x0C, "0x2B while hot (silent mode on)", lens)
            _, rx = link.check_answered(c, lens, proto.silent_mode_get(), b"\x2B", self.ASK_COOL_AT, 1.5)
            if rx:
                c.equal(proto.decode(rx.data)["mode"], 0x0C, "0x2B after cooling down", lens)
            _, ack = link.check_answered(c, lens, proto.silent_mode_set(False), b"\x03", self.SILENT_OFF_AT, 1.5)
            if ack:
                c.equal(proto.decode(ack.data)["status"], "ok", "0x03 0A reply", lens)
            _, rx = link.check_answered(c, lens, proto.silent_mode_get(), b"\x2B", self.ASK_END_AT, 1.5)
            if rx:
                c.equal(proto.decode(rx.data)["mode"], 0x0A, "0x2B after 0x03 0A", lens)
        _, info = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", self.ASK_HOT_AT, 1.5)
        if info:
            c.equal(proto.decode(info.data)["temperature"], 65, "0x2C temperature byte while hot", MASTER)
        _, text = link.check_answered(c, MASTER, proto.battery_line(), b"B:", self.ASK_HOT_AT, 1.5)
        if text:
            c.true(proto.decode(text.data).text.endswith("T:65"), "#v while hot: %r" % proto.decode(text.data).text,
                   MASTER)
        c.log_lacks(re.compile("look up#+"), lens=MASTER, after=hot + 1.0, before=self.SILENT_OFF_AT)
        for lens in LENSES:
            picture = c.frame_appears(lens, lit_between(100, 1000), self.SILENT_OFF_AT, self.SILENT_OFF_AT + 2.0)
            if picture is not None:
                shown = run.frames[lens].last_before(picture.t + 0.4)
                c.ref_close("silent_off_picture_lit_" + lens, shown.lit, rel=0.05, lens=lens,
                            message="lit pixels of the picture after 0x03 0A")
            c.frame_appears(lens, DASHBOARD_LIT, self.SILENT_OFF_AT, self.DOWN2_AT)
        c.log_has("look up####", MASTER, after=self.UP2_AT, before=self.UP2_AT + 2.0)
        c.packet(MASTER, "rx", b"\xF5\x02", self.UP2_AT, self.UP2_AT + 2.5)
        for lens in LENSES:
            c.frame_appears(lens, DASHBOARD_LIT, self.UP2_AT, self.UP2_AT + 6.0)
            names = [n for _, n, _ in proto.events(run.log.packets_of(lens, "rx", hot, self.seconds))
                     if n not in ("battery", "charging", "worn", "paired")]     # session events come late in some runs
            c.ref_equal("events_" + lens, names, lens)


class Case(Scenario):
    name = "hw_battery_case"
    seconds = 57
    description = "NFC case with pt command 0x13: isInbox/isInCharge, F5 08/0B/09/0E/0F, mailbox reply, VBUS charge"
    frames = False

    MV = 3900                          # 53 %: below full, so the case charges
    FIELD_UV = 600000                  # nfc_field_mv 6000: field present
    CASE_AT = 24.0
    MESSAGES = ([(26.0 + 1.5 * i, 0x80 | 55, 0x07) for i in range(5)]       # lid open, case charging, 55 %
                + [(33.5 + 1.5 * i, 55, 0x06) for i in range(4)]            # lid closed, case not charging
                + [(39.5 + 1.5 * i, 55, 0x07) for i in range(2)])           # lid open again
    REPLY_AT = (26.5, 35.5)
    ASK_IN_AT = 31.0
    AWAY_AT = 42.5
    ASK_OUT_AT = 53.0
    CHARGER_AT = (23.0, 31.5, 52.0)

    @staticmethod
    def message(level_flags, lid):
        body = bytes((0x13, 0x01, 0x02, 0x02, level_flags, lid))
        return body + bytes((sum(body) & 0xFF,))

    def build(self, tl):
        tl.execute("both", pmic.set("BatteryVoltageMilliVolts", self.MV))
        link.bring_up(tl)
        for i, t in enumerate(self.CHARGER_AT):
            tl.at(t, MASTER, query(NPM + " ChargingEnabled", "charging_enabled%d" % i))
            tl.at(t, MASTER, query(NPM + " ChargerStatus", "charger_status%d" % i))
        tl.at(self.CASE_AT, MASTER, nfc.enable_mailbox())
        tl.at(self.CASE_AT, MASTER, monitor("sysbus.saadc SetAnalogInput 3 %d" % self.FIELD_UV))
        tl.at(self.CASE_AT, MASTER, nfc.field(True))
        tl.at(self.CASE_AT, MASTER, pmic.set("VbusConnected", True))
        tl.at(self.CASE_AT, MASTER, pmic.set("BatteryCurrentMilliAmps", -40))
        for t, level, lid in self.MESSAGES:
            tl.at(t, MASTER, nfc.mailbox(self.message(level, lid)))
        for i, t in enumerate(self.REPLY_AT):
            tl.at(t, MASTER, query(nfc.PERIPHERAL + " RfReadMailboxMessage", "reply%d" % i))
        tl.at(self.ASK_IN_AT, MASTER, phone.send(proto.device_info_get()))
        tl.at(self.ASK_IN_AT, MASTER, phone.send(proto.battery_line()))
        tl.at(self.AWAY_AT, MASTER, nfc.field(False))
        tl.at(self.AWAY_AT, MASTER, monitor("sysbus.saadc SetAnalogInput 3 0"))
        tl.at(self.AWAY_AT, MASTER, pmic.set("VbusConnected", False))
        tl.at(self.AWAY_AT, MASTER, pmic.set("BatteryCurrentMilliAmps", 0))
        tl.at(self.ASK_OUT_AT, MASTER, phone.send(proto.device_info_get()))
        tl.at(self.ASK_OUT_AT, MASTER, phone.send(proto.battery_line()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        common(c, run)
        first, lid_closed, lid_open = self.MESSAGES[0][0], self.MESSAGES[5][0], self.MESSAGES[9][0]
        last = self.MESSAGES[-1][0]
        c.log_lacks("isInbox is 1", lens=MASTER, before=first)
        c.log_lacks("isInbox", lens=SLAVE)
        inbox = c.log_has("isInbox is 1", MASTER, after=first, before=first + 2.0)
        charge = c.log_has("isInCharge is 1", MASTER, after=first, before=first + 6.0)
        c.log_has("EVENT_PUT_IN_GLASS_BOX_OPEN", MASTER, after=first, before=first + 6.0)
        c.packet(MASTER, "rx", b"\xF5\x08", first, first + 6.0)
        c.log_has("EVENT_STATE_CHARGING 1", MASTER, after=first, before=first + 8.0)
        c.packet(MASTER, "rx", b"\xF5\x09", first, first + 8.0)
        c.log_has("EVENT_GLASS_BOX_STATUS 1", MASTER, after=first, before=lid_closed)
        status = c.packet(MASTER, "rx", b"\xF5\x0E", first, lid_closed)
        if status:
            c.equal(status.data[2], 1, "F5 0E argument (case charging flag)", MASTER)
        c.log_has("EVENT_GLASS_BOX_SOC 55", MASTER, after=first, before=lid_closed)
        soc = c.packet(MASTER, "rx", b"\xF5\x0F", first, lid_closed)
        if soc:
            c.equal(soc.data[2], 55, "F5 0F argument (case battery)", MASTER)
        c.log_has("isLidCLose is 1", MASTER, after=lid_closed, before=lid_closed + 2.0)
        c.log_has("EVENT_PUT_IN_GLASS_BOX_CLOSE", MASTER, after=lid_closed, before=lid_closed + 3.0)
        c.packet(MASTER, "rx", b"\xF5\x0B", lid_closed, lid_closed + 3.0)
        c.log_has("EVENT_GLASS_BOX_STATUS 0", MASTER, after=lid_closed, before=lid_open + 2.0)
        c.log_has("isLidCLose is 0", MASTER, after=lid_open, before=lid_open + 2.0)
        c.log_has("EVENT_PUT_IN_GLASS_BOX_OPEN", MASTER, after=lid_open, before=lid_open + 3.0)
        out = c.log_has("isInbox is 0", MASTER, after=last, before=last + 8.0)
        if out is not None:
            c.ref_close("left_case_after_last_message", round(out.t - last, 1), abs_tol=2.0, lens=MASTER)
            c.log_has("EVENT_ENTER_WARED", MASTER, after=out.t, before=out.t + 3.0)
            c.packet(MASTER, "rx", b"\xF5\x06", out.t, out.t + 3.0)
            c.log_has("EVENT_STATE_CHARGING 0", MASTER, after=out.t, before=out.t + 5.0)
        if inbox is not None:
            names = [n for _, n, _ in proto.events(run.log.packets_of(MASTER, "rx", inbox.t, self.seconds))
                     if n not in ("battery", "paired")]
            c.ref_equal("case_events", names, MASTER)
        c.equal([n for _, n, _ in proto.events(run.log.packets_of(SLAVE, "rx", first, self.seconds))
                 if n not in ("battery",)], [], "events of the slave while the master is in the case", SLAVE)
        # 13 01 02 06 <state> <field mV> <soc> <charging> <mA> <sum>
        for i in range(len(self.REPLY_AT)):
            reply = (run.query("reply%d" % i, MASTER) or "").strip()
            c.true(reply, "no reply in the mailbox at %.1f s" % self.REPLY_AT[i], MASTER)
            c.ref_equal("mailbox_reply%d" % i, reply, MASTER)
        reply = (run.query("reply0", MASTER) or "").strip().split("-")
        if c.true(len(reply) == 11, "mailbox reply to 0x13: %r" % reply, MASTER):
            c.equal(reply[:9], ["13", "01", "02", "06", "00", "17", "70", "35", "01"],
                    "mailbox reply to 0x13 (header, state 0, field 6000 mV, soc 53, charging)", MASTER)
            c.true(abs(int(reply[9], 16) - 40 * CHARGE_READ_SCALE) <= 2,
                   "charge current in the mailbox reply: %s, expected %.0f mA" % (reply[9], 40 * CHARGE_READ_SCALE),
                   MASTER)
            c.equal(int(reply[10], 16), sum(int(b, 16) for b in reply[:10]) & 0xFF, "mailbox reply checksum", MASTER)
        state = [(c.value("charging_enabled%d" % i, MASTER), c.value("charger_status%d" % i, MASTER))
                 for i in range(len(self.CHARGER_AT))]
        c.ref_equal("charger_model", state, MASTER, message="nPM1300 ChargingEnabled, ChargerStatus at %s s"
                    % (self.CHARGER_AT,))
        ticks = gauge(run, MASTER)
        tick = last_tick(ticks, self.ASK_IN_AT)
        if tick:
            c.true(abs(tick[2] * 1000 + 40 * CHARGE_READ_SCALE) <= 2, "gauge current in the case %.3f A, expected %.3f"
                   % (tick[2], -0.040 * CHARGE_READ_SCALE), MASTER)
        for at, tag in ((self.ASK_IN_AT, "in_case"), (self.ASK_OUT_AT, "out_of_case")):
            _, info = link.check_answered(c, MASTER, proto.device_info_get(), b"\x2C\x66", at, 1.5)
            if info:
                c.ref_equal("device_info_" + tag, proto.normalise(info.data, keep=(proto.BATTERY,)), MASTER)
            _, text = link.check_answered(c, MASTER, proto.battery_line(), b"B:", at, 1.5)
            if text:
                c.ref_equal("battery_line_" + tag, proto.decode(text.data).text, MASTER)


SCENARIOS = [Sweep(), Low(), Stuck(), Temperature(), Case()]
