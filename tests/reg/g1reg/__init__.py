"""Regression harness on the Renode simulator."""
from .frames import lit_between, matches_ref, region_blank, region_matches_ref, region_nonblank  # noqa: F401
from .timeline import (Timeline, display, emulation, imu, light, monitor, nfc, pdm, phone,  # noqa: F401
                       pmic, query, touch)


class Scenario:
    name = None
    seconds = None
    description = ""
    frames = True

    def __init__(self, name=None, seconds=None, build=None, check=None, description=None, frames=None):
        if name is not None:
            self.name = name
        if seconds is not None:
            self.seconds = seconds
        if description is not None:
            self.description = description
        if frames is not None:
            self.frames = frames
        if build is not None:
            self.build = build
        if check is not None:
            self.check = check
        if not self.name or not self.seconds:
            raise ValueError("a Scenario needs a name and seconds")

    def build(self, tl):
        raise NotImplementedError

    def check(self, run):
        raise NotImplementedError

    def __repr__(self):
        return "<Scenario %s, %g s>" % (self.name, self.seconds)
