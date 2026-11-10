"""Panel images (640x480, one byte per pixel, values 0..15): compare, PPM and PNG."""
import struct
import zlib

WIDTH, HEIGHT = 640, 480
FRAMEBUFFER_BYTES = WIDTH * HEIGHT // 2

# left pixel in the high nibble
_HIGH = bytes(b >> 4 for b in range(256))
_LOW = bytes(b & 0x0F for b in range(256))
_TO_GREY = bytes(min(v, 15) * 17 for v in range(256))
_FROM_GREY = bytes((g + 8) // 17 for g in range(256))


def unpack_framebuffer(framebuffer):
    if len(framebuffer) != FRAMEBUFFER_BYTES:
        raise ValueError("framebuffer is %d bytes, expected %d" % (len(framebuffer), FRAMEBUFFER_BYTES))
    pixels = bytearray(WIDTH * HEIGHT)
    pixels[0::2] = framebuffer.translate(_HIGH)
    pixels[1::2] = framebuffer.translate(_LOW)
    return bytes(pixels)


def lit(pixels):
    return len(pixels) - pixels.count(0)


def crop(pixels, x, y, w, h, width=WIDTH):
    return b"".join(pixels[(y + row) * width + x:(y + row) * width + x + w] for row in range(h))


def diff_pixels(a, b, region=None):
    if region:
        a, b = crop(a, *region), crop(b, *region)
        width = region[2]
    else:
        width = WIDTH
    if len(a) != len(b):
        raise ValueError("images differ in size")
    if a == b:
        return 0
    count = 0
    for start in range(0, len(a), width):
        row_a, row_b = a[start:start + width], b[start:start + width]
        if row_a != row_b:
            count += sum(1 for p, q in zip(row_a, row_b) if p != q)
    return count


def diff_box(a, b, width=WIDTH):
    rows = [y for y in range(len(a) // width) if a[y * width:(y + 1) * width] != b[y * width:(y + 1) * width]]
    if not rows:
        return None
    xs = [x for y in rows for x in range(width) if a[y * width + x] != b[y * width + x]]
    return min(xs), rows[0], max(xs) - min(xs) + 1, rows[-1] - rows[0] + 1


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            pos = data.index(b"\n", pos) + 1
            continue
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[pos:end])
        pos = end
    magic, width, height = fields[0], int(fields[1]), int(fields[2])
    body = data[pos + 1:]
    if magic == b"P6":
        body = body[0:width * height * 3:3]
    elif magic != b"P5":
        raise ValueError("%s: not a binary PPM/PGM" % path)
    return width, height, bytes(body[:width * height]).translate(_FROM_GREY)


def write_ppm(path, pixels, width=WIDTH, height=HEIGHT):
    with open(path, "wb") as f:
        f.write(b"P5\n%d %d\n255\n" % (width, height))
        f.write(pixels.translate(_TO_GREY))


def _chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def _write_png(path, width, height, colour_type, rows):
    raw = b"".join(b"\x00" + row for row in rows)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, colour_type, 0, 0, 0)))
        f.write(_chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(_chunk(b"IEND", b""))


def write_png(path, pixels, width=WIDTH, height=HEIGHT):
    grey = pixels.translate(_TO_GREY)
    _write_png(path, width, height, 0, [grey[y * width:(y + 1) * width] for y in range(height)])


def read_png(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("%s: not a PNG" % path)
    pos, idat, header = 8, [], None
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        pos += 12 + length
    width, height, depth, colour_type, _, _, interlace = header
    channels = {0: 1, 2: 3, 4: 2, 6: 4}.get(colour_type)
    if depth != 8 or channels is None or interlace:
        raise ValueError("%s: only 8-bit, non-interlaced grey/RGB PNGs are read" % path)
    raw = zlib.decompress(b"".join(idat))
    stride = width * channels
    previous = bytearray(stride)
    out = bytearray()
    for y in range(height):
        kind = raw[y * (stride + 1)]
        row = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride if kind else 0):
            left = row[i - channels] if i >= channels else 0
            up = previous[i]
            corner = previous[i - channels] if i >= channels else 0
            if kind == 1:
                row[i] = (row[i] + left) & 0xFF
            elif kind == 2:
                row[i] = (row[i] + up) & 0xFF
            elif kind == 3:
                row[i] = (row[i] + (left + up) // 2) & 0xFF
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                row[i] = (row[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 0xFF
        out += row[0::channels]
        previous = row
    return width, height, bytes(out).translate(_FROM_GREY)


def write_side_by_side(path, actual, reference, width=WIDTH, height=HEIGHT):
    """Panels: actual, reference, diff (differences in red)."""
    gap = b"\x00\x00\xc0" * 8
    rows = []
    for y in range(height):
        a = actual[y * width:(y + 1) * width]
        r = reference[y * width:(y + 1) * width]
        grey_a = a.translate(_TO_GREY)
        grey_r = r.translate(_TO_GREY)
        left = bytes(c for g in grey_a for c in (g, g, g))
        middle = bytes(c for g in grey_r for c in (g, g, g))
        if a == r:
            right = bytes(c for g in grey_a for c in (g // 3, g // 3, g // 3))
        else:
            right = b"".join(b"\xff\x00\x00" if p != q else bytes((g // 3,) * 3)
                             for p, q, g in zip(a, r, grey_a))
        rows.append(left + gap + middle + gap + right)
    _write_png(path, width * 3 + 16, height, 2, rows)
