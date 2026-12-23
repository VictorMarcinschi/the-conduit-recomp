# Contact sheet of surveyed textures without PIL: sheet.py <out.png> <cell> <cols> <png>...
# Prints "row col file" for each cell.
import struct
import sys
import zlib


def read_png(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n'
    pos, idat, w, h, ct = 8, b'', 0, 0, 6
    while pos < len(d):
        n, typ = struct.unpack('>I4s', d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + n]
        if typ == b'IHDR':
            w, h, bd, ct = struct.unpack('>IIBB', body[:10])
            assert bd == 8 and ct in (2, 6)
        elif typ == b'IDAT':
            idat += body
        pos += 12 + n
    bpp = 4 if ct == 6 else 3
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(w * h * 4)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        prev = line
        if bpp == 4:
            out[y * w * 4:(y + 1) * w * 4] = line
        else:
            for x in range(w):
                out[(y * w + x) * 4:(y * w + x) * 4 + 4] = line[x * 3:x * 3 + 3] + b'\xff'
    return w, h, out


def write_png(path, w, h, rgb):
    def chunk(t, b):
        return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xFFFFFFFF)
    raw = b''.join(b'\x00' + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def main():
    out, cell, cols = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    files = sys.argv[4:]
    rows = (len(files) + cols - 1) // cols
    pad = 4
    W, H = cols * (cell + pad) + pad, rows * (cell + pad) + pad
    img = bytearray(b'\x30' * (W * H * 3))
    for i, f in enumerate(files):
        w, h, px = read_png(f)
        r, c = divmod(i, cols)
        x0, y0 = pad + c * (cell + pad), pad + r * (cell + pad)
        for y in range(cell):
            sy = y * h // cell
            for x in range(cell):
                sx = x * w // cell
                o = (sy * w + sx) * 4
                a = px[o + 3] / 255.0
                chk = 96 if ((x >> 3) + (y >> 3)) & 1 else 64  # alpha shows as a checker
                q = ((y0 + y) * W + x0 + x) * 3
                img[q] = int(px[o] * a + chk * (1 - a))
                img[q + 1] = int(px[o + 1] * a + chk * (1 - a))
                img[q + 2] = int(px[o + 2] * a + chk * (1 - a))
        print(r, c, f.replace('\\', '/').split('/')[-1])
    write_png(out, W, H, img)


main()
