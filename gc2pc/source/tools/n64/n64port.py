"""gc2pc N64 support (T99z75): a GameCube program that is Nintendo's N64 emulator gets the N64 game it plays recompiled.

Called by tools/translate.py after the GameCube code is generated.  When the disc's files hold an N64 ROM and an ELF of the
emulator whose code is the disc's main.dol (Zelda: Collector's Edition ships SIM.elf next to each N64 game), the ROM's code is
translated to C (tools/n64/mipsrecomp.py) and the emulator's run-time translator (cpuExecute) is pointed at it
(runtime/n64/n64rt.c).  GC2PC_NO_N64=1 at conversion: off (the program then stops where it did before)."""
import os, sys, struct, glob, zlib, re, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import n64rom, mipsrecomp, vramfind
from mipsrecomp import Seg, Program, prologue_starts, lui_pairs, emit_function, R_MIPS_26, R_MIPS_HI16, R_MIPS_LO16, R_MIPS_32

NEED = ['cpuExecute', 'cpuExecuteUpdate', 'libraryCall', 'cpuFindFunction', 'libraryTestFunction', 'cpuGetRegisterCP0',
        'cpuSetRegisterCP0', '__cpuERET', 'cpuException', 'simulatorTestReset', 'cpuRetraceCallback', 'VIWaitForRetrace',
        'VISetPostRetraceCallback']


def elf_syms(path):
    d = open(path, 'rb').read()
    if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 2: return None, None
    shoff = struct.unpack_from('>I', d, 0x20)[0]; shentsize, shnum, shstrndx = struct.unpack_from('>HHH', d, 0x2E)
    sh = [struct.unpack_from('>10I', d, shoff + i * shentsize) for i in range(shnum)]
    strtab_of = lambda i: d[sh[i][4]:sh[i][4] + sh[i][5]]
    names = strtab_of(shstrndx)
    nm = lambda o, tb: tb[o:tb.index(b'\0', o)].decode('latin-1')
    syms = {}; text = []
    for s in sh:
        if s[1] == 1 and (s[2] & 4) and s[5]: text.append((s[3], d[s[4]:s[4] + s[5]]))   # PROGBITS, executable
        if s[1] == 2:   # SYMTAB
            st = strtab_of(s[6])
            for k in range(s[5] // 16):
                n, v, sz, info, oth, shn = struct.unpack_from('>IIIBBH', d, s[4] + k * 16)
                if (info & 15) in (1, 2) and v: syms.setdefault(nm(n, st), v)   # functions and data objects
    return syms, text


def dol_text(path):
    d = open(path, 'rb').read(); out = []
    for i in range(7):
        off, addr, size = struct.unpack_from('>I', d, i * 4)[0], struct.unpack_from('>I', d, 0x48 + i * 4)[0], struct.unpack_from('>I', d, 0x90 + i * 4)[0]
        if size: out.append((addr, d[off:off + size]))
    return out


def matching_elf(disc, dol):
    dt = dol_text(dol)
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*.elf'), recursive=True) + glob.glob(os.path.join(disc, 'files', '**', '*.ELF'), recursive=True)):
        try: syms, text = elf_syms(p)
        except Exception: continue
        if not syms: continue
        ok = bool(text) and all(any(a == ea and b[:len(eb)] == eb for a, b in dt) for ea, eb in text)
        if ok: return p, syms
    return None, None


def find_roms(disc):
    out = []
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*'), recursive=True)):
        if not os.path.isfile(p) or os.path.getsize(p) < 0x100000: continue
        with open(p, 'rb') as f: h = f.read(4)
        if h in (b'\x80\x37\x12\x40', b'\x37\x80\x40\x12'): out.append(p)
    return out


def ident(s): return re.sub(r'[^A-Za-z0-9]', '_', s)


def build_program(rom, log):
    """the ROM's code: the boot image the console's loader copies (1 MB from 0x1000 to the entry point), other static code
    files (placed by their jal targets) and the Zelda-engine overlays"""
    statics = []; ovls = []
    d = rom.d
    entry = rom.entry
    bend = 0x101000
    if len(rom.files) > 1 and rom.files[1][0] == rom.files[0][1] and rom.files[1][3] == 0: bend = rom.files[1][1]   # makerom + boot
    boot = d[0x1000:bend]
    statics.append(Seg(entry, boot, 'static', name='boot'))
    if rom.files:
        cache = {}
        def getf(k):
            if k not in cache:
                try: cache[k] = rom.file(k)
                except Exception: cache[k] = None
            return cache[k]
        ovk = []
        for k, (vs, ve, ps, pe) in enumerate(rom.files):
            if ps == 0xFFFFFFFF or ve <= vs or vs < bend: continue
            f = getf(k)
            if f is None: continue
            if n64rom.overlay_relocs(f): ovk.append(k); continue
            if len(f) < 0x4000: continue
            v, score = vramfind.find_vram(f)
            if v and score > 0.2:
                statics.append(Seg(v, f, 'static', name=f'file{k}'))
        # the game's own tables give each overlay's link address: {vromStart, vromEnd, vramStart, vramEnd}
        byvrom = {(rom.files[k][0], rom.files[k][1]): k for k in ovk}
        vram_of = {}
        for st_ in statics:
            dd = st_.data
            for i in range(0, len(dd) - 16, 4):
                a, b, c_, e = struct.unpack_from('>4I', dd, i)
                k = byvrom.get((a, b))
                if k is not None and 0x80000000 <= c_ < e < 0x81000000 and k not in vram_of: vram_of[k] = c_
        nfb = 0
        for k in ovk:
            f = getf(k)
            (ts, ds_, rs_, bs), rel = n64rom.overlay_relocs(f)
            relocs = {}
            for e in rel:
                sec = e >> 30; typ = (e >> 24) & 0x3F; off = e & 0xFFFFFF
                if sec == 1: relocs[off] = typ
            vram = vram_of.get(k)
            if vram is None:
                vram = ovl_vram(f, ts, relocs); nfb += 1
            if vram is None: log(f'note: N64 overlay file {k} (vrom {rom.files[k][0]:08x}): link address not found, left out'); continue
            ovls.append(Seg(vram, f, 'ovl', text_size=ts, relocs=relocs, ovl_id=len(ovls), name=f'file{k}'))
        if nfb: log(f'note: {nfb} N64 overlay(s) placed by their own relocations (not listed in a table)')
    # the boot image only holds code up to where its own data starts; the static files placed above take precedence
    return statics, ovls


def ovl_vram(f, ts, relocs):
    """an overlay's link address, from its own relocations: a relocated jal points at a function of the overlay"""
    import collections
    words = struct.unpack_from('>%dI' % (ts // 4), f, 0)
    starts = [0] + [i * 4 for i in range(2, len(words)) if (words[i] & 0xFFFF8000) == 0x27BD8000 and words[i - 2] == 0x03E00008]
    tg = [((words[o >> 2] & 0x3FFFFFF) << 2) | 0x80000000 for o, t in relocs.items() if t == R_MIPS_26 and o < ts]
    hist = collections.Counter()
    for t in tg[:40]:
        for s in starts: hist[t - s] += 1
    if hist:
        v, c = hist.most_common(1)[0]
        if c >= max(1, len(tg[:40]) // 2) and v & 0x80000000: return v
    # no internal calls: a relocated HI16/LO16 pair or a relocated data word points into the overlay (text starts it)
    his = {}
    vals = []
    for o in sorted(relocs):
        t = relocs[o]
        if o >= ts: continue
        w = words[o >> 2]
        if t == R_MIPS_HI16: his[(w >> 16) & 31] = (w & 0xFFFF) << 16
        elif t == R_MIPS_LO16:
            b = (w >> 21) & 31
            if b in his: vals.append((his[b] + mipsrecomp.sx16(w & 0xFFFF)) & 0xFFFFFFFF)
    if vals:
        # the overlay starts at the largest 16-byte boundary at or below every address it refers to, with all of them inside it
        lo, top = min(vals), max(vals)
        v = (top - len(f) + 0xF) & ~0xF
        while v <= lo:
            if all(v <= x < v + len(f) + 0x10000 for x in vals): return v
            v += 0x10
    return None


def discover(prog, log):
    """function starts: the entry, jal targets, prologues, addresses built in code, pointers in data"""
    st = set()
    allsegs = prog.statics
    st.add(prog.entry)
    for s in allsegs:
        for w in s.words:
            if (w >> 26) == 3:
                t = 0x80000000 | ((w & 0x3FFFFFF) << 2)
                if prog.static_seg(t): st.add(t)
        for a in prologue_starts(s): st.add(a)
        for a in lui_pairs(s):
            if prog.static_seg(a) and good_start(prog, a): st.add(a)
    for s in allsegs:   # pointers in data words
        for w in s.words:
            if 0x80000000 <= w < 0x80800000 and not (w & 3) and prog.static_seg(w) and w not in st and good_start(prog, w): st.add(w)
        # functions without a stack frame right after another function (jr ra, delay slot, alignment nops)
        ws = s.words
        for i in range(2, len(ws)):
            if ws[i] == 0: continue
            j = i - 1
            while j > i - 8 and j > 0 and ws[j] == 0: j -= 1   # alignment nops
            if ws[i - 2] == 0x03E00008 or ws[i - 1] == 0x42000018 or (j < i - 1 and (ws[j] == 0x03E00008 or ws[j - 1] == 0x03E00008)):
                a = s.vram + i * 4
                if ws[i] != 0 and a not in st and good_start(prog, a): st.add(a)
    for o in prog.ovls:   # overlays point at static code too: addresses built in their code, words in their data
        for a in lui_pairs(o):
            if prog.static_seg(a) and a not in st and good_start(prog, a): st.add(a)
        for i, w in enumerate(o.words):
            if i * 4 >= o.text_size and 0x80000000 <= w < 0x80800000 and not (w & 3) and prog.static_seg(w) and w not in st and good_start(prog, w): st.add(w)
    return st


def good_start(prog, a):
    """a plausible function start: valid instructions up to a jr ra within 400 instructions, and the word before ends something"""
    s = prog.static_seg(a)
    if not s: return False
    prev = s.word(a - 4); prev2 = s.word(a - 8)
    if not (prev == 0 or prev == 0x42000018 or prev2 == 0x03E00008 or (prev2 is not None and (prev2 >> 26) == 2)): return False   # after nop/eret/jr ra/j
    for k in range(400):
        w = s.word(a + 4 * k)
        if w is None or not mipsrecomp.valid(w): return False
        if w == 0x03E00008: return True
    return False


def ovl_starts(seg):
    st = {seg.vram}
    for o, t in seg.relocs.items():
        if o >= seg.text_size: continue
        w = seg.words[o >> 2]
        if t == R_MIPS_26: st.add(0x80000000 | ((w & 0x3FFFFFF) << 2))
    # relocated words in data that point into the text, and HI16/LO16 pairs that do
    his = {}
    for o in sorted(seg.relocs):
        if o >= seg.text_size: continue
        t = seg.relocs[o]; w = seg.words[o >> 2]
        if t == R_MIPS_HI16: his[(w >> 16) & 31] = (w & 0xFFFF) << 16
        elif t == R_MIPS_LO16:
            b = (w >> 21) & 31
            if b in his:
                v = (his[b] + mipsrecomp.sx16(w & 0xFFFF)) & 0xFFFFFFFF
                if seg.has(v): st.add(v)
    for a in prologue_starts(seg): st.add(a)
    return {a for a in st if seg.has(a)}


def gen(rom_path, out, tag_base, syms, log):
    t0 = time.time()
    rom = n64rom.Rom(open(rom_path, 'rb').read())
    crc = zlib.crc32(rom.d[0x1000:0x101000]) & 0xFFFFFFFF
    tag = ident(f'{rom.code}_{crc:08x}')
    statics, ovls = build_program(rom, log)
    prog = Program(tag, statics, ovls, rom.entry)
    st = discover(prog, log)
    for a in sorted(st): prog.sfun[a] = f'n64{tag}_{a:08x}'
    # overlays: R_MIPS_32 relocations in their data give function pointers
    for s in ovls:
        f = s.data
        o = n64rom.overlay_relocs(f); (ts, dsz, rsz, bsz), rel = o
        starts = ovl_starts(s)
        for e in rel:
            sec = e >> 30; typ = (e >> 24) & 0x3F; off = e & 0xFFFFFF
            if typ != R_MIPS_32 or sec not in (2, 3): continue
            base = ts if sec == 2 else ts + dsz
            if base + off + 4 <= len(f):
                v = struct.unpack_from('>I', f, base + off)[0]
                if s.has(v): starts.add(v)
        s.starts = starts
        for a in sorted(starts): prog.ofun[(s.ovl_id, a - s.vram)] = f'n64{tag}_o{s.ovl_id}_{a - s.vram:05x}'
    log(f'N64 ROM {os.path.basename(rom_path)}: "{rom.title}" ({rom.code}), {len(statics)} static code image(s) '
        f'({", ".join("%08x+%x" % (s.vram, len(s.data)) for s in statics)}), {len(ovls)} overlay(s), {len(prog.sfun)} static functions')
    stats = {'ins': 0, 'fun': 0, 'toolong': 0}
    chunks = []; cur = []; cursz = 0; protos = []
    def flush():
        nonlocal cur, cursz
        if cur: chunks.append(cur); cur = []; cursz = 0
    for a in sorted(prog.sfun):
        s = prog.static_seg(a); buf = []
        emit_function(prog, s, a, prog.sfun[a], set(prog.sfun), buf, stats)
        cur.append(buf[0]); cursz += len(buf[0]); protos.append(prog.sfun[a])
        if cursz > 3_000_000: flush()
    for s in ovls:
        fs = s.starts
        for a in sorted(fs):
            buf = []
            emit_function(prog, s, a, prog.ofun[(s.ovl_id, a - s.vram)], fs, buf, stats)
            cur.append(buf[0]); cursz += len(buf[0]); protos.append(prog.ofun[(s.ovl_id, a - s.vram)])
            if cursz > 3_000_000: flush()
    flush()
    hdr = f'#include "n64/n64.h"\n' + ''.join(f'void {p}(N64* c, n32 d);\n' for p in protos)
    open(os.path.join(out, f'n64_{tag}_protos.h'), 'w', newline='\n').write(hdr)
    for i, ch in enumerate(chunks):
        open(os.path.join(out, f'funcs_n64_{tag}_{i:03d}.c'), 'w', newline='\n').write(
            f'/* generated by tools/n64 (T99z75) from {os.path.basename(rom_path)} */\n#include "n64_{tag}_protos.h"\n' + ''.join(ch))
    # tables
    T = [f'/* generated by tools/n64 (T99z75): {os.path.basename(rom_path)} "{rom.title}" */', f'#include "n64_{tag}_protos.h"']
    T.append(f'static const N64Fun s_fun[] = {{' + ','.join(f'{{0x{a:08x}u,{prog.sfun[a]}}}' for a in sorted(prog.sfun)) + '};')
    for s in ovls:
        ts = s.text_size
        T.append(f'static const N64Fun o{s.ovl_id}_fun[] = {{' + ','.join(f'{{0x{a - s.vram:x}u,{prog.ofun[(s.ovl_id, a - s.vram)]}}}' for a in sorted(s.starts)) + '};')
        T.append(f'static const n32 o{s.ovl_id}_text[] = {{' + ','.join('0x%x' % w for w in s.words[:ts // 4]) + '};')
        masks = []
        for i in range(ts // 4):
            t = s.relocs.get(i * 4)
            masks.append(0x3FFFFFF if t == R_MIPS_26 else 0xFFFF if t in (R_MIPS_HI16, R_MIPS_LO16) else 0xFFFFFFFF if t == R_MIPS_32 else 0)
        T.append(f'static const n32 o{s.ovl_id}_mask[] = {{' + ','.join('0x%x' % m if m else '0' for m in masks) + '};')
        T.append(f'static const N64Ovl o{s.ovl_id} = {{0x{s.vram:08x}u, 0x{ts:x}u, 0x{len(s.data):x}u, {len(s.starts)}, o{s.ovl_id}_fun, o{s.ovl_id}_text, o{s.ovl_id}_mask, 0}};')
    T.append('static const N64Ovl* const s_ovl[] = {' + ','.join(f'&o{s.ovl_id}' for s in ovls) + ('' if ovls else '0') + '};')
    g = lambda n: f'0x{syms[n]:08x}u'
    T.append(f'const N64Desc n64desc_{tag} = {{"{rom.title} ({rom.code})", 0x{rom.entry:08x}u, s_fun, {len(prog.sfun)}, s_ovl, {len(ovls)},')
    T.append('    ' + ', '.join(g(n) for n in ['cpuExecuteUpdate', 'libraryCall', 'cpuFindFunction', 'libraryTestFunction', 'cpuGetRegisterCP0',
                                         'cpuSetRegisterCP0', '__cpuERET', 'cpuException', 'simulatorTestReset', 'cpuRetraceCallback',
                                         'VIWaitForRetrace', 'VISetPostRetraceCallback']) + ''.join(f', 0x{syms.get(n, 0):08x}u' for n in ('cpuSetTLB', 'simulatorPlayMovie', 'romReloadRange', 'mcardSaveDisplay')) + '};')
    open(os.path.join(out, f'funcs_n64_{tag}_tab.c'), 'w', newline='\n').write('\n'.join(T) + '\n')
    log(f'N64 ROM {os.path.basename(rom_path)}: {stats["fun"]} functions, {stats["ins"]} instructions translated to C '
        f'in {len(chunks)} file(s) ({time.time() - t0:.0f}s){"; %d too long, left out" % stats["toolong"] if stats["toolong"] else ""}')
    return tag


def build(disc, out, log=print):
    if os.environ.get('GC2PC_NO_N64'): return 0
    roms = find_roms(disc)
    if not roms: return 0
    dol = os.path.join(disc, 'sys', 'main.dol')
    elf, syms = matching_elf(disc, dol)
    if not elf:
        log(f'note: N64 ROM(s) on the disc ({", ".join(os.path.basename(r) for r in roms)}) but no ELF of the emulator matching main.dol: the N64 game is not translated')
        return 0
    miss = [n for n in NEED if n not in syms]
    if miss:
        log(f'note: the emulator ELF {os.path.basename(elf)} lacks {", ".join(miss)}: the N64 game is not translated'); return 0
    log(f'N64 emulator found: {os.path.basename(elf)} is main.dol with names; N64 code will run translated (runtime/n64)')
    tags = []
    for r in roms:
        try: tags.append(gen(r, out, '', syms, log))
        except Exception as e:
            import traceback; traceback.print_exc()
            log(f'note: N64 ROM {os.path.basename(r)} not translated: {e}')
    if not tags: return 0
    # point the emulator's cpuExecute at the runtime
    ce = syms['cpuExecute']; fname = f'f_{ce:08x}'
    hit = False
    for p in sorted(glob.glob(os.path.join(out, 'funcs_[0-9]*.c'))):
        t = open(p, encoding='utf-8', errors='replace').read()
        t2 = re.sub(r'^void ' + fname + r'\(Ctx\* c\)\{', f'void {fname}_n64orig(Ctx* c){{', t, flags=re.M)
        if t2 != t: open(p, 'w', encoding='utf-8', newline='\n').write(t2); hit = True
    if not hit:
        log(f'note: the emulator\'s cpuExecute ({fname}) was not found in the generated code: N64 code not connected'); return 0
    G = ['/* generated by tools/n64 (T99z75): the emulator\'s cpuExecute runs the translated N64 code */', '#include "rt.h"', '#include "n64/n64.h"']
    for t in tags: G.append(f'extern const N64Desc n64desc_{t};')
    G.append('static const N64Desc* const s_descs[] = {' + ','.join(f'&n64desc_{t}' for t in tags) + '};')
    G.append(f'void {fname}_n64orig(Ctx* c);')
    G.append('void n64_cpu_execute(Ctx* c, const N64Desc* const* descs, int n, GuestFn orig);')
    G.append(f'void {fname}(Ctx* c) {{ n64_cpu_execute(c, s_descs, {len(tags)}, {fname}_n64orig); }}')
    open(os.path.join(out, 'funcs_n64_hook.c'), 'w', newline='\n').write('\n'.join(G) + '\n')
    return len(tags)


if __name__ == '__main__':
    build(sys.argv[1], sys.argv[2])
