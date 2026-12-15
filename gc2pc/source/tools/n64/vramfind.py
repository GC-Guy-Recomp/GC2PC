import struct, collections
def find_vram(f):
    """Load address of a code file: its jal targets must land on its function starts (an addiu sp,sp,-N after a jr ra)."""
    n = len(f) // 4
    w = struct.unpack_from('>%dI' % n, f, 0)
    starts = []
    for i in range(2, n):
        if (w[i] & 0xFFFF8000) == 0x27BD8000 and w[i-2] == 0x03E00008: starts.append(i*4)
    if len(starts) < 4: return None, 0
    tg = [(x & 0x3FFFFFF) << 2 | 0x80000000 for x in w if (x >> 26) == 3]
    if len(tg) < 8: return None, 0
    cnt = collections.Counter(tg)
    common = [t for t, _ in cnt.most_common(60)]
    hist = collections.Counter()
    for t in common:
        for s in starts: 
            v = t - s
            if 0x80000000 <= v < 0x80800000: hist[v] += 1
    v, c = hist.most_common(1)[0]
    sset = set(starts)
    score = sum(1 for t in tg if (t - v) in sset)
    return v, score / len(tg)
