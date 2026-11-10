"""Frame streams of the display model. Frame numbers restart after a reboot; times do not."""
import base64
import bisect
import zlib

from . import ppm


class Frame:

    __slots__ = ("t", "n", "window", "sha1", "_packed", "_pixels")

    def __init__(self, t, n, window, sha1, packed):
        self.t, self.n, self.window, self.sha1, self._packed = t, n, window, sha1, packed
        self._pixels = None

    @property
    def pixels(self):
        if self._pixels is None:
            self._pixels = _decode(self.sha1, self._packed)
        return self._pixels

    @property
    def lit(self):
        return _lit(self.sha1, self._packed)

    def region(self, x, y, w, h):
        return ppm.crop(self.pixels, x, y, w, h)

    def describe(self):
        return "frame #%d at %.3f s (%d lit pixels)" % (self.n, self.t, self.lit)

    def __repr__(self):
        return "<Frame %s>" % self.describe()


_IMAGE_CACHE, _IMAGE_CACHE_SIZE = {}, 64
_LIT_CACHE = {}


def _decode(sha1, packed):
    image = _IMAGE_CACHE.get(sha1)
    if image is None:
        image = ppm.unpack_framebuffer(zlib.decompress(base64.b64decode(packed), -15))
        if len(_IMAGE_CACHE) >= _IMAGE_CACHE_SIZE:
            _IMAGE_CACHE.pop(next(iter(_IMAGE_CACHE)))
        _IMAGE_CACHE[sha1] = image
    return image


def _lit(sha1, packed):
    count = _LIT_CACHE.get(sha1)
    if count is None:
        count = _LIT_CACHE[sha1] = ppm.lit(_decode(sha1, packed))
    return count


class Pred:

    def __init__(self, fn, desc):
        self.fn, self.desc = fn, desc

    def __call__(self, frame, stream=None):
        return self.fn(frame, stream)

    def __and__(self, other):
        return Pred(lambda f, s: self.fn(f, s) and other.fn(f, s), "(%s and %s)" % (self.desc, other.desc))

    def __or__(self, other):
        return Pred(lambda f, s: self.fn(f, s) or other.fn(f, s), "(%s or %s)" % (self.desc, other.desc))

    def __invert__(self):
        return Pred(lambda f, s: not self.fn(f, s), "not %s" % self.desc)

    def __str__(self):
        return self.desc


def lit_between(lo, hi):
    return Pred(lambda f, s: lo <= f.lit <= hi, "lit_between(%d, %d)" % (lo, hi))


def region_blank(x, y, w, h):
    return Pred(lambda f, s: ppm.lit(f.region(x, y, w, h)) == 0, "region_blank(%d, %d, %d, %d)" % (x, y, w, h))


def region_nonblank(x, y, w, h):
    return Pred(lambda f, s: ppm.lit(f.region(x, y, w, h)) > 0, "region_nonblank(%d, %d, %d, %d)" % (x, y, w, h))


def matches_ref(name, max_diff_pixels=0):
    def fn(frame, stream):
        return ppm.diff_pixels(frame.pixels, _ref_image(stream, name)) <= max_diff_pixels
    return Pred(fn, "matches_ref(%r, max_diff_pixels=%d)" % (name, max_diff_pixels))


def region_matches_ref(name, region, max_diff_pixels=0):
    def fn(frame, stream):
        return ppm.diff_pixels(frame.pixels, _ref_image(stream, name), region) <= max_diff_pixels
    return Pred(fn, "region_matches_ref(%r, %r)" % (name, tuple(region)))


def _ref_image(stream, name):
    if stream is None or stream.ref is None:
        raise RuntimeError("matches_ref(%r) needs a stream with a reference store" % name)
    return stream.ref.image(name)


class FrameStream:

    def __init__(self, frames, lens, ref=None, path=None):
        self.frames, self.lens, self.ref, self.path = frames, lens, ref, path
        self._times = [f.t for f in frames]
        self._memo = {}

    @classmethod
    def load(cls, path, lens, ref=None):
        frames = []
        sha1 = packed = None
        with open(path) as f:
            for number, line in enumerate(f, 1):
                fields = line.split()
                if len(fields) == 3 and fields[2] == "same":
                    if sha1 is None:
                        raise ValueError("%s:%d: 'same' before any frame" % (path, number))
                    frames.append(Frame(float(fields[0]), int(fields[1]), None, sha1, packed))
                elif len(fields) == 8:
                    sha1, packed = fields[6], fields[7]
                    window = tuple(int(v) for v in fields[2:6])
                    frames.append(Frame(float(fields[0]), int(fields[1]), window, sha1, packed))
                elif fields:
                    # line cut short when the simulator was killed
                    break
        return cls(frames, lens, ref, path)

    def __len__(self):
        return len(self.frames)

    def __iter__(self):
        return iter(self.frames)

    def __getitem__(self, index):
        return self.frames[index]

    def _test(self, pred, frame):
        key = (pred, frame.sha1)        # the key keeps pred alive, so its identity stays unique
        if key not in self._memo:
            self._memo[key] = bool(pred(frame, self))
        return self._memo[key]

    def _range(self, after, before):
        lo = 0 if after is None else bisect.bisect_left(self._times, after)
        hi = len(self.frames) if before is None else bisect.bisect_right(self._times, before)
        return lo, hi

    def between(self, after=None, before=None):
        lo, hi = self._range(after, before)
        return self.frames[lo:hi]

    def first(self, pred, after=None, before=None):
        lo, hi = self._range(after, before)
        for frame in self.frames[lo:hi]:
            if self._test(pred, frame):
                return frame
        return None

    def last(self, pred, after=None, before=None):
        lo, hi = self._range(after, before)
        for frame in reversed(self.frames[lo:hi]):
            if self._test(pred, frame):
                return frame
        return None

    def last_before(self, t):
        index = bisect.bisect_right(self._times, t)
        return self.frames[index - 1] if index else None

    at = last_before

    def nearest(self, t):
        if not self.frames:
            return None
        index = bisect.bisect_left(self._times, t)
        candidates = self.frames[max(0, index - 1):index + 1]
        return min(candidates, key=lambda f: abs(f.t - t))

    def holds(self, pred, t1, t2):
        """(ok, first offending frame)"""
        start = self.last_before(t1)
        if start is None:
            return False, None
        if not self._test(pred, start):
            return False, start
        lo = bisect.bisect_right(self._times, t1)
        hi = bisect.bisect_right(self._times, t2)
        for frame in self.frames[lo:hi]:
            if not self._test(pred, frame):
                return False, frame
        return True, None

    def changes(self, after=None, before=None):
        lo, hi = self._range(after, before)
        previous = self.frames[lo - 1].sha1 if lo else None
        out = []
        for frame in self.frames[lo:hi]:
            if frame.sha1 != previous:
                out.append(frame)
                previous = frame.sha1
        return out

    def settled(self, after=None, before=None, hold=0.5, pred=None):
        """First new content that stays for `hold` s; skips half-drawn screens."""
        changes = self.changes(after, before)
        end = before if before is not None else (self.frames[-1].t if self.frames else None)
        for i, frame in enumerate(changes):
            until = changes[i + 1].t if i + 1 < len(changes) else end
            if until - frame.t >= hold - 1e-9 and (pred is None or self._test(pred, frame)):
                return frame
        return None

    def dominant(self, after, before):
        """Content shown longest in the window, as (first frame, seconds)."""
        start = self.last_before(after)
        frames = ([start] if start is not None else []) + self.changes(after, before)
        total, first = {}, {}
        for i, frame in enumerate(frames):
            begin = max(frame.t, after)
            end = frames[i + 1].t if i + 1 < len(frames) else before
            total[frame.sha1] = total.get(frame.sha1, 0.0) + max(0.0, end - begin)
            first.setdefault(frame.sha1, frame)
        if not total:
            return None, 0.0
        sha1 = max(total, key=total.get)
        return first[sha1], total[sha1]
