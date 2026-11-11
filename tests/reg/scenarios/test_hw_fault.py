"""Faulty peripherals (NAK or wrong chip id): error lines, degradation or reboot. Faults precede
boot
unless the name ends in _mid.
"""
import re

from g1reg import Scenario, display, imu, lit_between, monitor, pmic, query, region_blank, region_nonblank, touch

LENSES = ("master", "slave")
OTHER = {"master": "slave", "slave": "master"}

DON_AT = 8.0
DASHBOARD_BY = 16.0
TAPS = (15.0, 16.5)
SECONDS = 19.0
BOOT_DONE = 5.0

LIGHT = "sysbus.twim1.opt3001"
NFC = "sysbus.twim1.st25dv"

MODEL_QUERIES = {
    "touch": (touch.PERIPHERAL, ("ConfigWriteCount", "CommitWritten", "MagicWritten", "EventsArmed",
                                 "PressesDelivered")),
    "imu": (imu.PERIPHERAL, ("AccelerometerEnabled",)),
    "pmic": (pmic.PERIPHERAL, ("WatchdogResetCount",)),
}

# Drawn when the fuel gauge cannot be read.
LOW_BATTERY_ICON = (176, 319, 16, 21)

# Zephyr's TWIM driver does not log an address NACK; the simulator's TWIM model does (a model line,
# without a time).
TWIM_NAK = "Device at address 0x%02X has FaultNak set"
ADDRESS = {LIGHT: 0x45, imu.PERIPHERAL: 0x6B, touch.PERIPHERAL: 0x12, pmic.PERIPHERAL: 0x6B}
# Zephyr's LSM6DSO driver initialises the chip at boot; it logs these at info level (its error
# lines are debug level and not built in). Deferred: they come about 1 s after boot.
IMU_INIT = "LSM6DSO: Initialize device"
IMU_CHIP_ID = "LSM6DSO: chip id 0x"
IMU_CHIP_ID_OK = IMU_CHIP_ID + "6c"
SINGLE_CLICK = "#############################single click"


class HwFault(Scenario):
    """fault_at None = before boot; subclasses give action() and expect()."""

    lens = "master"
    fault_at = None
    seconds = SECONDS
    taps = TAPS
    frames = True

    def __init__(self, name, description, **attributes):
        for key, value in attributes.items():
            if not hasattr(self, key):
                raise AttributeError(key)
            setattr(self, key, value)
        super().__init__(name=name, description=description)

    def action(self):
        raise NotImplementedError

    def build(self, tl):
        if self.fault_at is None:
            tl.execute(self.lens, self.action())
        else:
            tl.at(self.fault_at, self.lens, self.action())
        tl.at(DON_AT, "both", imu.gesture("don"))
        for t in self.taps:
            tl.at(t, "both", touch.tap())
        for device, (peripheral, props) in MODEL_QUERIES.items():
            for prop in props:
                tl.at(self.seconds - 0.5, "both", query("%s %s" % (peripheral, prop), "%s.%s" % (device, prop)))

    def check(self, run):
        c = run.check
        self.expect(c, run, self.lens)
        other = OTHER[self.lens]
        self.keeps_working(c, run, other)
        for lens in LENSES:
            c.ref_equal("models_" + lens, self.models(c, lens), lens=lens, message="model state at the end")

    def expect(self, c, run, lens):
        raise NotImplementedError

    def keeps_working(self, c, run, lens):
        c.boots(lens, 1)
        c.no_fatal(lens)
        self.check_dashboard(c, run, lens, True)
        self.check_clicks(c, run, lens, True)

    def check_dashboard(self, c, run, lens, present, after=DON_AT):
        end = self.seconds - 0.5
        if not present:
            c.log_lacks("IMU:wakeup:dashboard", lens=lens, after=after)
            ok, offender = run.frames[lens].holds(lit_between(0, 0), after, end)
            c.true(ok, "the panel shows something after %.1f s although the dashboard should not come up: %s"
                   % (after, offender.describe() if offender else "nothing on the panel"), lens, (after, end))
            return None
        first = c.frame_appears(lens, lit_between(1, 640 * 480), after=after, before=DASHBOARD_BY)
        if first is None:
            return None
        shown = run.frames[lens].last_before(end)
        c.true(shown.lit >= 1000, "the frame shown at the end has only %d lit pixels: %s"
               % (shown.lit, shown.describe()), lens)
        c.ref_close("lit_" + lens, shown.lit, rel=0.05, lens=lens, message="lit pixels of the dashboard")
        return shown

    def check_clicks(self, c, run, lens, present, after=None):
        after = self.taps[0] if after is None else after
        if present:
            c.log_has(SINGLE_CLICK, lens, after=after, before=self.seconds)
        else:
            c.log_lacks(SINGLE_CLICK, lens=lens, after=after)

    @staticmethod
    def models(c, lens):
        out = {}
        for device, (_, props) in MODEL_QUERIES.items():
            for prop in props:
                out["%s.%s" % (device, prop)] = c.value("%s.%s" % (device, prop), lens)
        return out

    @staticmethod
    def count(run, pattern, lens, after=None, before=None):
        return len(run.log.findall(pattern, lens, "app", after, before))

    @staticmethod
    def nacked(c, run, lens, peripheral):
        bus, address = peripheral.split(".")[1], ADDRESS[peripheral]
        c.true(run.log.model_lines(TWIM_NAK % address, lens, bus),
               "the %s model NACKed no transfer to 0x%02X" % (bus, address), lens)


class LightFault(HwFault):
    kind = "FaultWrongId"

    def action(self):
        return monitor("%s %s true" % (LIGHT, self.kind))

    def expect(self, c, run, lens):
        c.boots(lens, 1)
        c.no_fatal(lens)
        if self.fault_at is None:
            if self.kind == "FaultWrongId":
                c.log_has("opt3001: Bad manufacturer id 0xffff", lens, before=BOOT_DONE)     # Zephyr's driver
                c.log_has("opt3007 Bad manufacturer id 0xffff", lens, before=BOOT_DONE)
                c.log_has("[opt3007 init] fail: 0xffffff7a", lens, before=BOOT_DONE)          # -ENOTSUP
                marker = "opt3007 Bad manufacturer id 0xffff"
            else:
                self.nacked(c, run, lens, LIGHT)
                c.log_has("ERR: opt3007 i2c read addr=0x45", lens, before=BOOT_DONE)
                c.log_has("opt3007 mfg id=0x0, err", lens, before=BOOT_DONE)
                c.log_has("[opt3007 init] fail: 0xfffffffb", lens, before=BOOT_DONE)          # -EIO
                marker = "opt3007 mfg id=0x0, err"
            c.log_lacks("opt3007_chip_init(): dev_id=", lens=lens)
        else:
            c.log_has("opt3007_chip_init(): mfg_id=0x5449", lens, before=BOOT_DONE)
            c.log_lacks("[opt3007 init] fail", lens=lens)
            c.log_lacks("opt3007 mfg id=0x0, err", lens=lens, before=self.fault_at)
            marker = "opt3007 mfg id=0x0, err"
        # Retried at each panel power-up.
        c.log_has(marker, lens, after=DON_AT, before=DASHBOARD_BY)
        c.ref_equal("init_failures_" + lens, self.count(run, marker, lens), lens=lens,
                    message="number of failed opt3007 inits")
        self.check_dashboard(c, run, lens, True)
        self.check_clicks(c, run, lens, True)


class ImuFault(HwFault):
    kind = "FaultWrongId"

    def action(self):
        return monitor("%s %s true" % (imu.PERIPHERAL, self.kind))

    def expect(self, c, run, lens):
        c.boots(lens, 1)
        c.no_fatal(lens)
        other = OTHER[lens]
        if self.fault_at is not None:
            return self.expect_mid(c, run, lens)
        # The driver's init fails: it rejects the id, or stops at its first access, before the id.
        if self.kind == "FaultWrongId":
            c.log_has(IMU_CHIP_ID + "ff", lens, before=BOOT_DONE)
        else:
            c.log_has(IMU_INIT, lens, before=BOOT_DONE)
            c.log_lacks(IMU_CHIP_ID, lens=lens)
            self.nacked(c, run, lens, imu.PERIPHERAL)
        c.log_has(IMU_CHIP_ID_OK, other, before=BOOT_DONE)
        if lens == "slave":
            self.check_dashboard(c, run, lens, True)
            self.check_clicks(c, run, lens, True)
            return
        if self.kind == "FaultWrongId":
            c.log_has("imu_fusion: sensor device is ready", lens, before=BOOT_DONE)
            c.log_has("start imu looper", lens, before=BOOT_DONE)
        else:
            c.log_has("Cannot set sampling frequency for accelerometer ret -5.", lens, before=BOOT_DONE)
            c.log_has("[imu_context init] fail: 0xfffffffd", lens, before=BOOT_DONE)
            c.log_lacks("start imu looper", lens=lens)
            c.log_has("Cannot set sampling frequency for accelerometer ret -5 retry_time", lens, before=BOOT_DONE)
            c.ref_equal("rate_retries_" + lens, self.count(run, "retry_time", lens), lens=lens)
        # No head gesture, so no dashboard on either lens.
        self.check_dashboard(c, run, lens, False, after=1.0)
        self.check_dashboard(c, run, other, False, after=1.0)
        self.check_clicks(c, run, lens, True)

    def expect_mid(self, c, run, lens):
        c.log_has(IMU_CHIP_ID_OK, lens, before=BOOT_DONE)
        for one in LENSES:
            c.frame_appears(one, lit_between(1000, 640 * 480), after=DON_AT, before=self.fault_at)
        # The failed sample reads are not logged (the driver's line is debug level); the fusion
        # takes what they leave as a head-down.
        self.nacked(c, run, lens, imu.PERIPHERAL)
        c.log_lacks("bow head####", lens=lens, before=self.fault_at)
        c.log_has("bow head####", lens, after=self.fault_at, before=self.fault_at + 2)
        c.log_has("dashboard:imu-trigger-off-imm", lens, after=self.fault_at, before=self.fault_at + 2)
        for one in LENSES:
            c.frame_holds(one, lit_between(0, 0), self.fault_at + 2, self.seconds - 0.5)
        c.log_has("Cannot set sampling frequency for accelerometer ret -5 retry_time", lens,
                  after=self.fault_at, before=self.seconds)
        c.ref_equal("rate_retries_" + lens, self.count(run, "retry_time", lens), lens=lens)

    def keeps_working(self, c, run, lens):
        if self.fault_at is not None or (self.lens == "master" and lens == "slave"):
            # The slave's dashboard follows the master's gestures.
            c.boots(lens, 1)
            c.no_fatal(lens)
            c.log_has(IMU_CHIP_ID_OK, lens, before=BOOT_DONE)
            if self.fault_at is None:
                self.check_clicks(c, run, lens, True)
            return
        super().keeps_working(c, run, lens)


class TouchFault(HwFault):

    def action(self):
        return monitor("%s FaultNak true" % touch.PERIPHERAL)

    def expect(self, c, run, lens):
        models = self.models(c, lens)
        if self.fault_at is not None:
            return self.expect_mid(c, run, lens, models)
        c.equal({k: models[k] for k in ("touch.ConfigWriteCount", "touch.CommitWritten", "touch.MagicWritten",
                                        "touch.EventsArmed", "touch.PressesDelivered")},
                {"touch.ConfigWriteCount": 0, "touch.CommitWritten": False, "touch.MagicWritten": False,
                 "touch.EventsArmed": False, "touch.PressesDelivered": 0},
                "touch controller state", lens)
        # The controller's driver logs nothing.
        self.nacked(c, run, lens, touch.PERIPHERAL)
        # Pinned: the lens boots once, without a watchdog reset.
        boots = run.log.boots(lens)
        c.ref_equal("boots_" + lens, len(boots), lens=lens, message="number of boots")
        reset = run.log.find("watch dog reset becase bt hci cmd send sync failed", lens, "app", loose=True)
        c.ref_equal("hci_watchdog_reset_" + lens, reset is not None, lens=lens)
        last_boot = boots[-1].t if boots else 0.0
        c.no_fatal(lens, after=last_boot)
        self.check_clicks(c, run, lens, False, after=last_boot)
        self.check_dashboard(c, run, lens, True)

    def expect_mid(self, c, run, lens, models):
        c.boots(lens, 1)
        c.no_fatal(lens)
        before_fault = self.taps[0]
        c.log_has(SINGLE_CLICK, lens, after=before_fault, before=self.fault_at)
        self.check_clicks(c, run, lens, False, after=self.fault_at)
        c.log_has("check_sw0_status(): interrupt line low!!!", lens, after=self.fault_at, before=self.seconds)
        reset = c.log_has("interrupt line abnormal, now reset", lens, after=self.fault_at, before=self.seconds)
        if reset is not None:
            # 4th low poll re-inits
            lows = self.count(run, "interrupt line low!!!", lens, after=self.fault_at, before=reset.t)
            c.equal(lows, 4, "'interrupt line low' polls before the re-init", lens, (self.fault_at, reset.t))
        c.true(models["touch.CommitWritten"] is True, "touch controller was not configured before the fault", lens)
        self.check_dashboard(c, run, lens, True)


class NfcFault(HwFault):
    kind = "FaultNak"

    def action(self):
        return monitor("%s %s true" % (NFC, self.kind))

    def expect(self, c, run, lens):
        c.boots(lens, 1)
        c.no_fatal(lens)
        c.log_lacks("init_nfc_comm is failed", lens=lens)
        c.log_has("eeprom_st25dv_init ready", lens, before=BOOT_DONE)
        if self.kind == "FaultWrongId":
            # printed, not checked
            c.log_has("UUID = E0 02 FF 01 23 45 67 89.", lens, before=BOOT_DONE)
            c.log_has("REF_IC = FF.", lens, before=BOOT_DONE)
            c.log_has("REF_IC = 24.", OTHER[lens], before=BOOT_DONE)
        elif self.fault_at is None:
            # model limit: 0x57 has no FaultNak
            c.log_has("REF_IC = 24.", lens, before=BOOT_DONE)
            c.log_has("_st25dv_read  ret -5", lens, before=BOOT_DONE)
            c.log_has("eeprom_st25dv_read addr 0053 offset 2004 failed -5", lens, before=BOOT_DONE)
            c.log_has("eeprom_st25dv_write addr 0053 offset 0000 failed -5", lens, before=DON_AT)
            c.ref_equal("mailbox_read_failures_" + lens,
                        self.count(run, "eeprom_st25dv_read addr 0053 offset 2004 failed -5", lens), lens=lens)
        else:
            c.log_lacks("_st25dv_read  ret -5", lens=lens, before=self.fault_at)
            c.log_has("eeprom_st25dv_read addr 0053 offset 0000 failed -5", lens,
                      after=self.fault_at, before=self.seconds)
            c.log_has("eeprom_st25dv_write addr 0053 offset 0000 failed -5", lens,
                      after=self.fault_at, before=self.seconds)
        c.log_lacks("_st25dv_read  ret -5", lens=OTHER[lens])
        self.check_dashboard(c, run, lens, True)
        self.check_clicks(c, run, lens, True)


class DisplayFault(HwFault):
    def action(self):
        return display.fault_wrong_id(True)

    def expect(self, c, run, lens):
        c.boots(lens, 1)
        c.no_fatal(lens)
        c.log_has("JBD PANEL init failure!, device id: 0xbfef", lens, before=BOOT_DONE)
        c.log_has("[panel_controler init] fail: 0xffffffff", lens, before=BOOT_DONE)
        c.log_lacks("JBD PANEL init ok!", lens=lens)
        c.log_has("JBD PANEL init ok!, device id: 0x4010", OTHER[lens], before=BOOT_DONE)
        self.check_dashboard(c, run, lens, True)
        self.check_clicks(c, run, lens, True)


class PmicFault(HwFault):
    def action(self):
        return pmic.set("FaultNak", True)

    def build(self, tl):
        super().build(tl)
        if self.fault_at is not None:
            tl.at(self.seconds - 0.5, self.lens, display.frame_counter())

    def expect(self, c, run, lens):
        if self.fault_at is not None:
            return self.expect_mid(c, run, lens)
        c.boots(lens, 1)
        c.no_fatal(lens)
        self.boot_state(c, run, lens, 0.0, BOOT_DONE)
        c.log_lacks("PMIC device ok", lens=lens)
        c.log_lacks("enable ldsw2 for imu and mic", lens=lens)
        # component_init() returns before the panel init.
        early = run.frames[lens].last_before(DON_AT)
        c.true(early is None, "the panel was written before the gesture: %s" % (early.describe() if early else ""),
               lens, (0.0, DON_AT))
        c.log_has("Could not enable charger", lens, before=BOOT_DONE)
        # The fuel gauge was not initialised, so it is never read.
        c.log_lacks("fuel_gauge_update(): V:", lens=lens)
        c.log_lacks("Error: Could not read from charger device", lens=lens)
        c.log_has("Could not get charger status", lens, after=BOOT_DONE, before=self.seconds)
        c.log_has("power_for_panel(): Could not set ldsw1.", lens, after=DON_AT, before=DASHBOARD_BY)
        models = self.models(c, lens)
        c.equal(models["pmic.WatchdogResetCount"], 0, "PMIC watchdog resets", lens)
        c.equal(models["touch.ConfigWriteCount"], 0, "touch controller config writes", lens)
        self.check_clicks(c, run, lens, False)
        shown = self.check_dashboard(c, run, lens, True)
        if shown is not None:
            self.check_battery_icon(c, run, lens, shown)

    def boot_state(self, c, run, lens, after, before):
        self.nacked(c, run, lens, pmic.PERIPHERAL)
        # A SYS_INIT: logged just before the boot banner.
        c.log_has("power_for_imu_and_mic(): ldsw2 not ready.", lens, after=max(0.0, after - 0.5), before=before)
        c.log_has("Charger device not ready.", lens, after=after, before=before)
        c.log_has("watchdog: device not ready.", lens, after=after, before=before)

    def check_battery_icon(self, c, run, lens, shown):
        icon = region_nonblank(*LOW_BATTERY_ICON) if self.lens == "master" else region_blank(*LOW_BATTERY_ICON)
        c.true(icon(shown), "%s is false for the dashboard at the end: %s" % (icon, shown.describe()), lens)

    def keeps_working(self, c, run, lens):
        if self.fault_at is not None:
            c.boots(lens, 1)
            c.no_fatal(lens)
            return
        super().keeps_working(c, run, lens)
        shown = run.frames[lens].last_before(self.seconds - 0.5)
        if shown is not None:
            self.check_battery_icon(c, run, lens, shown)

    def expect_mid(self, c, run, lens):
        other = OTHER[lens]
        c.log_has("PMIC device ok", lens, before=BOOT_DONE)
        c.log_has("Error: Could not read from charger device", lens, after=self.fault_at, before=self.fault_at + 3)
        for one in LENSES:
            c.frame_appears(one, lit_between(1000, 640 * 480), after=DON_AT, before=DASHBOARD_BY)
        # The unfed PMIC watchdog power-cycles the lens after 30 s.
        c.boots(lens, 2)
        boots = run.log.boots(lens)
        if len(boots) == 2:
            reboot = boots[1].t
            c.true(self.fault_at + 25 <= reboot <= self.fault_at + 32,
                   "reboot at %.2f s, expected 25..32 s after the fault at %.1f s" % (reboot, self.fault_at), lens)
            c.no_fatal(lens)
            # The frame stream keeps the old frame; the counter resets.
            self.boot_state(c, run, lens, reboot, reboot + BOOT_DONE)
            c.equal(c.value("frame_counter", lens), 0, "display FrameCounter at the end", lens)
            c.ref_close("reboot_at_" + lens, reboot, abs_tol=0.5, lens=lens)
            c.log_has("loss package new_data_pkg->package_id 1", other, after=reboot, before=self.seconds)
            c.frame_holds(other, lit_between(0, 0), reboot + 4.5, self.seconds - 0.5)
        resets = self.models(c, lens)["pmic.WatchdogResetCount"]
        c.equal(resets, 1, "PMIC watchdog resets", lens)
        c.true(any("G1PMICRESET" in m.text for m in run.log.model_lines(lens=lens, peripheral="npm1300")),
               "no G1PMICRESET line from the nPM1300 model", lens)


SCENARIOS = [
    LightFault("hw_fault_light_wrongid_master", "opt3007 wrong manufacturer id on the master: init fails, lens runs",
               kind="FaultWrongId"),
    LightFault("hw_fault_light_nak_master", "opt3007 NAK on the master: init fails, lens runs", kind="FaultNak"),
    LightFault("hw_fault_light_nak_master_mid", "opt3007 NAK from 10 s: the init at the next panel power-up fails",
               kind="FaultNak", fault_at=10.0),

    ImuFault("hw_fault_imu_wrongid_master", "LSM6DSO wrong chip id on the master: no dashboard on don",
             kind="FaultWrongId"),
    ImuFault("hw_fault_imu_wrongid_slave", "LSM6DSO wrong chip id on the slave: only logged", kind="FaultWrongId",
             lens="slave"),
    ImuFault("hw_fault_imu_nak_master", "LSM6DSO NAK on the master: fusion init fails, no dashboard on don",
             kind="FaultNak"),
    ImuFault("hw_fault_imu_nak_slave", "LSM6DSO NAK on the slave: only logged", kind="FaultNak", lens="slave"),
    ImuFault("hw_fault_imu_nak_master_mid", "LSM6DSO NAK at 15 s with the dashboard up: it closes on both lenses",
             kind="FaultNak", fault_at=15.0, taps=(), seconds=21.0),

    TouchFault("hw_fault_touch_nak_master", "touch NAK on the master: unconfigured, taps lost, one reboot"),
    TouchFault("hw_fault_touch_nak_slave", "touch NAK on the slave: unconfigured, taps lost", lens="slave"),
    TouchFault("hw_fault_touch_nak_master_mid", "touch NAK at 14 s: interrupt line stuck low, reinit, taps lost",
               fault_at=14.0, taps=(12.0, 15.0, 16.5), seconds=22.0),

    NfcFault("hw_fault_nfc_wrongid_master", "ST25DV wrong IC ref on the master: printed, not checked",
             kind="FaultWrongId"),
    NfcFault("hw_fault_nfc_nak_master", "ST25DV NAK on the master: mailbox accesses fail, lens runs", kind="FaultNak"),
    NfcFault("hw_fault_nfc_nak_master_mid", "ST25DV NAK from 10 s: mailbox accesses fail, lens runs",
             kind="FaultNak", fault_at=10.0),

    DisplayFault("hw_fault_display_wrongid_master", "panel wrong id on the master: init failure logged, panel used"),

    PmicFault("hw_fault_pmic_nak_master", "nPM1300 NAK on the master: no charger, watchdog, touch; low-battery icon"),
    PmicFault("hw_fault_pmic_nak_slave", "nPM1300 NAK on the slave: no charger, watchdog, touch on the slave",
              lens="slave"),
    PmicFault("hw_fault_pmic_nak_master_mid", "nPM1300 NAK from 4 s: PMIC watchdog reboots the master ~30 s later",
              fault_at=4.0, taps=(), seconds=40.0),
]
