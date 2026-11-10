"""Phone link helpers: bring-up, pairing, reconnect and link state checks.
Windows are generous: the Renode seed decides the radio schedule.
"""
from . import proto
from .timeline import phone

PHONE = "66:55:44:33:22:11 (public)"            # g1sim's phone, bound in the seeded settings
ENABLE_AT = 12.0                                # never earlier: the master reboots with a phone from boot
PAIR_WITHIN = 6.0
SESSION_WITHIN = 15.0
RECONNECT_WITHIN = 6.0
LENSES = ("master", "slave")
STATE = ("Connected", "Encrypted", "Bonded", "AttMtu")


def bring_up(tl, at=ENABLE_AT, os=proto.ANDROID, lenses="both", heartbeat_seconds=None):
    """os: one value or a per-lens dict"""
    for lens in (LENSES if lenses == "both" else (lenses,)):
        if heartbeat_seconds is not None:
            tl.at(at, lens, phone.monitor("HeartbeatSeconds %g" % heartbeat_seconds))
        tl.at(at, lens, phone.enable())
        tl.at(at, lens, phone.send(proto.mtu_set()))
        tl.at(at, lens, phone.send(proto.device_info_get(os[lens] if isinstance(os, dict) else os)))


def query_state(tl, t, tag, lenses="both"):
    for prop in STATE:
        tl.at(t, lenses, phone.query(prop, "%s.%s" % (tag, prop)))


def check_state(c, lens, tag, connected=True, encrypted=True, bonded=True, mtu=251):
    expected = {"Connected": connected, "Encrypted": encrypted, "Bonded": bonded, "AttMtu": mtu}
    actual = {prop: c.value("%s.%s" % (tag, prop), lens) for prop in STATE}
    return c.equal(actual, expected, "phone state at %r" % tag, lens)


def check_paired(c, lens, after, within=PAIR_WITHIN):
    before = after + within
    steps = ["connected to ", "ATT MTU 251", "Nordic UART Service:", "pairing: started",
             "pairing: complete, link encrypted, bonded"]
    t, line = after, None
    for step in steps:
        line = c.phone_has(step, lens, t, before)
        if line is None:
            return None
        t = line.t
    c.log_has("Pairing completed: %s, bonded: 1" % PHONE, lens, after=after, before=before + 1.0)
    return line


def check_reconnected(c, lens, after, within=RECONNECT_WITHIN, bonded=True):
    connect = c.phone_has("connected to ", lens, after, after + within)
    if connect is None:
        return None
    if bonded:
        c.phone_has("link encrypted with the bond's key", lens, connect.t, connect.t + PAIR_WITHIN)
        c.phone_lacks("pairing: started", lens, after, connect.t + PAIR_WITHIN)
    else:
        c.phone_has("the lens has no key for this phone (0x06): bond forgotten", lens, connect.t,
                    connect.t + PAIR_WITHIN)
        c.phone_has("pairing: complete, link encrypted, bonded", lens, connect.t, connect.t + PAIR_WITHIN)
        c.log_has("Pairing completed: %s, bonded: 1" % PHONE, lens, after=connect.t, before=connect.t + PAIR_WITHIN + 1)
    c.phone_has("notifications on", lens, connect.t, connect.t + PAIR_WITHIN)
    return connect


def check_session(c, lens, after, within=SESSION_WITHIN):
    """F5 11 may not come on a quick reconnect: send 4D FB, as the app does."""
    return c.packet(lens, "rx", b"\xF5\x11", after, after + within)


def check_answered(c, lens, request, reply_prefix, after, within=2.0):
    tx = c.packet(lens, "tx", request, after, None)
    if tx is None:
        return None, None
    return tx, c.packet(lens, "rx", reply_prefix, tx.t, tx.t + within)


def event_names(run, lens, after, count, before=None, skip=("paired",)):
    names = [name for _, name, _ in proto.events(run.log.packets_of(lens, "rx", after, before))]
    return [name for name in names if name not in skip][:count]


ESB_SYNC_FAILED = "sync to slave failed"


def check_esb(c, after=None, before=None):
    """Under some seeds the ESB link stalls; the runner retries under the next seed."""
    failed = c.run.log.findall(ESB_SYNC_FAILED, "master", "app", after, before)
    if failed:
        c.esb_stalled = True
        return c.fail("the ESB link between the lenses failed (%d '%s' lines from %.2f s on): the radio "
                      "schedule of this seed, image and timeline stalls the link, which the vendor image does "
                      "under other seeds too; the run proves nothing else"
                      % (len(failed), ESB_SYNC_FAILED, failed[0].t), "master", (after, before),
                      "\n".join(repr(l) for l in failed[:3]))
    c.checks += 1
    return True
