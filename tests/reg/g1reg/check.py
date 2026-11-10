"""Scenario check helpers and the reference store. Helpers never raise: failures are collected so
one run reports everything.
"""
import datetime
import difflib
import json
import os
import re

from . import log as logmod
from . import ppm

REF_FILE = "ref.json"


class RefMissing(Exception):
    pass


class RefStore:
    """"record" refuses to replace an existing reference; "update" replaces it."""

    def __init__(self, directory, mode):
        self.dir, self.mode = directory, mode
        self.data = None
        self.new = {"values": {}, "images": {}}
        self._new_pixels = {}
        self._images = {}
        path = os.path.join(directory, REF_FILE)
        if os.path.isfile(path):
            with open(path) as f:
                self.data = json.load(f)

    @property
    def recording(self):
        return self.mode in ("record", "update")

    @property
    def exists(self):
        return self.data is not None

    def describe_source(self):
        if not self.data:
            return "no reference"
        fw = self.data.get("firmware", {})
        return "%s (sha256 %s, recorded %s)" % (fw.get("file"), fw.get("sha256", "")[:16], self.data.get("recorded"))

    def get(self, key):
        if self.recording:
            if key not in self.new["values"]:
                raise RefMissing("%r is not recorded yet in this run" % key)
            return self.new["values"][key]
        if not self.data:
            raise RefMissing("no reference recorded")
        if key not in self.data.get("values", {}):
            raise RefMissing("reference has no value %r" % key)
        return self.data["values"][key]

    def image(self, name):
        if self.recording:
            if name not in self._new_pixels:
                raise RefMissing("frame %r is not recorded yet in this run" % name)
            return self._new_pixels[name]
        if not self.data or name not in self.data.get("images", {}):
            raise RefMissing("reference has no frame %r" % name)
        if name not in self._images:
            _, _, self._images[name] = ppm.read_png(os.path.join(self.dir, self.data["images"][name]["file"]))
        return self._images[name]

    def put(self, key, value):
        self.new["values"][key] = json.loads(json.dumps(value))     # JSON types only

    def put_image(self, name, frame):
        self._new_pixels[name] = frame.pixels
        self.new["images"][name] = {"file": name + ".png", "frame": frame.describe()}

    def save(self, scenario, firmware, sha256):
        old = self.data or {"values": {}, "images": {}}
        os.makedirs(self.dir, exist_ok=True)
        changes = []
        for key in sorted(set(old["values"]) | set(self.new["values"])):
            if old["values"].get(key) != self.new["values"].get(key):
                changes.append("value %s: %s -> %s" % (key, _short(old["values"].get(key)),
                                                       _short(self.new["values"].get(key))))
        for name in sorted(set(old["images"]) | set(self.new["images"])):
            if name not in self.new["images"]:
                changes.append("frame %s removed" % name)
                continue
            path = os.path.join(self.dir, name + ".png")
            if name in old["images"] and os.path.isfile(path):
                _, _, previous = ppm.read_png(path)
                differing = ppm.diff_pixels(previous, self._new_pixels[name])
                if differing:
                    changes.append("frame %s: %d pixels differ" % (name, differing))
            else:
                changes.append("frame %s added" % name)
        for name in old["images"]:
            if name not in self.new["images"]:
                stale = os.path.join(self.dir, old["images"][name]["file"])
                if os.path.isfile(stale):
                    os.remove(stale)
        for name, pixels in self._new_pixels.items():
            ppm.write_png(os.path.join(self.dir, name + ".png"), pixels)
        data = {
            "scenario": scenario,
            "recorded": datetime.datetime.now().isoformat(timespec="seconds"),
            "firmware": {"file": os.path.basename(firmware), "sha256": sha256},
            "values": self.new["values"],
            "images": self.new["images"],
        }
        with open(os.path.join(self.dir, REF_FILE), "w") as f:
            json.dump(data, f, indent=1, sort_keys=True)
            f.write("\n")
        self.data = data
        return changes


def _short(value, limit=120):
    text = json.dumps(value)
    return text if len(text) <= limit else text[:limit] + "..."


class Failure:
    def __init__(self, message, lens=None, window=None, detail=None):
        self.message, self.lens, self.window, self.detail = message, lens, window, detail

    def __str__(self):
        where = []
        if self.lens:
            where.append(self.lens)
        if self.window and (self.window[0] is not None or self.window[1] is not None):
            lo = "start" if self.window[0] is None else "%.2f" % self.window[0]
            hi = "end" if self.window[1] is None else "%.2f" % self.window[1]
            where.append("%s..%s s" % (lo, hi))
        text = ("[%s] " % ", ".join(where) if where else "") + self.message
        if self.detail:
            text += "\n" + "\n".join("    " + l for l in str(self.detail).rstrip().split("\n"))
        return text


def _window_text(after, before):
    if after is None and before is None:
        return "in the whole run"
    if after is None:
        return "before %.2f s" % before
    if before is None:
        return "after %.2f s" % after
    return "between %.2f and %.2f s" % (after, before)


class Checker:
    def __init__(self, run):
        self.run = run
        self.failures = []
        self.notes = []
        self.checks = 0
        self.esb_stalled = False        # set by link.check_esb
        self._ref_missing_reported = False

    def fail(self, message, lens=None, window=None, detail=None):
        self.failures.append(Failure(message, lens, window, detail))
        return False

    def note(self, message):
        self.notes.append(message)

    def true(self, condition, message, lens=None, window=None, detail=None):
        self.checks += 1
        if not condition:
            return self.fail(message, lens, window, detail)
        return True

    def equal(self, actual, expected, message, lens=None, window=None):
        self.checks += 1
        if actual != expected:
            return self.fail("%s: got %s, expected %s" % (message, _short(actual), _short(expected)),
                             lens, window, _diff(expected, actual))
        return True

    def log_has(self, pattern, lens, core="app", after=None, before=None, loose=True):
        """A str marker split by another thread's output is accepted unless loose=False."""
        self.checks += 1
        log = self.run.log
        line = log.find(pattern, lens, core, after, before, loose=loose)
        if line is None:
            return self._fail_missing(pattern, lens, core, after, before)
        if getattr(line, "loose", False):
            self.note("%s/%s: %s found split by other output at %.2f s: %s"
                      % (lens, core, logmod.describe(pattern), line.t, line.text))
        return line

    def _fail_missing(self, pattern, lens, core, after, before):
        log = self.run.log
        detail = []
        anywhere = log.find(pattern, lens, core)
        if anywhere is not None:
            detail.append("seen outside the window at %.2f s: %s" % (anywhere.t, anywhere.text))
        if isinstance(pattern, str):
            texts = [l.text for l in log.lines_of(lens, core, after, before)]
            close = difflib.get_close_matches(pattern, texts, n=3, cutoff=0.5)
            if not close:
                close = [t for t in texts if any(w in t for w in re.findall(r"\w{5,}", pattern))][:3]
            detail += ["similar: " + t for t in close]
        self.fail("no %s UART line containing %s %s" % (core or "", logmod.describe(pattern),
                                                        _window_text(after, before)),
                  lens, (after, before), "\n".join(detail) or None)
        return None

    def log_lacks(self, pattern, lens=None, core=None, after=None, before=None):
        self.checks += 1
        found = self.run.log.findall(pattern, lens, core, after, before)
        if found:
            return self.fail("%d UART line(s) contain %s %s" % (len(found), logmod.describe(pattern),
                                                                  _window_text(after, before)),
                             lens, (after, before), "\n".join(repr(l) for l in found[:5]))
        return True

    def log_order(self, patterns, lens, core="app", after=None, before=None):
        lines, start = [], after
        for pattern in patterns:
            line = self.log_has(pattern, lens, core, start, before)
            if line is None:
                return lines
            lines.append(line)
            start = line.t
        return lines

    def no_fatal(self, lens=None, after=None, before=None):
        self.checks += 1
        found = self.run.log.fatal(lens, after, before)
        if found:
            return self.fail("%d fatal line(s) %s" % (len(found), _window_text(after, before)),
                             lens, (after, before), "\n".join(repr(l) for l in found[:5]))
        return True

    def boots(self, lens, count=1):
        self.checks += 1
        banners = self.run.log.boots(lens)
        if len(banners) != count:
            return self.fail("booted %d time(s), expected %d" % (len(banners), count), lens,
                             detail="\n".join(repr(l) for l in banners))
        return True

    def phone_has(self, pattern, lens, after=None, before=None):
        self.checks += 1
        found = self.run.log.phone_lines(pattern, lens, after, before)
        if found:
            return found[0]
        lines = self.run.log.phone_lines(None, lens)
        self.fail("no phone line containing %s %s" % (logmod.describe(pattern), _window_text(after, before)),
                  lens, (after, before), "\n".join(repr(l) for l in lines[-12:]) or "the phone said nothing")
        return None

    def phone_lacks(self, pattern, lens=None, after=None, before=None):
        self.checks += 1
        found = self.run.log.phone_lines(pattern, lens, after, before)
        if found:
            return self.fail("%d phone line(s) contain %s %s" % (len(found), logmod.describe(pattern),
                                                                   _window_text(after, before)),
                             lens, (after, before), "\n".join(repr(l) for l in found[:5]))
        return True

    def packet(self, lens, direction, prefix, after=None, before=None):
        self.checks += 1
        if isinstance(prefix, str):
            prefix = bytes.fromhex(prefix)
        packets = self.run.log.packets_of(lens, direction, after, before)
        for p in packets:
            if p.data.startswith(prefix):
                return p
        seen = [repr(p) for p in packets if p.data[:1] != b"\xF1"]
        self.fail("no %s packet starting with %s %s" % (direction, bytes(prefix).hex(" ").upper(),
                                                         _window_text(after, before)),
                  lens, (after, before), "\n".join(seen[:12]) or "no %s packets in the window" % direction)
        return None

    def value(self, name, lens):
        self.checks += 1
        text = self.run.log.query(name, lens)
        if text is None:
            self.fail("query %r did not run" % name, lens)
            return None
        return logmod.parse_value(text)

    def frame_appears(self, lens, pred, after=None, before=None):
        self.checks += 1
        stream = self.run.frames.get(lens)
        if stream is None:
            self.fail("no frame stream", lens)
            return None
        frame = stream.first(pred, after, before)
        if frame is None:
            distinct = stream.changes(after, before)
            shown = stream.last_before(before) if before is not None else (stream[-1] if len(stream) else None)
            detail = ["%d frame lines, %d distinct contents in the window" % (len(stream.between(after, before)), len(distinct))]
            if distinct:
                detail.append("lit counts seen: %s" % sorted({f.lit for f in distinct})[:12])
            if shown is not None:
                detail.append("on the panel at the end of the window: " + shown.describe())
                detail.append("written to " + self._save_frame(shown, lens))
            self.fail("no frame with %s %s" % (pred, _window_text(after, before)), lens, (after, before),
                      "\n".join(detail))
        return frame

    def frame_settles(self, lens, pred=None, after=None, before=None, hold=0.5):
        self.checks += 1
        stream = self.run.frames.get(lens)
        if stream is None:
            self.fail("no frame stream", lens)
            return None
        frame = stream.settled(after, before, hold, pred)
        if frame is None:
            distinct = stream.changes(after, before)
            shown = stream.last_before(before) if before is not None else (stream[-1] if len(stream) else None)
            detail = ["%d distinct contents in the window" % len(distinct)]
            if distinct:
                detail.append("lit counts seen: %s" % sorted({f.lit for f in distinct})[:12])
            if shown is not None:
                detail.append("on the panel at the end of the window: " + shown.describe())
                detail.append("written to " + self._save_frame(shown, lens))
            self.fail("no new content %sthat stays %.1f s %s" % ("with %s " % pred if pred is not None else "", hold,
                                                                  _window_text(after, before)),
                      lens, (after, before), "\n".join(detail))
        return frame

    def frame_holds(self, lens, pred, t1, t2):
        self.checks += 1
        stream = self.run.frames.get(lens)
        if stream is None:
            return self.fail("no frame stream", lens)
        ok, offender = stream.holds(pred, t1, t2)
        if not ok:
            if offender is None:
                return self.fail("%s does not hold: nothing on the panel at %.2f s" % (pred, t1), lens, (t1, t2))
            return self.fail("%s does not hold: %s" % (pred, offender.describe()), lens, (t1, t2),
                             "written to " + self._save_frame(offender, lens))
        return True

    def _save_frame(self, frame, lens):
        directory = os.path.join(self.run.workdir, "failures")
        os.makedirs(directory, exist_ok=True)
        path = os.path.join(directory, "%s_frame%d_%.3fs.png" % (lens, frame.n, frame.t))
        ppm.write_png(path, frame.pixels)
        self.run.keep_reason = "failure"
        return path

    def _ref(self, key, lens):
        try:
            return True, self.run.ref.get(key)
        except RefMissing as error:
            self._report_ref_missing(key, error, lens)
            return False, None

    def _report_ref_missing(self, key, error, lens):
        if not self.run.ref.exists and not self.run.ref.recording:
            if not self._ref_missing_reported:
                self._ref_missing_reported = True
                self.fail("no reference recorded for this scenario (%s); record it with "
                          "run.py --record-ref --firmware <vendor zip>" % self.run.ref.dir)
            return
        self.fail("reference: %s" % error, lens)

    def ref_equal(self, key, actual, lens=None, message=None):
        self.checks += 1
        if self.run.ref.recording:
            self.run.ref.put(key, actual)
            return True
        ok, expected = self._ref(key, lens)
        if not ok:
            return False
        actual = json.loads(json.dumps(actual))
        if actual != expected:
            return self.fail("%s differs from the reference: got %s, reference %s"
                             % (message or key, _short(actual), _short(expected)),
                             lens, detail=_diff(expected, actual))
        return True

    def ref_close(self, key, actual, rel=0.0, abs_tol=0.0, lens=None, message=None):
        self.checks += 1
        if self.run.ref.recording:
            self.run.ref.put(key, actual)
            return True
        ok, expected = self._ref(key, lens)
        if not ok:
            return False
        tolerance = max(abs(expected) * rel, abs_tol)
        if actual is None or abs(actual - expected) > tolerance:
            return self.fail("%s = %s, reference %s (tolerance %s)" % (message or key, actual, expected, tolerance),
                             lens)
        return True

    def ref_frame(self, name, frame, lens=None, max_diff_pixels=0, region=None):
        self.checks += 1
        if frame is None:
            return self.fail("frame %r: no frame to compare" % name, lens)
        if self.run.ref.recording:
            self.run.ref.put_image(name, frame)
            return True
        try:
            reference = self.run.ref.image(name)
        except RefMissing as error:
            self._report_ref_missing(name, error, lens)
            return False
        differing = ppm.diff_pixels(frame.pixels, reference, region)
        if differing > max_diff_pixels:
            directory = os.path.join(self.run.workdir, "failures")
            os.makedirs(directory, exist_ok=True)
            path = os.path.join(directory, "%s_actual_reference_diff.png" % name)
            ppm.write_side_by_side(path, frame.pixels, reference)
            self.run.keep_reason = "failure"
            box = ppm.diff_box(frame.pixels, reference)
            return self.fail("frame %r: %d pixels differ from the reference (allowed %d)" % (name, differing, max_diff_pixels),
                             lens, (frame.t, frame.t),
                             "%s; reference has %d lit pixels; differences inside x,y,w,h = %s\n"
                             "actual | reference | difference: %s" % (frame.describe(), ppm.lit(reference), box, path))
        return True


def _diff(expected, actual):
    if isinstance(expected, list) and isinstance(actual, list):
        a = [json.dumps(v) for v in expected]
        b = [json.dumps(v) for v in actual]
        lines = list(difflib.unified_diff(a, b, "reference", "actual", lineterm="", n=2))
        return "\n".join(lines[:40]) if lines else None
    if isinstance(expected, dict) and isinstance(actual, dict):
        keys = sorted(set(expected) | set(actual))
        return "\n".join("%s: reference %s, actual %s" % (k, _short(expected.get(k)), _short(actual.get(k)))
                         for k in keys if expected.get(k) != actual.get(k)) or None
    return None
