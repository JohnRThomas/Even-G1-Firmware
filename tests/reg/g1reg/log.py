"""Parse the Renode log of a g1sim run.
UART time = previous time + printed delta (the absolute value has 3 significant digits).
UART output is not line-atomic: find(loose=True) accepts a marker split by another thread.
"""
import bisect
import re

MACHINES = {"g1": "master", "g1_slave": "slave"}
CORES = {"uart0": "app", "uart_net": "net"}
LENSES = ("master", "slave")

# differs between builds of one version
NORMALISE = [
    (re.compile(r"Commit:[0-9A-Za-z]+"), "Commit:<commit>"),
    (re.compile(r"Build Time:[^\]]*"), "Build Time:<time>"),
    (re.compile(r"\b\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\b"), "<build time>"),
    (re.compile(r"\[\d\d:\d\d:\d\d\.\d{3},\d{3}\]"), "[<uptime>]"),
    (re.compile(r"\[\d+(?:;\d+)*m"), ""),
]

LOOSE_MIN_PIECE = 4
LOOSE_MAX_GAP = 400

FATAL_PATTERNS = [
    "ASSERTION FAIL",
    "ZEPHYR FATAL ERROR",
    ">>> ZEPHYR FATAL",
    "watch dog reset",
    "bt hci cmd send sync failed",
    "Kernel panic",
    "HardFault",
]
BOOT_BANNER = "*** Booting nRF Connect SDK"

QUERY_MARK = "@@G1REG"

_RENODE_LINE = re.compile(r"^\d\d:\d\d:\d\d\.\d+ \[(\w+)\] (.*)$")
_LOG_RECORD = re.compile(r"\d\d:\d\d:\d\d\.\d+ \[\w+\] [^\n]*\n")
_PERIPHERAL = re.compile(r"^(?:(g1|g1_slave)/)?([\w.]+): (.*)$")
_UART_TEXT = re.compile(r"^\[host:[^|]*\|virt:\s*([\d.]+)\s*([a-zµ]*s) \(\+([\d.]+)\s*([a-zµ]*s)\)\] ?(.*)$")
_PHONE = re.compile(r"^\s*([\d.]+)s  (tx|rx) ([0-9A-F ]+)$")
_PHONE_SAYS = re.compile(r"^\s*([\d.]+)s  (.*)$")
# Renode output can run onto an echo line without a newline.
_QUERY = re.compile(r"^%s (begin|end) (\S+) (master|slave)(?=$|\d\d:\d\d:\d\d)" % QUERY_MARK)
_SI = {"ns": 1e-9, "us": 1e-6, "µs": 1e-6, "ms": 1e-3, "s": 1.0, "ks": 1e3, "Ms": 1e6}


def normalise(text):
    for pattern, replacement in NORMALISE:
        text = pattern.sub(replacement, text)
    return text


class UartLine:
    __slots__ = ("lens", "core", "t", "text", "index")

    def __init__(self, lens, core, t, text, index):
        self.lens, self.core, self.t, self.text, self.index = lens, core, t, text, index

    def __repr__(self):
        return "%s/%s %.3f s: %s" % (self.lens, self.core, self.t, self.text)


class LooseMatch:
    __slots__ = ("lens", "core", "t", "text", "index", "loose")

    def __init__(self, lens, core, t, text, index):
        self.lens, self.core, self.t, self.text, self.index = lens, core, t, text, index
        self.loose = True

    def __repr__(self):
        return "%s/%s %.3f s (split by other output): %s" % (self.lens, self.core, self.t, self.text)


class Packet:
    __slots__ = ("t", "lens", "dir", "data", "index")

    def __init__(self, t, lens, direction, data, index):
        self.t, self.lens, self.dir, self.data, self.index = t, lens, direction, data, index

    @property
    def hex(self):
        return self.data.hex(" ").upper()

    def __repr__(self):
        return "%s %.2f s %s %s" % (self.lens, self.t, self.dir, self.hex)


class PhoneLine:
    __slots__ = ("t", "lens", "text", "index")

    def __init__(self, t, lens, text, index):
        self.t, self.lens, self.text, self.index = t, lens, text, index

    def __repr__(self):
        return "%s phone %.2f s: %s" % (self.lens, self.t, self.text)


class ModelLine:
    __slots__ = ("lens", "peripheral", "level", "text", "index")

    def __init__(self, lens, peripheral, level, text, index):
        self.lens, self.peripheral, self.level, self.text, self.index = lens, peripheral, level, text, index

    def __repr__(self):
        return "%s/%s [%s] %s" % (self.lens, self.peripheral, self.level, self.text)


def _si(value, unit):
    scale = _SI.get(unit, 1.0)
    decimals = len(value.split(".")[1]) if "." in value else 0
    return float(value) * scale, 0.5 * 10 ** -decimals * scale


def _matches(pattern, text):
    if isinstance(pattern, str):
        return pattern in text
    return pattern.search(text) is not None


def describe(pattern):
    return repr(pattern) if isinstance(pattern, str) else "/%s/" % pattern.pattern


class Log:

    def __init__(self, text):
        self.text = text
        self.lines = text.split("\n")
        self.uart = []
        self.packets = []
        self.phone = []
        self.model = []
        self.queries = {}
        self.errors_cs = []
        self.completed = False
        self._parse()

    @classmethod
    def load(cls, path):
        with open(path, encoding="utf-8", errors="replace", newline="\n") as f:
            return cls(f.read())

    def _parse(self):
        last_time = {}
        open_query = None
        for index, raw in enumerate(self.lines):
            line = raw.replace("\r", "")
            if "error CS" in line:
                self.errors_cs.append(line)
            if line.startswith("Renode is quitting"):
                self.completed = True
            query = _QUERY.match(line)
            if query:
                kind, name, lens = query.groups()
                if kind == "begin":
                    open_query = (name, lens)
                    self.queries.setdefault(name, {})[lens] = ""
                else:
                    open_query = None
                continue
            renode = _RENODE_LINE.match(line)
            if not renode:
                if open_query is not None:
                    name, lens = open_query
                    previous = self.queries[name][lens]
                    self.queries[name][lens] = previous + ("\n" if previous else "") + line
                continue
            level, rest = renode.groups()
            peripheral = _PERIPHERAL.match(rest)
            if not peripheral:
                continue
            machine, name, message = peripheral.groups()
            lens = MACHINES.get(machine or "g1")
            core = CORES.get(name)
            if core:
                uart = _UART_TEXT.match(message)
                if uart:
                    value, unit, delta, delta_unit, text = uart.groups()
                    absolute, slack = _si(value, unit)
                    key = (lens, core)
                    t = absolute
                    if key in last_time:
                        guess = last_time[key] + _si(delta, delta_unit)[0]
                        if abs(guess - absolute) <= slack + 1e-9:
                            t = guess
                    last_time[key] = t
                    self.uart.append(UartLine(lens, core, t, text, index))
                    continue
            if name in ("vcentral", "vcentral_g2"):
                phone = _PHONE.match(message)
                if phone:
                    t, direction, data = phone.groups()
                    self.packets.append(Packet(float(t), lens, direction, bytes.fromhex(data), index))
                    continue
                says = _PHONE_SAYS.match(message)
                if says:
                    self.phone.append(PhoneLine(float(says.group(1)), lens, says.group(2), index))
            self.model.append(ModelLine(lens, name, level, message, index))
        if not self.completed:
            # Renode's last words can be cut by a log record printed at the same moment.
            self.completed = "Renode is quitting" in _LOG_RECORD.sub("", self.text)

    def lines_of(self, lens=None, core="app", after=None, before=None):
        return [l for l in self.uart
                if (lens is None or l.lens == lens) and (core is None or l.core == core)
                and (after is None or l.t >= after) and (before is None or l.t <= before)]

    def find(self, pattern, lens=None, core="app", after=None, before=None, loose=False):
        candidates = self.lines_of(lens, core, after, before)
        for line in candidates:
            if _matches(pattern, line.text):
                return line
        if loose and isinstance(pattern, str) and len(pattern) >= 2 * LOOSE_MIN_PIECE:
            return self._find_split(pattern, candidates)
        return None

    def findall(self, pattern, lens=None, core="app", after=None, before=None):
        return [l for l in self.lines_of(lens, core, after, before) if _matches(pattern, l.text)]

    def _find_split(self, marker, candidates):
        groups = {}
        for line in candidates:
            groups.setdefault((line.lens, line.core), []).append(line)
        best = None
        for (lens, core), lines in groups.items():
            joined, starts = "", []
            for line in lines:
                starts.append(len(joined))
                joined += line.text + "\n"
            line_starts = set(starts)
            for cut in range(LOOSE_MIN_PIECE, len(marker) - LOOSE_MIN_PIECE + 1):
                head, tail = marker[:cut], marker[cut:]
                pos = joined.find(head)
                while pos >= 0:
                    # The interrupting thread prints whole lines: the rest resumes at a line start.
                    limit = pos + len(head) + LOOSE_MAX_GAP + len(tail)
                    end = joined.find(tail, pos + len(head), limit)
                    while end >= 0 and end not in line_starts:
                        end = joined.find(tail, end + 1, limit)
                    if end >= 0:
                        last = bisect.bisect_right(starts, end) - 1
                        first = bisect.bisect_right(starts, pos) - 1
                        line = lines[last]
                        if best is None or line.t < best.t:
                            span = joined[starts[first]:end + len(tail)].replace("\n", " | ")
                            best = LooseMatch(lens, core, line.t, span, line.index)
                        break
                    pos = joined.find(head, pos + 1)
        return best

    def boots(self, lens):
        return self.findall(BOOT_BANNER, lens=lens, core="app")

    def fatal(self, lens=None, after=None, before=None, patterns=None):
        patterns = FATAL_PATTERNS if patterns is None else patterns
        return [l for l in self.lines_of(lens, None, after, before)
                if any(_matches(p, l.text) for p in patterns)]

    def model_lines(self, pattern=None, lens=None, peripheral=None):
        return [m for m in self.model
                if (lens is None or m.lens == lens)
                and (peripheral is None or peripheral in m.peripheral)
                and (pattern is None or _matches(pattern, m.text))]

    def phone_lines(self, pattern=None, lens=None, after=None, before=None):
        return [p for p in self.phone
                if (lens is None or p.lens == lens) and (pattern is None or _matches(pattern, p.text))
                and (after is None or p.t >= after) and (before is None or p.t <= before)]

    def packets_of(self, lens=None, direction=None, after=None, before=None):
        return [p for p in self.packets
                if (lens is None or p.lens == lens) and (direction is None or p.dir == direction)
                and (after is None or p.t >= after) and (before is None or p.t <= before)]

    def query(self, name, lens):
        return self.queries.get(name, {}).get(lens)

    def tail(self, count=25):
        return "\n".join(l.replace("\r", "") for l in self.lines[-count:])


def parse_value(text):
    if text is None:
        return None
    value = text.strip()
    if value in ("True", "False"):
        return value == "True"
    try:
        return int(value, 0)
    except ValueError:
        pass
    try:
        return float(value)
    except ValueError:
        return value
