"""Hardware bring-up of both lenses, per device."""
import re

from g1reg import Scenario, display, query

SECONDS = 8.0
QUERY_AT = 7.5
BOOT_DONE = 5.0

LENSES = ("master", "slave")

MODEL_QUERIES = {
    "touch": ("sysbus.twim2.touch", ("ConfigWriteCount", "CommitWritten", "MagicWritten", "EventsArmed")),
    "imu": ("sysbus.twim2.lsm6dso", ("AccelerometerEnabled", "GyroscopeEnabled")),
    "pmic": ("sysbus.twim1.npm1300", ("LdswEnabled 1", "LdswEnabled 2", "BuckEnabled 1", "BuckEnabled 2",
                                      "WatchdogResetCount", "ChargingEnabled")),
}

# Expected panel init sequence; brightness values depend on the stored level.
PANEL_INIT_FROM_SOURCE = [
    "66", "99",                                     # reset
    "06", "01 10",
    "02 x=0 y=0 bytes=61440",                       # clear cache
    "02 x=0 y=192 bytes=61440",
    "02 x=0 y=384 bytes=30720",
    "C0 0000", "97", "C0 0014", "97", "C0 1800", "97", "C0 1814", "97", "C0 0C0A", "97",  # offsets + sync
    "71", "97", "73", "97",
    "46 0F", "31 04", "A3", "97",
    "06", "A9", r"36 [0-9A-F]{4}", r"46 [0-9A-F]{2}", "31 04", "A3", "97",   # brightness
    "9F 000000",                                    # read id
]

JOURNAL_LINE = re.compile(r"^#(\d+) t=(\d+):(\d+):([\d.]+) op=0x([0-9A-F]{2}) (known|UNKNOWN) (.*)$")


def parse_journal(text):
    entries = []
    for line in (text or "").split("\n"):
        if "oldest entries dropped" in line:
            return None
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


class HwInit(Scenario):
    name = "hw_init"
    seconds = SECONDS
    description = "hardware bring-up of both lenses, per device (log markers, panel journal, model state)"

    def build(self, tl):
        tl.at(QUERY_AT, "both", display.journal())
        tl.at(QUERY_AT, "both", display.frame_counter())
        for device, (peripheral, props) in MODEL_QUERIES.items():
            for prop in props:
                tl.at(QUERY_AT, "both", query("%s %s" % (peripheral, prop), "%s.%s" % (device, prop.replace(" ", ""))))

    def check(self, run):
        c = run.check
        for lens in LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            self.check_pmic(c, lens)
            self.check_light(c, lens)
            self.check_imu(c, lens)
            self.check_touch(c, lens)
            self.check_nfc(c, lens)
            self.check_display(c, run, lens)
            self.check_settings(c, lens)
            self.check_net(c, lens)

    @staticmethod
    def model(c, device, lens):
        _, props = MODEL_QUERIES[device]
        return {p.replace(" ", ""): c.value("%s.%s" % (device, p.replace(" ", "")), lens) for p in props}

    def check_pmic(self, c, lens):
        c.log_has("PMIC device ok", lens, before=BOOT_DONE)
        c.log_has("pmic regulator regulators is ready to use", lens, before=BOOT_DONE)
        c.log_order(["enable ldsw2 for imu and mic", "enable ldsw1 1.8v for panel",
                     "enable buck2.", "turn on -2v for panel."], lens, before=BOOT_DONE)
        # Not worn: the panel powers down again.
        c.log_order(["turn off -2v for panel.", "disable buck2 1.2v", "disable ldsw1 1.8v for panel"],
                    lens, before=BOOT_DONE)
        c.log_lacks("Could not", lens=lens)
        c.ref_equal("pmic_" + lens, self.model(c, "pmic", lens), lens=lens, message="nPM1300 model state")

    def check_light(self, c, lens):
        if lens == "master":
            c.log_has("opt3007_chip_init(): mfg_id=0x5449", lens, before=BOOT_DONE)
            c.log_has("opt3007_chip_init(): dev_id=0x3001", lens, before=BOOT_DONE)
        else:
            c.log_lacks("opt3007_chip_init", lens=lens)
        c.log_lacks("opt3007 Bad", lens=lens)
        c.log_lacks("[opt3007 init] fail", lens=lens)

    def check_imu(self, c, lens):
        c.log_has("LSM6DSO: chip id 0x6c", lens, before=BOOT_DONE)     # Zephyr's driver, at boot
        if lens == "master":
            c.log_has("sensor device is ready", lens, before=BOOT_DONE)
            c.log_has("sensor_fusion_init", lens, before=BOOT_DONE)
            c.log_has("start imu looper", lens, before=BOOT_DONE)
            mode = c.log_has(re.compile(r"imu sensor update to mode (\d+)"), lens, before=BOOT_DONE)
            if mode:
                c.ref_equal("imu_mode_" + lens, re.search(r"mode (\d+)", mode.text).group(1), lens=lens)
        c.ref_equal("imu_" + lens, self.model(c, "imu", lens), lens=lens, message="LSM6DSO model state")

    def check_touch(self, c, lens):
        touch = self.model(c, "touch", lens)
        for flag in ("CommitWritten", "MagicWritten", "EventsArmed"):
            c.true(touch[flag] is True, "touch controller %s is %s" % (flag, touch[flag]), lens)
        c.ref_equal("touch_" + lens, touch, lens=lens, message="touch controller model state")

    def check_nfc(self, c, lens):
        c.log_has("eeprom_st25dv_init ready", lens, before=BOOT_DONE)
        c.log_has("UUID = E0 02 24 01 23 45 67 89", lens, before=BOOT_DONE)
        c.log_has("REV_IC = 11.", lens, before=BOOT_DONE)
        ref_ic = c.log_has(re.compile(r"REF_IC = (\w+)"), lens, before=BOOT_DONE)
        if ref_ic:
            c.ref_equal("nfc_ref_ic_" + lens, re.search(r"REF_IC = (\w+)", ref_ic.text).group(1), lens=lens)
        c.log_lacks("init_nfc_comm is failed", lens=lens)

    def check_display(self, c, run, lens):
        c.log_has("JBD PANEL init ok!, device id: 0x4010", lens, before=BOOT_DONE)
        c.log_lacks("JBD PANEL init failure", lens=lens)
        journal = parse_journal(run.query("journal", lens))
        if journal is None:
            c.fail("the panel journal overflowed before %.1f s; query it earlier" % QUERY_AT, lens)
            return
        entries = [e for _, e in journal]
        init = entries[:len(PANEL_INIT_FROM_SOURCE)]
        mismatch = next((i for i, (want, got) in enumerate(zip(PANEL_INIT_FROM_SOURCE, init))
                         if not re.fullmatch(want, got)), None)
        if mismatch is not None or len(init) < len(PANEL_INIT_FROM_SOURCE):
            at = len(init) if mismatch is None else mismatch
            c.fail("panel init sequence differs from the source at command %d" % at, lens,
                   detail="expected (source): %s\njournal:           %s"
                          % (" | ".join(PANEL_INIT_FROM_SOURCE[max(0, at - 3):at + 4]),
                             " | ".join(entries[max(0, at - 3):at + 4])))
        else:
            c.checks += 1
        if journal:
            c.true(0.1 <= journal[0][0] <= 2.0, "panel init at %.3f s, expected between 0.1 and 2 s" % journal[0][0], lens)
        c.ref_equal("panel_journal_" + lens, entries, lens=lens, message="panel command journal")
        frames = c.value("frame_counter", lens)
        c.true(isinstance(frames, int) and frames > 0, "display FrameCounter is %s at %.1f s" % (frames, QUERY_AT), lens)
        c.ref_equal("frame_counter_" + lens, frames, lens=lens)

    def check_settings(self, c, lens):
        c.log_has("sett_init(): init ok", lens, before=BOOT_DONE)
        c.log_has("read sys settings success", lens, before=BOOT_DONE)
        c.log_has("read user settings success", lens, before=BOOT_DONE)
        c.log_has("dashboard startup mode = 0", lens, before=BOOT_DONE)
        c.log_has("c->esb_channel 34", lens, before=BOOT_DONE)
        c.log_has("Master!------" if lens == "master" else "Slave!------", lens, before=BOOT_DONE)

    def check_net(self, c, lens):
        c.log_has("Bluetooth enabled in RAW mode", lens, core="net", before=BOOT_DONE)
        c.log_has("local_ipc_service_recv(): bt_ready", lens, before=BOOT_DONE)
        c.log_has("bt_hci_core: HCI: version 5.4", lens, before=BOOT_DONE)
        c.log_has("Advertising Even G1_34_", lens, before=BOOT_DONE)
        c.log_lacks("bt hci cmd send sync failed", lens=lens)


hw_init = HwInit()
