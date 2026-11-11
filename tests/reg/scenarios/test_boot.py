"""Both lenses boot; the don gesture at 8 s shows the dashboard."""
import re

from g1reg import Scenario, imu, lit_between
from g1reg.log import normalise

DON_AT = 8.0
DASHBOARD_WITHIN = 10.0
SETTLE = 2.0                    # after it first appears

ADVERTISING = {"master": "Advertising Even G1_34_R_2970D9 successfully started",
               "slave": "Advertising Even G1_34_L_5BEB85 successfully started"}
ROLE = {"master": "role_init(): Master!------", "slave": "role_init(): Slave!------"}
# the firmware version differs between releases
VERSION = re.compile(r"Ver:v\d+\.\d+\.\d+")


class Boot(Scenario):
    name = "boot"
    seconds = 30
    description = "both lenses boot and run 30 s; don at 8 s shows the dashboard on both"

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))

    def check(self, run):
        c = run.check
        end = run.seconds
        for lens in ("master", "slave"):
            other = "slave" if lens == "master" else "master"
            c.boots(lens, 1)
            c.no_fatal(lens)
            c.log_has(ROLE[lens], lens, before=2.0)
            c.log_lacks(ROLE[other], lens=lens)
            c.log_has(ADVERTISING[lens], lens, before=5.0)

        build = c.log_has(re.compile(r"\[Build Info: Ver:v\d+\.\d+\.\d+"), "master", before=1.0)
        if build:
            c.ref_equal("build_info", VERSION.sub("Ver:v<version>",
                                                  normalise(build.text[build.text.index("[Build Info"):])))

        for lens in ("master", "slave"):
            frames = run.frames[lens]
            c.frame_holds(lens, lit_between(0, 0), 1.0, DON_AT)
            first = c.frame_appears(lens, lit_between(1, 640 * 480), after=DON_AT, before=DON_AT + DASHBOARD_WITHIN)
            if first is None:
                continue
            shown = frames.last_before(end - 0.5)
            c.true(shown.lit >= 1000, "the frame shown at the end has only %d lit pixels: %s"
                   % (shown.lit, shown.describe()), lens)
            c.ref_close("lit_" + lens, shown.lit, rel=0.05, lens=lens, message="lit pixels of the dashboard")
            c.ref_frame("dashboard_" + lens, shown, lens=lens)
            band = lit_between(int(shown.lit * 0.95), int(shown.lit * 1.05) + 1)
            c.frame_holds(lens, band, first.t + SETTLE, end - 0.5)


boot = Boot()
