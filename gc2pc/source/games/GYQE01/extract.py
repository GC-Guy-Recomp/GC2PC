"""Mario Superstar Baseball (GYQE01): the three code modules (menus/game/challenge .rel) are stored LZ-compressed
inside files/aaaa.dat.  Offsets/sizes as documented by the mssbdecomp project (roeming/mssbdecomp, CC0).
The bit stream is a sequence of big-endian 32-bit words consumed from the low bit upward:
  1 + 8 bits            -> literal byte
  0 + lookback + length -> copy (length+2) bytes from (out_pos - 1 - lookback)"""
import os

MODULES = [  # name, offset, compressed size, uncompressed size, lookback bits, length bits
    ('menus.rel', 0x800, 0x5A818, 0x1027E4, 0xb, 0x4),
    ('game.rel', 0x5B800, 0xF4450, 0x2220F8, 0xb, 0x4),
    ('challenge.rel', 0x150000, 0x271C0, 0x5912C, 0xb, 0x4),
]


def lz_decompress(src, size, lb_bits, len_bits):
    out = bytearray()
    pos = 0; buf = 0; nbits = 0
    n = len(src)

    def bits(k):
        nonlocal pos, buf, nbits
        if k <= nbits:
            v = buf & ((1 << k) - 1); buf >>= k; nbits -= k; return v
        w = int.from_bytes(src[pos:pos + 4], 'big') if pos + 4 <= n else int.from_bytes(src[pos:].ljust(4, b'\0'), 'big')
        pos += 4
        need = k - nbits
        v = buf << need
        nbits = 32 - need
        v |= w & (0xffffffff >> nbits)
        buf = w >> need
        return v

    while len(out) < size:
        if bits(1):
            out.append(bits(8))
        else:
            back = bits(lb_bits); ln = bits(len_bits) + 2
            if back >= len(out): raise ValueError('bad lookback')
            for _ in range(ln):
                out.append(out[-1 - back])
    return bytes(out[:size])


def extract(disc_dir, stage):
    """Writes the decompressed modules into stage/; returns their paths."""
    src = open(os.path.join(disc_dir, 'files', 'aaaa.dat'), 'rb').read()
    paths = []
    for name, off, csz, usz, lb, lnb in MODULES:
        dst = os.path.join(stage, name)
        if not (os.path.exists(dst) and os.path.getsize(dst) == usz):
            open(dst, 'wb').write(lz_decompress(src[off:off + csz], usz, lb, lnb))
        paths.append(dst)
    return paths


if __name__ == '__main__':
    import sys, hashlib
    out = extract(sys.argv[1], sys.argv[2])
    for p in out: print(p, hashlib.sha1(open(p, 'rb').read()).hexdigest())
