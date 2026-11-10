"""Mic on/off with 0E: the lens that gets 0E 01 streams LC3 as F1. 0E 00/01 does not reset the
sequence byte, and 0E 00 stops the master only.
"""
from collections import Counter

from g1reg import Scenario, link, pdm, phone, proto
from g1reg.log import normalise

ENABLE = link.ENABLE_AT
MIC_ON_1, SILENCE_AT, MIC_OFF_1 = 16.0, 20.0, 23.0
MIC_ON_2, MIC_OFF_2 = 26.0, 29.0
SLAVE_ON, SLAVE_OFF = 31.0, 34.0
SECONDS = 38

REPLY_WITHIN = 1.0
FIRST_PACKET_WITHIN = 1.5
STOP_WITHIN = 1.0
PACKET_BYTES = 202             # F1 seq + 10 x 20 bytes LC3
RATE = (8.5, 11.5)


def audio(run, lens, after=None, before=None):
    return [p for p in run.log.packets_of(lens, "rx", after, before) if p.data[:1] == b"\xF1"]


def seq_gaps(packets):
    return [(i, a.data[1], b.data[1]) for i, (a, b) in enumerate(zip(packets, packets[1:]))
            if (b.data[1] - a.data[1]) % 256 != 1]


def steady_payload(packets):
    """The first packets after a start differ."""
    if not packets:
        return None
    payload, _ = Counter(p.data[2:] for p in packets).most_common(1)[0]
    return payload.hex(" ").upper()


class HwMic(Scenario):
    name = "hw_mic"
    seconds = SECONDS
    description = "0E 01/00 to the master and the slave: F1 stream (202 B, seq +1, 10/s), silence, stop, re-enable"
    frames = False

    def build(self, tl):
        tl.execute("both", pdm.sine(8000, 1000))
        link.bring_up(tl)
        for t, lens, on in ((MIC_ON_1, "master", True), (MIC_OFF_1, "master", False),
                            (MIC_ON_2, "master", True), (MIC_OFF_2, "master", False),
                            (SLAVE_ON, "slave", True), (SLAVE_OFF, "slave", False)):
            tl.at(t, lens, phone.send(proto.mic_set(on)))
        tl.at(SILENCE_AT, "master", pdm.silence())

    def check(self, run):
        c = run.check
        for lens in link.LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            link.check_paired(c, lens, after=ENABLE)
            c.log_lacks("enqueue_dmic num is full", lens=lens)
            c.log_lacks("do_pdm_transfer exec failed", lens=lens)
            c.log_lacks("dmic_read failed", lens=lens)
        c.true(not audio(run, "master", None, MIC_ON_1) and not audio(run, "slave", None, SLAVE_ON),
               "F1 packets before the first 0E 01 (nobody wears the glasses, no screen is up)")

        on1 = self.switch(c, "master", True, MIC_ON_1)
        off1 = self.switch(c, "master", False, MIC_OFF_1)
        on2 = self.switch(c, "master", True, MIC_ON_2)
        off2 = self.switch(c, "master", False, MIC_OFF_2)
        s_on = self.switch(c, "slave", True, SLAVE_ON)
        s_off = self.switch(c, "slave", False, SLAVE_OFF)

        first = self.stream(c, run, "master", on1, off1, MIC_ON_2, "first")
        second = self.stream(c, run, "master", on2, off2, SLAVE_ON, "second")
        c.true(not audio(run, "master", MIC_OFF_2 + 1.5), "F1 from the master after its last 0E 00", "master")

        clock = c.log_has("PDM clock frequency:", "master", after=MIC_ON_1, before=MIC_ON_1 + 3.0)
        if clock is not None:
            c.ref_equal("pdm_clock_line", normalise(clock.text[clock.text.index("PDM clock"):]).strip(),
                        lens="master")
        for t in (MIC_OFF_1, MIC_OFF_2):
            c.log_has("STOP trigger Success", "master", after=t, before=t + 1.5)

        if first and on1 is not None:
            sine = steady_payload([p for p in first if p.t < SILENCE_AT])
            silence = steady_payload([p for p in first if p.t > SILENCE_AT + 0.5])
            c.true(sine != silence, "the LC3 payload did not change when the PDM went silent", "master")
            c.ref_equal("lc3_payload_sine", sine, lens="master", message="steady LC3 payload of the 1 kHz sine")
            c.ref_equal("lc3_payload_silence", silence, lens="master", message="LC3 payload of silence")
            flowing = audio(run, "master", SILENCE_AT + 0.5, MIC_OFF_1)
            rate = len(flowing) / (MIC_OFF_1 - SILENCE_AT - 0.5)
            c.true(RATE[0] <= rate <= RATE[1], "%.1f F1 packets/s while the PDM is silent" % rate, "master")
        if first and second:
            step = (second[0].data[1] - first[-1].data[1]) % 256
            c.note("sequence byte: first stream %d..%d, second stream from %d"
                   % (first[0].data[1], first[-1].data[1], second[0].data[1]))
            c.ref_equal("seq_first_stream_starts_at", first[0].data[1], lens="master")
            c.ref_equal("seq_step_on_reenable", step, lens="master",
                        message="sequence step from the last packet of a stream to the first of the next")

        slave = audio(run, "slave", SLAVE_ON, None)
        if s_on is not None:
            c.true(slave and slave[0].t <= s_on.t + FIRST_PACKET_WITHIN,
                   "no F1 from the slave within %.1f s of 0E C9 01" % FIRST_PACKET_WITHIN, "slave",
                   (s_on.t, s_on.t + FIRST_PACKET_WITHIN))
        if slave:
            c.ref_equal("slave_seq_starts_at", slave[0].data[1], lens="slave")
            c.equal(sorted({len(p.data) for p in slave}), [PACKET_BYTES], "F1 packet sizes", "slave")
            c.equal(seq_gaps(slave), [], "sequence gaps in the slave's stream", "slave")
            if s_on is not None:
                c.ref_equal("lc3_payload_sine_slave", steady_payload([p for p in slave if p.t < SLAVE_OFF]), lens="slave")
        if s_off is not None:
            after_stop = audio(run, "slave", s_off.t + STOP_WITHIN + 0.5)
            c.ref_equal("slave_streams_after_0E00", len(after_stop) > 0, lens="slave",
                        message="the slave still streams after 0E C9 00 (dmic_stream_stop acts on the master only)")

    @staticmethod
    def switch(c, lens, on, t):
        _, reply = link.check_answered(c, lens, proto.mic_set(on), b"\x0E", t, within=REPLY_WITHIN)
        if reply is not None:
            c.ref_equal("reply_0E%02d_%s_%g" % (int(on), lens, t), proto.normalise(reply.data), lens=lens)
            c.equal(reply.data[:3], bytes((0x0E, proto.OK, int(on))), "reply to 0E %02d" % int(on), lens)
        return reply

    @staticmethod
    def stream(c, run, lens, on, off, next_on, label):
        if on is None or off is None:
            return None
        packets = audio(run, lens, on.t, off.t + STOP_WITHIN)
        window = (on.t, off.t + STOP_WITHIN)
        if not c.true(packets, "no F1 packets in the %s stream" % label, lens, window):
            return None
        c.true(packets[0].t <= on.t + FIRST_PACKET_WITHIN, "the %s stream started %.2f s after 0E C9 01"
               % (label, packets[0].t - on.t), lens, window)
        c.equal(sorted({len(p.data) for p in packets}), [PACKET_BYTES], "F1 packet sizes (%s stream)" % label, lens)
        c.equal(seq_gaps(packets), [], "sequence gaps in the %s stream" % label, lens)
        steady = [p for p in packets if on.t + 1.0 <= p.t <= off.t]
        if len(steady) >= 2:
            rate = (len(steady) - 1) / (steady[-1].t - steady[0].t)
            c.true(RATE[0] <= rate <= RATE[1], "%.1f F1 packets/s in the %s stream" % (rate, label), lens, window)
            c.ref_close("rate_%s" % label, round(rate, 1), abs_tol=1.0, lens=lens, message="F1 packets per second")
        late = audio(run, lens, off.t + STOP_WITHIN, next_on)
        c.equal([p.data[1] for p in late], [], "F1 packets more than %.1f s after 0E C9 00 (%s stream)"
                % (STOP_WITHIN, label), lens)
        return packets


hw_mic = HwMic()
