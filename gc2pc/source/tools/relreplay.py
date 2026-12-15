"""T99s: code modules a game builds with its own routine from its own files, found at convert time (no earlier run needed).

Some games keep a code module on the disc in a form only the game itself can read: F-Zero GX's game module is stored
scrambled and packed in a data file (enemy_line/line__.bin); a small plain module (fze.sample.rel) reads it, unscrambles and
unpacks it, and links it.  The runtime used to meet that module for the first time when the game linked it (T99q saved it
for the next conversion: run, convert again, run again).

Here, at convert time only, the prolog of every code module that links modules itself is run in the converter's PowerPC
interpreter (tools/ppcsandbox.py), with the game's main program loaded, on the bytes of the user's own disc.  System calls
the prolog makes are answered by small stand-ins: disc reads come from the extracted disc folder, memory comes from a simple
arena, the clock reads 0.  When the routine hands a module to OSLink, the module's bytes (before linking, exactly as the game
would hand them over) are kept and staged like any module found on the disc; the module is then linked in the interpreter and
the routine carries on (so a module that links further modules is followed too).  Anything the stand-ins cannot answer (a
hardware register, a thread switch) ends that run; what was found until then is kept.

Nothing from a disc is stored in gc2pc; the code that runs is the user's own game, in the converter only.
Off-switch: GC2PC_NO_RELREPLAY=1.
"""
import os, struct, zlib
import ppcsandbox as S

M32 = 0xffffffff
RET = 0x80000100
RET2 = 0x80000200


def rel_size(b):
    try:
        nsec, soff = struct.unpack('>II', b[0x0c:0x14]); reloff, impoff, impsize = struct.unpack('>III', b[0x24:0x30])
        end = max(soff + nsec * 8, impoff + impsize)
        for i in range(nsec):
            o, sz = struct.unpack('>II', b[soff + i * 8:soff + i * 8 + 8])
            if o & ~3: end = max(end, (o & ~3) + sz)
        if not (0 < impsize <= 0x400 and impsize % 8 == 0 and impoff + impsize <= len(b)): return 0
        for i in range(0, impsize, 8):
            p = struct.unpack('>I', b[impoff + i + 4:impoff + i + 8])[0]
            while True:
                if p + 8 > len(b): return 0
                if b[p + 2] == 203: p += 8; break
                p += 8
            end = max(end, p)
        return end if end <= len(b) else 0
    except (struct.error, IndexError): return 0


def sda_regs(sb, entry):
    """r2 / r13 as the main program's start-up code sets them (lis rX,hi / ori|addi rX,rX,lo in the first words)"""
    hi = {}; out = {}
    for k in range(200):
        try: w = sb.ld32(entry + 4 * k)
        except S.Stop: break
        op = w >> 26; rd = (w >> 21) & 31; ra = (w >> 16) & 31; im = w & 0xffff
        if op == 15 and ra == 0 and rd in (2, 13): hi[rd] = (im << 16) & M32
        elif op == 24 and rd == ra and rd in hi: out[rd] = hi[rd] | im
        elif op == 14 and rd == ra and rd in hi: out[rd] = (hi[rd] + S.sx16(im)) & M32
    return out


def link(sb, base, bss, mods, own=None):
    """link the module whose bytes are at base (as OSLink does): section offsets become addresses, relocations against the
    module itself and against the main program (module 0) are applied, and against modules already linked here."""
    b = bytes(sb.mem[sb.pa(base, 0x48):sb.pa(base, 0x48) + 0x48])
    mid, _, _, nsec, soff = struct.unpack('>5I', b[:20]); ver = struct.unpack('>I', b[0x1c:0x20])[0]
    impoff, impsz = struct.unpack('>II', b[0x28:0x30])
    secs = []
    for i in range(nsec):
        o = sb.ld32(base + soff + 8 * i); n = sb.ld32(base + soff + 8 * i + 4)
        if o & ~1: a = (base + (o & ~1)) & M32; sb.st32(base + soff + 8 * i, a | (o & 1))
        elif n: a = bss; bss = (bss + n + 31) & ~31; sb.mem[sb.pa(a, n):sb.pa(a, n) + n] = bytes(n); sb.st32(base + soff + 8 * i, a)
        else: a = 0
        secs.append(a)
    mods[mid] = secs
    for i in range(impsz // 8):
        m = sb.ld32(base + impoff + 8 * i); p = base + sb.ld32(base + impoff + 8 * i + 4)
        if m != 0 and m not in mods: continue
        sec = 0; off = 0
        while True:
            ofs = sb.ld16(p); typ = sb.ld8(p + 2); ts = sb.ld8(p + 3); add = sb.ld32(p + 4); p += 8
            if typ == 203: break
            if typ == 202: sec = ts; off = 0; continue
            off += ofs
            if typ in (0, 201, 204): continue
            P = (secs[sec] + off) & M32
            if m != 0 and ts >= len(mods[m]): continue
            Sv = add if m == 0 else (mods[m][ts] + add) & M32
            if typ == 1: sb.st32(P, Sv)
            elif typ == 2: sb.st32(P, (sb.ld32(P) & 0xfc000003) | (Sv & 0x3fffffc))
            elif typ == 3 or typ == 4: sb.st16(P, Sv & 0xffff)
            elif typ == 5: sb.st16(P, (Sv >> 16) & 0xffff)
            elif typ == 6: sb.st16(P, ((Sv >> 16) + ((Sv >> 15) & 1)) & 0xffff)
            elif typ == 10: sb.st32(P, (sb.ld32(P) & 0xfc000003) | ((Sv - P) & 0x3fffffc))
            elif typ in (11, 12, 13): sb.st32(P, (sb.ld32(P) & 0xffff0003) | ((Sv - P) & 0xfffc))
            elif typ == 26: sb.st32(P, (Sv - P) & M32)
    return mid, secs


class Replay:
    def __init__(s, dol, names, disc, log=print):
        s.sb = sb = S.Sandbox(); s.disc = disc; s.log = log; s.found = []; s.mods = {}
        entry = S.load_dol(sb, dol)
        offs = struct.unpack('>18I', dol[0:72]); addrs = struct.unpack('>18I', dol[0x48:0x90]); sizes = struct.unpack('>18I', dol[0x90:0xd8])
        bss_a, bss_n = struct.unpack('>II', dol[0xd8:0xe0])
        end = max([addrs[i] + sizes[i] for i in range(18) if sizes[i]] + [bss_a + bss_n])
        s.lo = (end + 0x10000 + 31) & ~31; s.hi = 0x81700000; s.heap = 0x81000000
        for k, v in sda_regs(sb, entry).items(): sb.r[k] = v
        s.base_regs = list(sb.r)
        s.files = {}
        for root, _, fs in os.walk(os.path.join(disc, 'files')):
            for f in fs:
                p = os.path.join(root, f); rel = os.path.relpath(p, os.path.join(disc, 'files')).replace(os.sep, '/')
                s.files[rel.lower()] = p
        s.handles = {}
        st = {}
        def stub(nm, fn):
            a = names.get(nm)
            if a: st[a] = fn
        def ret(v): sb.r[3] = v & M32
        def cstr(a):
            out = bytearray()
            while len(out) < 256:
                c = sb.ld8(a + len(out))
                if not c: break
                out.append(c)
            return out.decode('latin-1')
        def dvdopen(sb_):
            path = cstr(sb.r[3]).lstrip('/').replace('\\', '/').lower(); fi = sb.r[4]
            p = s.files.get(path)
            if not p: return ret(0)
            n = os.path.getsize(p); s.handles[fi] = p
            sb.st32(fi + 0x30, 0); sb.st32(fi + 0x34, n); sb.st32(fi + 0x0c, 0); ret(1)
        def readinto(fi, buf, n, off):
            p = s.handles.get(fi)
            if p is None: raise S.Stop(f'read of a file not opened here ({fi:08x})')
            with open(p, 'rb') as f: f.seek(off); d = f.read(n)
            d = d.ljust(n, b'\0'); sb.load(buf, d); return n
        def dvdread(sb_): ret(readinto(sb.r[3], sb.r[4], sb.r[5], sb.r[6]))
        def dvdreadasync(sb_):
            fi, cb = sb.r[3], sb.r[7]; n = readinto(fi, sb.r[4], sb.r[5], sb.r[6]); sb.st32(fi + 0x0c, 0)
            if cb: s.nested(cb, (n, fi))
            ret(1)
        def alloc_hi(sb_):
            n, al = sb.r[3], max(sb.r[4], 4); s.hi = (s.hi - n) & ~(al - 1) & M32; ret(s.hi)
        def alloc_lo(sb_):
            n, al = sb.r[3], max(sb.r[4], 4); a = (s.lo + al - 1) & ~(al - 1) & M32; s.lo = a + n; ret(a)
        def alloc_heap(sb_, size_reg=4):
            n = sb.r[size_reg]; a = (s.heap + 31) & ~31; s.heap = a + n
            if s.heap > 0x81600000: raise S.Stop('sandbox heap full')
            ret(a)
        def oslink(sb_):
            info, bss = sb.r[3], sb.r[4]
            raw = bytes(sb.mem[sb.pa(info, 0x40):sb.pa(info, 0x40) + 0x40])
            mid = struct.unpack('>I', raw[:4])[0]
            span = bytes(sb.mem[sb.pa(info, 1):min(len(sb.mem), sb.pa(info, 1) + (8 << 20))])
            n = rel_size(span)
            if n:
                s.found.append((mid, span[:n])); s.log(f'  module {mid} built by the game\'s own routine ({n} bytes)')
                try: link(sb, info, bss, s.mods)
                except Exception as e: s.log(f'  (not linked in the converter: {type(e).__name__} {e})'); raise S.Stop('module built')
            ret(1 if n else 0)
        stub('DVDOpen', dvdopen); stub('DVDClose', lambda sb_: ret(1))
        stub('DVDReadPrio', dvdread); stub('DVDRead', dvdread)
        stub('DVDReadAsyncPrio', dvdreadasync); stub('DVDReadAsync', dvdreadasync)
        stub('DVDGetCommandBlockStatus', lambda sb_: ret(0)); stub('DVDGetFileInfoStatus', lambda sb_: ret(0))
        stub('OSGetArenaHi', lambda sb_: ret(s.hi)); stub('OSGetArenaLo', lambda sb_: ret(s.lo))
        stub('OSSetArenaHi', lambda sb_: setattr(s, 'hi', sb.r[3])); stub('OSSetArenaLo', lambda sb_: setattr(s, 'lo', sb.r[3]))
        stub('OSAllocFromArenaHi', alloc_hi); stub('OSAllocFromArenaLo', alloc_lo)
        stub('OSAllocFromHeap', alloc_heap); stub('OSAllocFixed', lambda sb_: None); stub('OSFreeToHeap', lambda sb_: None)
        stub('OSGetTick', lambda sb_: ret(0)); stub('OSGetTime', lambda sb_: (ret(0), sb.r.__setitem__(4, 0)))
        stub('OSDisableInterrupts', lambda sb_: ret(0)); stub('OSRestoreInterrupts', lambda sb_: ret(0)); stub('OSEnableInterrupts', lambda sb_: ret(0))
        for nm in ('OSReport', 'DCFlushRange', 'DCFlushRangeNoSync', 'DCInvalidateRange', 'DCStoreRange', 'DCStoreRangeNoSync', 'ICInvalidateRange', 'ICFlashInvalidate', 'LCDisable', 'OSSetStringTable'):
            stub(nm, lambda sb_: None)
        stub('OSLink', oslink); stub('OSLinkFixed', oslink)
        def stop(nm): return lambda sb_: (_ for _ in ()).throw(S.Stop(nm))
        for nm in ('OSPanic', 'OSFatal', 'OSSleepThread', 'OSSuspendThread', 'OSYieldThread', 'OSWaitSemaphore', 'OSReceiveMessage', 'OSResetSystem'):
            stub(nm, stop(nm))
        sb.stubs = st

    def run_loop(s, until):
        sb = s.sb
        while sb.pc != until:
            f = sb.stubs.get(sb.pc)
            if f: f(sb); sb.pc = sb.lr; continue
            sb.step()

    def nested(s, addr, args):
        sb = s.sb
        save = (list(sb.r), sb.lr, sb.pc, sb.ctr, sb.cr, sb.xer)
        for i, v in enumerate(args): sb.r[3 + i] = v & M32
        sb.r[1] = (sb.r[1] - 0x800) & ~15; sb.lr = RET2; sb.pc = addr
        s.run_loop(RET2)
        sb.r[:], sb.lr, sb.pc, sb.ctr, sb.cr, sb.xer = save[0], save[1], save[2], save[3], save[4], save[5]

    def run_module(s, relbytes, limit):
        sb = s.sb
        n = len(relbytes); base = (s.lo + 31) & ~31; s.lo = base + n
        bss_n = struct.unpack('>I', relbytes[0x20:0x24])[0]; bss = (s.lo + 31) & ~31; s.lo = bss + bss_n + 32
        sb.load(base, relbytes)
        mid, secs = link(sb, base, bss, s.mods)
        psec = relbytes[0x30]; pro = struct.unpack('>I', relbytes[0x34:0x38])[0]
        if not psec or psec >= len(secs) or not secs[psec]: return
        sb.r[:] = s.base_regs; sb.r[1] = 0x817f0000; sb.lr = RET; sb.pc = (secs[psec] + pro) & M32
        sb.limit = sb.steps + limit
        s.run_loop(RET)


def links_modules(relbytes, oslink_addrs):
    """does this module call OSLink / OSLinkFixed (a relocation against the main program aimed at one of them)?"""
    try:
        impoff, impsz = struct.unpack('>II', relbytes[0x28:0x30])
        for i in range(impsz // 8):
            m, p = struct.unpack('>II', relbytes[impoff + 8 * i:impoff + 8 * i + 8])
            if m != 0: continue
            while p + 8 <= len(relbytes):
                _, typ, _, add = struct.unpack('>HBBI', relbytes[p:p + 8]); p += 8
                if typ == 203: break
                if typ == 10 and add in oslink_addrs: return True
    except struct.error: pass
    return False


def find(dol_path, names, disc, rel_paths, limit=150_000_000, log=print):
    """run the prolog of every module (rel_paths) that calls OSLink itself; returns [(module id, bytes)] of modules it built
    that are not among rel_paths"""
    if os.environ.get('GC2PC_NO_RELREPLAY'): return []
    ol = {names[n] for n in ('OSLink', 'OSLinkFixed') if names.get(n)}
    if not ol: return []
    dol = open(dol_path, 'rb').read()
    have = {}
    for p in rel_paths:
        b = open(p, 'rb').read(); have[zlib.crc32(b)] = b
    out = []; seen = set(have)
    for p in rel_paths:
        b = open(p, 'rb').read()
        if not links_modules(b, ol): continue
        log(f'T99s: {os.path.basename(p)} links code modules itself: running its start-up routine in the converter')
        r = Replay(dol, names, disc, log)
        try: r.run_module(b, limit)
        except S.Stop as e: log(f'  stopped: {e}')
        except Exception as e: log(f'  stopped: {type(e).__name__}: {e}')
        for mid, mb in r.found:
            c = zlib.crc32(mb)
            if c in seen: continue
            seen.add(c); out.append((mid, mb))
    return out
