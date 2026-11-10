"""What a scenario does to the simulated glasses and when; all scheduled up front (no feedback
loop).
Enable the phone late: a phone from boot makes the master reboot.
"""

PHONE_QUANTUM = "0.00005"      # as g1sim.py --phone
LENS_CHOICES = ("master", "slave", "both")


class Action:

    def __init__(self, commands, desc, query=None, phone=False, lens_free=False):
        self.commands = [commands] if isinstance(commands, str) else list(commands)
        self.desc, self.query, self.phone, self.lens_free = desc, query, phone, lens_free

    def __repr__(self):
        return "<Action %s>" % self.desc


def monitor(command):
    return Action(command, "monitor(%r)" % command)


def query(command, name):
    return Action(command, "query(%r)" % command, query=name)


def emulation(command):
    return Action("emulation " + command, "emulation(%r)" % command, lens_free=True)


def _quote(text):
    return '"%s"' % text.replace("\\", "\\\\").replace('"', '\\"')


def _hex(packet):
    if isinstance(packet, str):
        words = packet.replace(",", " ").split()
        packet = bytes.fromhex("".join(w[2:] if w.lower().startswith("0x") else w.zfill(2) for w in words))
    return bytes(packet).hex().upper()


class phone:
    PERIPHERAL = "sysbus.vcentral"

    @staticmethod
    def enable():
        return Action(phone.PERIPHERAL + " Enabled true", "phone.enable()", phone=True)

    @staticmethod
    def disable():
        return Action(phone.PERIPHERAL + " Enabled false", "phone.disable()")

    @staticmethod
    def send(packet):
        text = _hex(packet)
        return Action('%s SendPacket "%s"' % (phone.PERIPHERAL, text), "phone.send(%s)" % text)

    @staticmethod
    def monitor(command):
        return Action("%s %s" % (phone.PERIPHERAL, command), "phone.monitor(%r)" % command)

    @staticmethod
    def query(prop, name):
        return query("%s %s" % (phone.PERIPHERAL, prop), name)


class touch:
    """Ignored until the glasses are worn: play imu.gesture("don") first."""
    PERIPHERAL = "sysbus.twim2.touch"

    @staticmethod
    def tap(milliseconds=None):
        arg = "" if milliseconds is None else " %d" % milliseconds
        return Action(touch.PERIPHERAL + " Tap" + arg, "touch.tap(%s)" % (milliseconds or ""))

    @staticmethod
    def press():
        return Action(touch.PERIPHERAL + " Press", "touch.press()")

    @staticmethod
    def release():
        return Action(touch.PERIPHERAL + " Release", "touch.release()")


class imu:
    PERIPHERAL = "sysbus.twim2.lsm6dso"

    @staticmethod
    def gesture(name):
        return Action("%s PlayGesture %s" % (imu.PERIPHERAL, _quote(name)), "imu.gesture(%r)" % name)

    @staticmethod
    def stop():
        return Action(imu.PERIPHERAL + " StopGesture", "imu.stop()")

    @staticmethod
    def set(ax, ay, az):
        return Action(["%s Acceleration%s %s" % (imu.PERIPHERAL, axis, value)
                       for axis, value in (("X", ax), ("Y", ay), ("Z", az))],
                      "imu.set(%s, %s, %s)" % (ax, ay, az))


class pmic:
    PERIPHERAL = "sysbus.twim1.npm1300"

    @staticmethod
    def set(prop, value):
        if isinstance(value, bool):
            value = "true" if value else "false"
        return Action("%s %s %s" % (pmic.PERIPHERAL, prop, value), "pmic.set(%s, %s)" % (prop, value))


class light:
    PERIPHERAL = "sysbus.twim1.opt3001"

    @staticmethod
    def lux(value):
        return Action("%s Lux %s" % (light.PERIPHERAL, value), "light.lux(%s)" % value)


class nfc:
    PERIPHERAL = "sysbus.twim1.st25dv"

    @staticmethod
    def field(on):
        return Action("%s RfField %s" % (nfc.PERIPHERAL, "true" if on else "false"), "nfc.field(%s)" % on)

    @staticmethod
    def enable_mailbox():
        """The firmware never enables fast-transfer mode; mailbox() needs this."""
        return Action(nfc.PERIPHERAL + " RfEnableMailbox", "nfc.enable_mailbox()")

    @staticmethod
    def mailbox(packet):
        text = _hex(packet)
        return Action('%s RfPutMailboxMessage "%s"' % (nfc.PERIPHERAL, text), "nfc.mailbox(%s)" % text)


class pdm:
    PERIPHERAL = "sysbus.pdm0"

    @staticmethod
    def sine(amplitude=8000, frequency_hz=1000):
        return Action("%s ConfigureSine %d %d" % (pdm.PERIPHERAL, amplitude, frequency_hz),
                      "pdm.sine(%d, %d)" % (amplitude, frequency_hz))

    @staticmethod
    def silence():
        return Action(pdm.PERIPHERAL + " ConfigureSilence", "pdm.silence()")


class display:
    PERIPHERAL = "spim_a.jbd"

    @staticmethod
    def journal(name="journal"):
        """Take it before the dashboard floods it (last 1024 commands)."""
        return query(display.PERIPHERAL + " GetJournal", name)

    @staticmethod
    def frame_counter(name="frame_counter"):
        return query(display.PERIPHERAL + " FrameCounter", name)

    @staticmethod
    def fault_wrong_id(on=True):
        return Action("%s FaultWrongId %s" % (display.PERIPHERAL, "true" if on else "false"),
                      "display.fault_wrong_id(%s)" % on)


class Timeline:

    def __init__(self, seconds):
        self.seconds = float(seconds)
        self.events = []
        self._query_names = set()

    def at(self, t, lens, action):
        t = float(t)
        if not 0 <= t < self.seconds:
            raise ValueError("action %s at %s s is outside the run (0 .. %s s)" % (action.desc, t, self.seconds))
        self._add(t, lens, action)
        return self

    def execute(self, lens, action):
        self._add(None, lens, action)
        return self

    def _add(self, t, lens, action):
        if action.lens_free:
            self.events.append((t, None, action))
            return
        if lens not in LENS_CHOICES:
            raise ValueError("lens must be one of %s, not %r" % (", ".join(LENS_CHOICES), lens))
        for one in (("master", "slave") if lens == "both" else (lens,)):
            if action.query:
                key = (action.query, one)
                if key in self._query_names:
                    raise ValueError("query %r used twice on the %s lens" % key)
                self._query_names.add(key)
            self.events.append((t, one, action))

    @property
    def uses_phone(self):
        return any(action.phone for _, _, action in self.events)

    def g1sim_args(self):
        args = []
        if self.uses_phone:
            args += ["--execute", 'emulation SetGlobalQuantum "%s"' % PHONE_QUANTUM]
        events = sorted(self.events, key=lambda e: -1.0 if e[0] is None else e[0])
        for t, lens, action in events:
            lines = []
            if action.query:
                lines.append('echo "@@G1REG begin %s %s"' % (action.query, lens))
            prefix = "slave: " if lens == "slave" else ""
            lines += [prefix + command for command in action.commands]
            if action.query:
                lines.append('echo "@@G1REG end %s %s"' % (action.query, lens))
            for line in lines:
                if t is None:
                    args += ["--execute", line]
                else:
                    args += ["--at", "%s %s" % (_time(t), line)]
        return args

    def describe(self):
        out = []
        for t, lens, action in sorted(self.events, key=lambda e: -1.0 if e[0] is None else e[0]):
            out.append("%8s  %-6s  %s" % ("start" if t is None else "%.3f" % t, lens or "-", action.desc))
        return "\n".join(out)


def _time(t):
    return ("%.6f" % t).rstrip("0").rstrip(".")
