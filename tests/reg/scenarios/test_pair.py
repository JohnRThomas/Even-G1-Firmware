"""Phone on at 12 s: both lenses pair, bond and announce the session."""
from g1reg import Scenario, link, proto
from g1reg.log import normalise

SECONDS = 30
STATE_AT = 29.0
FIRST_REPLY_WITHIN = 4.0
EVENTS_AFTER_SESSION = 3


class Pair(Scenario):
    name = "pair"
    seconds = SECONDS
    description = "phone on at 12 s: both lenses pair and bond, MTU 251, 4D C9, 2C reply, F5 11 and state events"
    frames = False

    def build(self, tl):
        link.bring_up(tl)
        link.query_state(tl, STATE_AT, "end")

    def check(self, run):
        c = run.check
        enable = link.ENABLE_AT
        for lens in link.LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            c.log_lacks("disconnect because invalid mac", lens=lens)
            c.phone_lacks("disconnected", lens)
            c.phone_lacks("pairing failed", lens)
            c.phone_lacks("link dropped", lens)
            c.phone_has("connected to ", lens, enable, enable + 2.0)

            paired = link.check_paired(c, lens, after=enable)
            mtu = c.log_has("Updated MTU: TX: 251 RX: 498 bytes", lens, after=enable, before=enable + link.PAIR_WITHIN)
            if mtu:
                c.ref_equal("mtu_line_" + lens, normalise(mtu.text[mtu.text.index("Updated MTU"):]), lens=lens)

            # No reply before pairing; the phone queues packets until then.
            first = c.packet(lens, "rx", b"", enable, enable + FIRST_REPLY_WITHIN)
            if first is not None and paired is not None:
                c.true(first.t >= paired.t, "a reply at %.2f s, before the pairing completed at %.2f s"
                       % (first.t, paired.t), lens)
                c.ref_close("first_reply_after_enable_" + lens, round(first.t - enable, 2), abs_tol=1.5, lens=lens,
                            message="seconds from phone on to the first reply")

            _, mtu_reply = link.check_answered(c, lens, proto.mtu_set(), b"\x4D\xC9", enable, within=1.0)
            if mtu_reply:
                c.ref_equal("mtu_reply_" + lens, proto.normalise(mtu_reply.data), lens=lens)
            _, info = link.check_answered(c, lens, proto.device_info_get(), b"\x2C\x66", enable, within=1.0)
            if info:
                c.ref_equal("device_info_" + lens, proto.normalise(info.data), lens=lens)

            session = link.check_session(c, lens, enable)
            if session is not None:
                if paired is not None:
                    c.true(session.t > paired.t, "F5 11 before the pairing completed", lens)
                names = link.event_names(run, lens, session.t + 0.001, EVENTS_AFTER_SESSION)
                c.ref_equal("events_after_session_" + lens, names, lens=lens, message="state events after F5 11")
                c.ref_equal("session_reply_" + lens, proto.normalise(session.data), lens=lens)

            link.check_state(c, lens, "end")


pair = Pair()
