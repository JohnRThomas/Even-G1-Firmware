"""Upload a 576x136 1-bpp BMP with 0x15, show it with 16 <CRC>, hide it with 0x18."""
import struct

from g1reg import Scenario, imu, lit_between, link, phone, proto

SECONDS = 37
DON_AT = 8.0
HEAD_DOWN_AT = 14.0             # so the dashboard isn't drawn under the bitmap
KEEPALIVE = (22.0, 32.0)
UPLOAD_AT = 17.0
PACKET_GAP = 0.1                # file queue holds 30 packets
COMPLETE_AT = 23.0
SHOW_AT = 24.0
HIDE_AT = 31.0
SETTLE = 0.5
LENSES = link.LENSES

WIDTH, HEIGHT = 576, 136
PAD = 2                         # QSPI rejects writes not a multiple of 4 bytes


def bitmap_lit():
    """Asymmetric test picture, so a flipped or shifted image differs; y from the top."""
    lit = set()
    for x in range(WIDTH):
        for y in (0, 1, HEIGHT - 2, HEIGHT - 1):
            lit.add((x, y))
    for y in range(HEIGHT):
        for x in (0, 1, WIDTH - 2, WIDTH - 1):
            lit.add((x, y))
    for y in range(8, 48):
        for x in range(8, 48):
            lit.add((x, y))
    for i in range(116):
        lit.update({(60 + i, 10 + i), (61 + i, 10 + i)})
    for cy in range(8):
        for cx in range(16):
            if (cx + cy) % 2 == 0:
                for y in range(8 + cy * 8, 16 + cy * 8):
                    for x in range(220 + cx * 8, 228 + cx * 8):
                        lit.add((x, y))
    for i in range(10):
        for y in range(10 + 12 * i, 16 + 12 * i):
            for x in range(380, 400 + 15 * i):
                lit.add((x, y))
    for y in range(112, 128):
        for x in range(552, 568):
            lit.add((x, y))
    return lit


def bmp_file(lit, pad=PAD):
    """The firmware inverts bits: a lit pixel is a 0 bit."""
    rows = []
    for y in range(HEIGHT - 1, -1, -1):
        row = bytearray(b"\xFF" * (WIDTH // 8))
        for x in range(WIDTH):
            if (x, y) in lit:
                row[x // 8] &= ~(0x80 >> (x % 8))
        rows.append(bytes(row))
    pixels = b"".join(rows)
    header = b"BM" + struct.pack("<IHHI", 62 + len(pixels) + pad, 0, 0, 62)
    header += struct.pack("<IiiHHIIiiII", 40, WIDTH, HEIGHT, 1, 1, 0, len(pixels), 0, 0, 2, 0)
    header += b"\x00\x00\x00\x00\xFF\xFF\xFF\x00"
    return header + pixels + b"\x00" * pad


LIT = bitmap_lit()
FILE = bmp_file(LIT)
CRC = proto.crc32_xz(proto.BITMAP_ADDRESS + FILE)


def find_bitmap(frame):
    """Found by its top border."""
    pixels = frame.pixels
    for y in range(480 - HEIGHT + 1):
        x = pixels[y * 640:(y + 1) * 640].find(b"\x0f" * WIDTH)
        if x >= 0:
            return x, y
    return None


def lit_in(frame, x0, y0):
    pixels = frame.pixels
    return {(x, y) for y in range(HEIGHT) for x in range(WIDTH) if pixels[(y0 + y) * 640 + x0 + x]}


def replies(run, lens, cmds, after, before=None, events=()):
    return [proto.normalise(p.data) for p in run.log.packets_of(lens, "rx", after, before)
            if p.data[0] in cmds or (p.data[0] == 0xF5 and p.data[1:2] and p.data[1] in events)]


class Image(Scenario):
    name = "image"
    seconds = SECONDS
    description = "0x15 upload of a 576x136 BMP + 20 0D 0E + 16 CRC to both lenses: C9, the bitmap shown; 0x18 hides it"

    def build(self, tl):
        tl.at(DON_AT, "both", imu.gesture("don"))
        tl.at(HEAD_DOWN_AT, "both", imu.gesture("head_down"))
        link.bring_up(tl, heartbeat_seconds=0)
        for t in KEEPALIVE:
            tl.at(t, "both", phone.send(proto.device_info_get()))
        for i, packet in enumerate(proto.file_upload(FILE)):
            tl.at(UPLOAD_AT + PACKET_GAP * i, "both", phone.send(packet))
        tl.at(COMPLETE_AT, "both", phone.send(proto.file_upload_complete()))
        tl.at(SHOW_AT, "both", phone.send(proto.bitmap_show(CRC)))
        tl.at(HIDE_AT, "both", phone.send(proto.bitmap_hide()))

    def check(self, run):
        c = run.check
        if not link.check_esb(c):
            return
        packets = len(proto.file_upload(FILE))
        for lens in LENSES:
            c.boots(lens, 1)
            c.no_fatal(lens)
            link.check_paired(c, lens, after=link.ENABLE_AT)
            c.phone_lacks("disconnected", lens)
            c.phone_lacks("link dropped", lens)

            sent = [p for p in run.log.packets_of(lens, "tx", UPLOAD_AT - 0.5, COMPLETE_AT) if p.data[:1] == b"\x15"]
            c.equal([p.data[1] for p in sent], [i & 0xFF for i in range(packets)], "0x15 packet indexes sent", lens)
            c.equal(replies(run, lens, (0x15,), UPLOAD_AT), [], "replies to 0x15", lens)
            c.log_lacks("wrong package id", lens=lens)
            c.log_lacks("enqueue_file is full", lens=lens)
            c.log_lacks("Flash write font failed", lens=lens)
            c.equal(len(run.log.findall("try_to_save_file(): crc32_value", lens, "app", UPLOAD_AT, COMPLETE_AT)), 2,
                    "4 KiB blocks written during the upload", lens)
            link.check_answered(c, lens, proto.file_upload_complete(), b"\x20\xC9", COMPLETE_AT - 0.5, within=1.0)
            c.log_has("recv upgrade font success", lens, after=COMPLETE_AT, before=COMPLETE_AT + 1.0)
            c.log_has("crc cal end crc32_value %08X" % CRC, lens, after=COMPLETE_AT, before=SHOW_AT)
            link.check_answered(c, lens, proto.bitmap_show(CRC), proto.bitmap_show(CRC) + b"\xC9", SHOW_AT - 0.5,
                                within=1.0)
            link.check_answered(c, lens, proto.bitmap_hide(), b"\x18\xC9", HIDE_AT - 0.5, within=1.0)
            c.ref_equal("replies_" + lens, replies(run, lens, (0x15, 0x16, 0x18, 0x20), COMPLETE_AT - 0.5,
                                                   HIDE_AT + 3.0, events=(0x00, 0x1E, 0x1F)), lens=lens)

            shown = c.frame_settles(lens, lit_between(len(LIT), 640 * 480), SHOW_AT, HIDE_AT, hold=SETTLE)
            if shown is None:
                continue
            c.true(shown.t < SHOW_AT + 3.0, "the bitmap came up %.2f s after 0x16" % (shown.t - SHOW_AT), lens)
            frame = run.frames[lens].last_before(HIDE_AT - 0.2)
            origin = find_bitmap(frame)
            if not c.true(origin is not None, "no panel row lit over %d pixels (the bitmap's top border): %s"
                          % (WIDTH, frame.describe()), lens):
                continue
            c.ref_equal("bitmap_origin_" + lens, list(origin), lens=lens)
            got = lit_in(frame, *origin)
            missing, extra = LIT - got, got - LIT
            c.true(not missing and not extra, "the bitmap on the panel at %s differs from the one sent: %d pixels "
                   "missing (rows %s), %d extra" % (origin, len(missing), sorted({y for _, y in missing})[:8], len(extra)),
                   lens)
            c.ref_frame("bitmap_" + lens, frame, lens=lens)
            c.frame_holds(lens, lit_between(frame.lit, frame.lit), shown.t + SETTLE, HIDE_AT)

            c.frame_holds(lens, lit_between(0, 0), HIDE_AT + 1.5, SECONDS - 0.5)


image = Image()
