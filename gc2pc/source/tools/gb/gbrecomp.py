#!/usr/bin/env python3
"""gc2pc Game Boy / Game Boy Color converter, step 2 (T99z85): translate the cartridge (and the player's BIOS) into C.

Code is found by reading: from the BIOS's start, the cartridge's entry (0x100), the interrupt vectors and the restart
vectors, every place discovery saw (gb_discover), and by following jumps and calls within a bank.  A bank's code that jumps
into 0x4000-0x7FFF stays in its own bank; bank 0 code only reaches a switchable bank where discovery or a "far call" pattern
(a bank number and an address loaded in the same block) says which.  Tables of code addresses (loaded into HL / DE / BC and
used with JP HL) are read when every entry points at code that decodes cleanly.

One C function per block.  A block ends at an unconditional jump, a call, a return, HALT / STOP, the end of its bank, after
the instruction that follows EI, or (returning early) after a write that may switch the ROM bank.  Conditional jumps leave
the block when taken.  The generated code uses the same cycle counting as the convert-time interpreter.

usage: gbrecomp.py bios.bin[,bios2.bin] game.gb trace.txt[,trace2.txt] outdir
  (both BIOS files when the player has both: the Game Boy Color's (2304 bytes; the Game Boy Player's) and the original Game Boy's
   (256 bytes; the green look): the converted game then starts with either)
"""
import sys, os, zlib

LEN = [
    1,3,1,1,1,1,2,1,3,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    1,1,3,3,3,1,2,1,1,1,3,2,3,3,2,1, 1,1,3,1,3,1,2,1,1,1,3,1,3,1,2,1, 2,1,1,1,1,1,2,1,2,1,3,1,1,1,2,1, 2,1,1,1,1,1,2,1,2,1,3,1,1,1,2,1]
CYC = [
    1,3,2,2,1,1,2,1,5,2,2,2,1,1,2,1, 1,3,2,2,1,1,2,1,3,2,2,2,1,1,2,1, 2,3,2,2,1,1,2,1,2,2,2,2,1,1,2,1, 2,3,2,2,3,3,3,1,2,2,2,2,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 2,2,2,2,2,2,1,2,1,1,1,1,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1, 1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,
    2,3,3,4,3,4,2,4,2,4,3,1,3,6,2,4, 2,3,3,1,3,4,2,4,2,4,3,1,3,1,2,4, 3,3,2,1,1,4,2,4,4,1,4,1,1,1,2,4, 3,3,2,1,1,4,2,4,3,2,4,1,1,1,2,4]
INVALID = {0xd3, 0xdb, 0xdd, 0xe3, 0xe4, 0xeb, 0xec, 0xed, 0xf4, 0xfc, 0xfd}
R8 = ['g->b', 'g->c', 'g->d', 'g->e', 'g->h', 'g->l', None, 'g->a']
RP = ['bc', 'de', 'hl', 'sp']
COND = ['!gb_zf(g)', 'gb_zf(g)', '!gb_cf(g)', 'gb_cf(g)']
BOOT = 0xffff       # the Game Boy Color BIOS
BOOTDMG = 0xfffe    # the original Game Boy BIOS
BOOTS = (BOOT, BOOTDMG)
RAM = 0x10000
MAX_INSNS = 160

class Img:
    """the code a bank shows: bank 0 at 0x0000, bank N at 0x4000, the BIOS (0x000-0x0FF and 0x200-0x8FF), or RAM bytes"""
    def __init__(self, rom, boot, bank, ram=None, base=0):
        self.rom, self.boot, self.bank, self.ram, self.base = rom, boot, bank, ram, base
    def ok(self, a):
        if self.ram is not None: return self.base <= a < self.base + len(self.ram)
        if self.bank in BOOTS: return a < 0x100 or (len(self.boot) > 0x100 and 0x200 <= a < 0x900)
        if self.bank == 0: return a < 0x4000
        return 0x4000 <= a < 0x8000 and self.bank * 0x4000 + (a - 0x4000) < len(self.rom)
    def b(self, a):
        if self.ram is not None: return self.ram[a - self.base]
        if self.bank in BOOTS: return self.boot[a]
        if self.bank == 0: return self.rom[a]
        return self.rom[self.bank * 0x4000 + (a - 0x4000)]

def decode(img, a):
    """one instruction: (op, length, operand) or None"""
    if not img.ok(a): return None
    op = img.b(a)
    if op in INVALID: return None
    n = LEN[op]
    if not img.ok(a + n - 1): return None
    if op == 0xcb: return (op, 2, img.b(a + 1))
    if n == 2: return (op, 2, img.b(a + 1))
    if n == 3: return (op, 3, img.b(a + 1) | img.b(a + 2) << 8)
    return (op, 1, None)

def ends_block(op):
    return op in (0x18, 0xc3, 0xe9, 0xc9, 0xd9, 0xcd, 0x76, 0x10) or (op & 0xc7) == 0xc7

def decode_block(img, start):
    """the instructions of the block at start: [(addr, op, len, arg)]"""
    out = []; a = start; ei = False
    while len(out) < MAX_INSNS:
        d = decode(img, a)
        if d is None: break
        op, n, arg = d
        out.append((a, op, n, arg)); a += n
        if ei: break
        if ends_block(op): break
        if op == 0xfb: ei = True
        if not img.ok(a): break
    return out

def same_bank_target(img_bank, t):
    """which code a jump to t from this bank reaches (None: depends on the bank switched in)"""
    if img_bank == BOOT:
        return BOOT if (t < 0x100 or 0x200 <= t < 0x900) else 0
    if img_bank == BOOTDMG:
        return BOOTDMG if t < 0x100 else 0
    if t < 0x4000: return 0
    if t < 0x8000: return img_bank if img_bank not in (0,) else None
    return None

def may_brk(op, arg):
    """a write the block may stop after (it can switch the ROM bank, IE / IF, the speed, the BIOS): the next address is a block start"""
    if op == 0xcb: return (arg & 7) == 6 and (arg >> 6) != 1
    if op in (0x02, 0x12, 0x22, 0x32, 0x34, 0x35, 0x36, 0x08, 0xc5, 0xd5, 0xe5, 0xf5, 0xe0, 0xe2): return True
    if 0x70 <= op <= 0x77 and op != 0x76: return True
    if op == 0xea: return arg < 0x8000 or arg >= 0xff00
    return False

def block_targets(img_bank, blk):
    """the static successors (bank, addr) of a decoded block"""
    out = []
    if not blk: return out
    for (a, op, n, arg) in blk:
        nxt = a + n
        if may_brk(op, arg) and nxt < 0x10000:
            b = same_bank_target(img_bank, nxt)
            out.append((img_bank if b is None else b, nxt))
        if op in (0x18, 0x20, 0x28, 0x30, 0x38):
            t = (nxt + (arg - 256 if arg >= 128 else arg)) & 0xffff
            b = same_bank_target(img_bank, t)
            if b is not None: out.append((b, t))
        elif op in (0xc3, 0xc2, 0xca, 0xd2, 0xda, 0xcd, 0xc4, 0xcc, 0xd4, 0xdc):
            b = same_bank_target(img_bank, arg)
            if b is not None: out.append((b, arg))
            if op in (0xc4, 0xcc, 0xd4, 0xdc):   # a conditional call inside a block: its return address is where RET comes back to
                rb = same_bank_target(img_bank, nxt)
                out.append((img_bank if rb is None else rb, nxt))
        elif (op & 0xc7) == 0xc7:
            out.append((img_bank if img_bank in BOOTS else 0, op & 0x38))
    a, op, n, arg = blk[-1]
    nxt = a + n
    # fall through / return address of a call
    if not (op in (0x18, 0xc3, 0xe9, 0xc9, 0xd9)):
        b = same_bank_target(img_bank, nxt)
        if b is not None and op != 0x76: out.append((b, nxt))
        if op == 0x76: out.append((img_bank if b is None else b, nxt))
    return out

def clean_at(img, a, limit=40):
    """does what is at a look like code (for addresses found in tables and next to calls, not by following the code): it decodes
    into instructions that reach a jump / return within the limit, without bytes that are almost never code (an invalid
    instruction, RST 38 = byte ff, two NOPs in a row, LD r,r with the same register, HALT / STOP), or a long clean stretch"""
    seen = 0; x = a; prev = -1
    while seen < limit:
        d = decode(img, x)
        if d is None: return False
        op, n, arg = d; seen += 1
        if op == 0xff or op in (0x40, 0x49, 0x52, 0x5b, 0x64, 0x6d, 0x7f, 0x76, 0x10): return False
        if op == 0 and prev == 0: return False
        if op in (0x18, 0xc3, 0xe9, 0xc9, 0xd9): return True
        prev = op; x += n
    return True   # a long stretch of clean instructions

def main():
    if len(sys.argv) < 5:
        print(__doc__); return 1
    boots = [open(p, 'rb').read() for p in sys.argv[1].split(',') if p]
    rom = open(sys.argv[2], 'rb').read()
    traces = [t for t in sys.argv[3].split(',') if t]; out = sys.argv[4]
    os.makedirs(out, exist_ok=True)
    nbanks = max(2, len(rom) // 0x4000)
    imgs = {0: Img(rom, b'', 0)}
    work = [(0, 0x100)] + [(0, v) for v in (0x40, 0x48, 0x50, 0x58, 0x60)] + [(0, v) for v in range(0, 0x40, 8)]
    boot_info = []
    for bt in boots:
        k = BOOT if len(bt) == 0x900 else BOOTDMG
        imgs[k] = Img(rom, bt, k); work.append((k, 0)); boot_info.append((len(bt), zlib.crc32(bt) & 0xffffffff))
    for b in range(1, nbanks): imgs[b] = Img(rom, b'', b)
    ram_entries = []   # (addr, bytes)
    ram_windows = []   # T99z88: (addr, bytes) of the RAM around code that ran from RAM
    found_disc = 0
    for trace in traces:
        if not os.path.exists(trace): continue
        for line in open(trace):
            p = line.split()
            if not p: continue
            if p[0] == 'E':
                b = int(p[1], 16); a = int(p[2], 16)
                if b in imgs: work.append((b, a)); found_disc += 1
            elif p[0] == 'R':
                ram_entries.append((int(p[1], 16), bytes.fromhex(p[2])))
            elif p[0] == 'Q' and os.environ.get('GC2PC_NO_GBRAMSWEEP') != '1':
                ram_windows.append((int(p[1], 16), bytes.fromhex(p[2])))
    blocks = {}   # (bank, addr) -> decoded block
    def walk(work):
        while work:
            k = work.pop()
            if k in blocks: continue
            b, a = k
            img = imgs.get(b)
            if img is None or not img.ok(a): continue
            blk = decode_block(img, a)
            if not blk: continue
            blocks[k] = blk
            for t in block_targets(b, blk):
                if t not in blocks: work.append(t)
    walk(list(work))
    n_read = len(blocks)
    # code addresses in tables and far calls (read until nothing new turns up)
    for rnd in range(3):
        extra = []
        for (b, a), blk in list(blocks.items()):
            img = imgs[b]
            if b in BOOTS: continue
            bank_imm = [arg for (_, op, n, arg) in blk if op in (0x3e, 0x06, 0x0e, 0x16, 0x1e) and 0 < arg < nbanks]
            for (x, op, n, arg) in blk:
                if op not in (0x21, 0x11, 0x01) or arg is None: continue
                # a far call: a bank and an address in 0x4000-0x7FFF in the same block
                if 0x4000 <= arg < 0x8000:
                    for nb in bank_imm:
                        if (nb, arg) not in blocks and clean_at(imgs[nb], arg): extra.append((nb, arg))
                # a table of code addresses at arg (in this bank's view)
                tb = same_bank_target(b, arg)
                if tb is None and b == 0 and arg < 0x4000: tb = 0
                if tb is None: continue
                timg = imgs[tb]; ents = []; p = arg
                while len(ents) < 256 and timg.ok(p + 1):
                    v = timg.b(p) | timg.b(p + 1) << 8
                    vb = same_bank_target(tb if tb != 0 or v < 0x4000 else b, v)
                    if vb is None and tb == 0 and 0x4000 <= v < 0x8000 and b != 0: vb = b
                    if vb is None or not clean_at(imgs[vb], v): break
                    ents.append((vb, v)); p += 2
                if len(ents) >= 2:
                    for e in ents:
                        if e not in blocks: extra.append(e)
                # the address itself may be code (a function handed over in a register)
                if tb is not None and (tb, arg) not in blocks and clean_at(timg, arg) and arg >= 0x100:
                    extra.append((tb, arg))
            # T99z88 gc2pc_gbfarimm (GC2PC_NO_GBFARIMM=1: off): a bank switched in with a number (LD A,n then LD (2000-3FFF),A)
            # and then a call / jump into 0x4000-0x7FFF in the same block: the code is in that bank (Donkey Kong Land's
            # "ld a,12; ld (2000),a; call 7dec" in bank 0)
            if FARIMM:
                a_imm = None; cur = None
                for (x, op, n, arg) in blk:
                    if op == 0x3e: a_imm = arg; continue
                    if op == 0xea and 0x2000 <= arg < 0x4000:
                        if a_imm is not None: cur = a_imm
                        continue
                    if op in (0xcd, 0xc3, 0xc4, 0xcc, 0xd4, 0xdc, 0xc2, 0xca, 0xd2, 0xda) and cur is not None and 0x4000 <= arg < 0x8000:
                        nb = cur % nbanks if cur else 1
                        if 0 < nb < nbanks and (nb, arg) not in blocks and clean_at(imgs[nb], arg): extra.append((nb, arg))
                        continue
                    if op not in A_KEEPS: a_imm = None
        if not extra: break
        walk(extra)
    # T99z88 gc2pc_gbptrscan (GC2PC_NO_GBPTRSCAN=1: off): tables of code addresses anywhere in a bank (8 or more in a row, each
    # pointing at clean code in bank 0 or in the same bank, and at least a quarter of them code already found): games read them
    # through a pointer worked out at run time and jump through them (Donkey Kong Land's object handlers in bank 0x0c, later levels)
    n_ptr = 0
    if os.environ.get('GC2PC_NO_GBPTRSCAN') != '1':
        cache = {}
        def code_ok(tb, v):
            k = (tb, v)
            if k not in cache: cache[k] = imgs[tb].ok(v) and clean_at(imgs[tb], v)
            return cache[k]
        extra = set()
        for b in range(nbanks):
            data = rom[b * 0x4000:(b + 1) * 0x4000]
            for par in (0, 1):
                run = []; p = par
                while p + 1 <= len(data):
                    v = (data[p] | data[p + 1] << 8) if p + 1 < len(data) else -1
                    tb = 0 if 0x100 <= v < 0x4000 else (b if (0x4000 <= v < 0x8000 and b != 0) else None)
                    if tb is not None and code_ok(tb, v): run.append((tb, v))
                    else:
                        if len(run) >= PTR_RUN and sum(1 for k in run if k in blocks) * 4 >= len(run): extra.update(run)
                        run = []
                    p += 2
        extra = [k for k in extra if k not in blocks]; n_ptr = len(extra)
        walk(extra)
    # code right after a jump or return that ends a block is usually the start of other code (a function, or a place reached
    # through a pointer kept in RAM: Mega Man Xtreme's LCD interrupt jumps through one to the code after its own JP (HL))
    for rnd in range(64 if FARIMM else 4):   # T99z88: until nothing new (tables of "ld hl,n / jr" entries: one per round)
        extra = []
        for (b, a), blk in list(blocks.items()):
            if b in BOOTS: continue
            x, op, n, arg = blk[-1]
            if op not in (0x18, 0xc3, 0xe9, 0xc9, 0xd9): continue
            r = x + n; img = imgs[b]
            if img.ok(r) and (b, r) not in blocks and clean_at(img, r): extra.append((b, r))
        if not extra: break
        walk(extra)
    n_tables = len(blocks)
    # calls to code that takes its return address off the stack (pop): that code reads what follows the call (a table of code
    # addresses, a far address and bank, arguments) and goes on past it.  What follows such a call: code addresses in it, a far
    # address + bank, and the next 1-4 places as possible return points, each only where it decodes into clean code.
    def pops_ret(k, depth=0):
        blk = blocks.get(k)
        if blk is None or depth > 2: return False
        for (x, op, n, arg) in blk[:6]:
            if op in (0xc1, 0xd1, 0xe1): return True
            if op in (0xc5, 0xd5, 0xe5, 0xf5, 0xcd, 0xc9, 0xd9, 0xe9) or (op & 0xc7) in (0xc7, 0xc4): return False
            if op == 0xc3:
                tb = same_bank_target(k[0], arg)
                return tb is not None and pops_ret((tb, arg), depth + 1)
        return False
    pop_cache = {}
    for rnd in range(4):
        extra = []
        for (b, a), blk in list(blocks.items()):
            if b in BOOTS: continue
            img = imgs[b]
            for (x, op, n, arg) in blk:
                if op in (0xcd, 0xc4, 0xcc, 0xd4, 0xdc): t = arg
                elif (op & 0xc7) == 0xc7: t = op & 0x38
                else: continue
                tb = same_bank_target(b, t)
                if tb is None: continue
                if (tb, t) not in pop_cache: pop_cache[(tb, t)] = pops_ret((tb, t))
                if not pop_cache[(tb, t)]: continue
                nxt = x + n; p = nxt; cnt = 0
                bad = 0
                while cnt < 64 and img.ok(p + 1):   # a table of code addresses (one entry that does not look like code is
                    v = img.b(p) | img.b(p + 1) << 8   # passed over; it ends at an address outside the code or at two in a row)
                    vb = 0 if v < 0x4000 else (b if 0x4000 <= v < 0x8000 and b != 0 else None)
                    if vb is None or not imgs[vb].ok(v): break
                    if clean_at(imgs[vb], v):
                        bad = 0
                        if (vb, v) not in blocks: extra.append((vb, v))
                    else:
                        bad += 1
                        if bad >= 2: break
                    p += 2; cnt += 1
                if img.ok(nxt + 2):   # a far address and its bank
                    v = img.b(nxt) | img.b(nxt + 1) << 8; fb = img.b(nxt + 2)
                    if 0x4000 <= v < 0x8000 and 0 < fb < nbanks and clean_at(imgs[fb], v) and (fb, v) not in blocks: extra.append((fb, v))
                for d in range(1, 5):   # where it may come back to
                    r = nxt + d
                    if img.ok(r) and clean_at(img, r) and (b, r) not in blocks: extra.append((b, r))
        if not extra: break
        walk(extra)
    # a block stops where another block starts (it falls through into it): without this, code reached at many places (pointers,
    # tables) was translated again and again in overlapping blocks (Pokemon Crystal: 159 MB of C).  Not right after EI (EI's
    # effect comes after the next instruction).
    n_cut = 0
    for (b, a), blk in list(blocks.items()):
        for i in range(1, len(blk)):
            if (b, blk[i][0]) in blocks and blk[i - 1][1] != 0xfb:
                blocks[(b, a)] = blk[:i]; n_cut += 1; break
    # RAM code: one block per (address, instruction bytes); the operand bytes are read when it runs (emit_insn tmpl), so the
    # versions of code the game rewrites itself (Donkey Kong Land: 357 at one address) are one block.  mask: 1 = an instruction byte
    ram_blocks = {}; ram_masks = {}
    # T99z88 gc2pc_gbramsweep: in the RAM around code that ran from RAM, the code the game may enter later: from each place seen
    # running there, the code right after a block-ending jump or return and the targets of its jumps inside the window, each only
    # where it decodes into clean code (clean_at).  A block found this way is right for any RAM holding those instruction bytes.
    n_sweep = 0
    seen_r = {}
    for (a, data) in ram_entries: seen_r.setdefault(a, True)
    for (w0, wdata) in ram_windows:
        wimg = Img(rom, b'', RAM, wdata, w0)
        todo = [a for a in seen_r if w0 <= a < w0 + len(wdata)]; done = set()
        while todo:
            a = todo.pop()
            if a in done or not wimg.ok(a): continue
            done.add(a)
            blk = decode_block(wimg, a)
            if not blk: continue
            if a not in seen_r: ram_entries.append((a, wdata[a - w0:])); n_sweep += 1
            x, op, n, arg = blk[-1]
            r = x + n
            if op in (0x18, 0xc3, 0xe9, 0xc9, 0xd9) and wimg.ok(r) and clean_at(wimg, r): todo.append(r)
            for (x, op, n, arg) in blk:
                t = None
                if op in (0x18, 0x20, 0x28, 0x30, 0x38): t = (x + n + (arg - 256 if arg >= 128 else arg)) & 0xffff
                elif op in (0xc3, 0xc2, 0xca, 0xd2, 0xda, 0xcd, 0xc4, 0xcc, 0xd4, 0xdc): t = arg
                if t is not None and w0 <= t < w0 + len(wdata) and clean_at(wimg, t): todo.append(t)
    more = []   # a block of RAM code also stops after a write that may switch banks: the code after it is a block too
    for (a, data) in ram_entries:
        img = Img(rom, b'', RAM, data, a)
        blk = decode_block(img, a)
        for (x, op, n, arg) in (blk or [])[:-1]:
            if may_brk(op, arg) and x + n - a < len(data): more.append((x + n, data[x + n - a:]))
    for (a, data) in ram_entries + more:
        img = Img(rom, b'', RAM, data, a)
        blk = decode_block(img, a)
        if not blk: continue
        ln = blk[-1][0] + blk[-1][2] - a
        mask = bytearray(ln)
        for (x, op, n, arg) in blk:
            mask[x - a] = 1
            if op == 0xcb: mask[x - a + 1] = 1
        key = (a, bytes(d if m else 0 for d, m in zip(data[:ln], mask)), bytes(mask))
        if key not in ram_blocks: ram_blocks[key] = blk; ram_masks[key] = mask
    # ---- write the C
    names = {}
    for (b, a) in blocks: names[(b, a)] = 'B%x_%04x' % (b, a)
    keys = sorted(blocks)
    files = []; per = 1500
    for fi in range(0, len(keys), per):
        fn = 'gb_blocks_%d.c' % (fi // per); files.append(fn)
        with open(os.path.join(out, fn), 'w') as f:
            f.write('/* generated by gc2pc tools/gb/gbrecomp.py (T99z85): translated Game Boy code */\n#include "gb_xlat.h"\n')
            for k in keys[fi:fi + per]: emit_block(f, names[k], blocks[k])
    rk = sorted(ram_blocks, key=lambda x: (x[0], -len(x[1]), x[1], x[2]))
    with open(os.path.join(out, 'gb_ram.c'), 'w') as f:
        f.write('/* generated by gc2pc tools/gb/gbrecomp.py (T99z85): code that runs from RAM, with the bytes it was translated from */\n#include "gb_xlat.h"\n')
        fname = {}   # T99z88: position-independent: one function for the same instruction bytes at every address
        for i, k in enumerate(rk):
            sig = (k[1], k[2]) if RAMANY else k
            if sig not in fname: fname[sig] = 'R%d_%04x' % (i, k[0]); emit_block(f, fname[sig], ram_blocks[k], True)
        for i, k in enumerate(rk):
            f.write('static const u8 rc%d[] = {%s};\n' % (i, ','.join(str(x) for x in k[1])))
            f.write('static const u8 rm%d[] = {%s};\n' % (i, ','.join('255' if m else '0' for m in k[2])))
        f.write('const GbRamBlock gb_ram_blocks[] = {\n')
        for i, k in enumerate(rk): f.write('  {0x%04x, %d, %s, rc%d, rm%d},\n' % (k[0], len(k[1]), fname[(k[1], k[2]) if RAMANY else k], i, i))
        f.write('  {0, 0, 0, 0, 0}};\nconst int gb_ram_block_count = %d;\n' % len(rk))
    files.append('gb_ram.c')
    with open(os.path.join(out, 'gb_table.c'), 'w') as f:
        f.write('/* generated by gc2pc tools/gb/gbrecomp.py (T99z85) */\n#include "gb_xlat.h"\n')
        for k in keys: f.write('void %s(Gb*);\n' % names[k])
        f.write('const GbBlock gb_blocks[] = {\n')
        for k in keys: f.write('  {0x%x, %s},\n' % ((k[0] << 16) | k[1], names[k]))
        f.write('  {0, 0}};\nconst int gb_block_count = %d;\n' % len(keys))
        title = bytes(c for c in rom[0x134:0x143] if 32 <= c < 127).decode().strip()
        f.write('const char gb_conv_title[] = "%s";\n' % title.replace('\\', '').replace('"', ''))
        f.write('const unsigned gb_conv_rom_size = %du;\nconst unsigned gb_conv_rom_sum = 0x%08xu;\n' % (len(rom), zlib.crc32(rom) & 0xffffffff))
        bi = boot_info + [(0, 0)] * (2 - len(boot_info))
        f.write('const unsigned gb_conv_boot_size[2] = {%du, %du};\nconst unsigned gb_conv_boot_sum[2] = {0x%08xu, 0x%08xu};\n' % (bi[0][0], bi[1][0], bi[0][1], bi[1][1]))
    files.append('gb_table.c')
    with open(os.path.join(out, 'gb_files.txt'), 'w') as f:
        for fn in files: f.write(fn + '\n')
    print('gbrecomp: %d blocks (%d by reading from the entries, %d more from tables / far calls, %d more after calls that read past themselves; %d discovery places, %d end where another starts), %d RAM blocks (%d places found around RAM code), %d files' % (len(keys), n_read, n_tables - n_read, len(keys) - n_tables, found_disc, n_cut, len(rk), n_sweep, len(files)))
    return 0

# ---------------------------------------------------------------- C for one instruction
def rd(addr_expr): return 'gb_read(g, %s)' % addr_expr
# T99z88 gc2pc_gbramany (GC2PC_NO_GBRAMANY=1: off, as T99z85): code in RAM is translated position-independent: every address
# inside it is counted from where the block starts when it runs (B = g->pc), so the same translated code runs wherever the game
# puts those instruction bytes (Donkey Kong Land builds its code at changing places in a RAM buffer)
RAMANY = os.environ.get('GC2PC_NO_GBRAMANY') != '1'
_base = [None]   # the start address of the RAM block being written (position-independent addresses), else None
def ad(x):
    x &= 0xffff
    return ('(u16)(B + %d)' % ((x - _base[0]) & 0xffff)) if _base[0] is not None else '0x%04x' % x
FARIMM = os.environ.get('GC2PC_NO_GBFARIMM') != '1'   # T99z88 gc2pc_gbfarimm
PTR_RUN = 8   # T99z88: a table counts with 8+ entries, a quarter of them code already found (looser rules made 2-3 times as much code)
A_KEEPS = {0x00, 0xe0, 0x01, 0x11, 0x21, 0x31, 0xc5, 0xd5, 0xe5, 0xc1, 0xd1, 0xe1, 0x06, 0x0e, 0x16, 0x1e, 0x26, 0x2e,
           0x02, 0x12, 0x22, 0x32, 0x03, 0x13, 0x23, 0x33, 0x0b, 0x1b, 0x2b, 0x3b, 0xf3, 0xfb}   # instructions that leave A as it is
def emit_insn(f, a, op, n, arg, last, ei_after, tmpl=False):
    """C for one instruction; returns True when the block ends with it.  tmpl (code in RAM): the instruction's operand bytes are
    read where they are when it runs, so code that the game changes itself (new addresses / counts written into its instructions)
    is the same translated block; only the instruction bytes themselves must match"""
    nxt = (a + n) & 0xffff
    if tmpl and n >= 2 and op != 0xcb:
        i8 = 'gb_read(g, %s)' % ad(a + 1); i16 = 'gb_read16(g, %s)' % ad(a + 1)
    else:
        i8 = '0x%02x' % arg if n >= 2 and arg is not None else ''; i16 = '0x%04x' % arg if n == 3 else ''
    def rel():   # a JR's target
        return ('(u16)(%s + (s8)%s)' % (ad(nxt), i8)) if tmpl else ('0x%04x' % ((nxt + (arg - 256 if arg >= 128 else arg)) & 0xffff))
    cyc = CYC[op]
    w = f.write
    def leave(pc_expr):   # leave the block (EI's effect first when this is the instruction after EI)
        return ('g->ime = 1; ' if ei_after else '') + 'g->pc = %s; return;' % pc_expr
    def brk_check():      # a write that may switch banks / change what runs: the block stops after it
        return ' if (g->brk) { g->brk = 0; %s }' % leave(ad(nxt))
    w('  /* %04x */ ' % a)
    if op == 0xcb:
        r = arg & 7; y = (arg >> 3) & 7; grp = arg >> 6
        extra = (2 if grp == 1 else 3) if r == 6 else 1
        w('gb_tick(g, %d); ' % (cyc + extra))
        src = R8[r] if r != 6 else rd('gb_hl(g)')
        if grp == 0:
            if r == 6: w('{ const u8 v = gb_cb_shift(g, %d, %s); gb_write(g, gb_hl(g), v); }%s\n' % (y, src, brk_check()))
            else: w('%s = gb_cb_shift(g, %d, %s);\n' % (R8[r], y, src))
        elif grp == 1: w('gb_bit(g, %d, %s);\n' % (y, src))
        else:
            expr = '(u8)(%s %s)' % (src, '& ~%d' % (1 << y) if grp == 2 else '| %d' % (1 << y))
            if r == 6: w('gb_write(g, gb_hl(g), %s);%s\n' % (expr, brk_check()))
            else: w('%s = %s;\n' % (R8[r], expr))
        return False
    w('gb_tick(g, %d); ' % cyc)
    if 0x40 <= op < 0x80:
        if op == 0x76: w('gb_halt(g, %s); %s\n' % (ad(nxt), 'g->ime = 1; return;' if ei_after else 'return;')); return True
        d = (op >> 3) & 7; s = op & 7
        if d == 6: w('gb_write(g, gb_hl(g), %s);%s\n' % (R8[s], brk_check()))
        elif s == 6: w('%s = %s;\n' % (R8[d], rd('gb_hl(g)')))
        else: w('%s = %s;\n' % (R8[d], R8[s]))
        return False
    if 0x80 <= op < 0xc0:
        v = R8[op & 7] if (op & 7) != 6 else rd('gb_hl(g)')
        alu(f, (op >> 3) & 7, v); return False
    if op in (0xc6, 0xce, 0xd6, 0xde, 0xe6, 0xee, 0xf6, 0xfe):
        alu(f, (op >> 3) & 7, '(u8)%s' % i8); return False
    if op == 0x00: w('\n'); return False
    if op in (0x01, 0x11, 0x21, 0x31):
        rp = RP[op >> 4]
        w(('g->sp = %s;\n' % i16) if rp == 'sp' else 'gb_set_%s(g, %s);\n' % (rp, i16)); return False
    if op == 0x02: w('gb_write(g, gb_bc(g), g->a);%s\n' % brk_check()); return False
    if op == 0x12: w('gb_write(g, gb_de(g), g->a);%s\n' % brk_check()); return False
    if op == 0x22: w('gb_write(g, gb_hl(g), g->a); gb_set_hl(g, (u16)(gb_hl(g) + 1));%s\n' % brk_check()); return False
    if op == 0x32: w('gb_write(g, gb_hl(g), g->a); gb_set_hl(g, (u16)(gb_hl(g) - 1));%s\n' % brk_check()); return False
    if op == 0x0a: w('g->a = %s;\n' % rd('gb_bc(g)')); return False
    if op == 0x1a: w('g->a = %s;\n' % rd('gb_de(g)')); return False
    if op == 0x2a: w('g->a = %s; gb_set_hl(g, (u16)(gb_hl(g) + 1));\n' % rd('gb_hl(g)')); return False
    if op == 0x3a: w('g->a = %s; gb_set_hl(g, (u16)(gb_hl(g) - 1));\n' % rd('gb_hl(g)')); return False
    if op in (0x03, 0x13, 0x23, 0x33, 0x0b, 0x1b, 0x2b, 0x3b):
        rp = RP[(op >> 4) & 3]; dlt = '+ 1' if (op & 8) == 0 else '- 1'
        w(('g->sp = (u16)(g->sp %s);\n' % dlt) if rp == 'sp' else 'gb_set_%s(g, (u16)(gb_%s(g) %s));\n' % (rp, rp, dlt)); return False
    if op in (0x09, 0x19, 0x29, 0x39):
        rp = RP[op >> 4]; w('gb_addhl(g, %s);\n' % ('g->sp' if rp == 'sp' else 'gb_%s(g)' % rp)); return False
    if (op & 0xc7) in (0x04, 0x05):
        r = (op >> 3) & 7; fnm = 'gb_inc8' if (op & 1) == 0 else 'gb_dec8'
        if r == 6: w('{ const u8 v = %s(g, %s); gb_write(g, gb_hl(g), v); }%s\n' % (fnm, rd('gb_hl(g)'), brk_check()))
        else: w('%s = %s(g, %s);\n' % (R8[r], fnm, R8[r]))
        return False
    if (op & 0xc7) == 0x06:
        r = (op >> 3) & 7
        if r == 6: w('gb_write(g, gb_hl(g), %s);%s\n' % (i8, brk_check()))
        else: w('%s = %s;\n' % (R8[r], i8))
        return False
    if op == 0x07: w('g->a = (u8)(g->a << 1 | g->a >> 7); g->f = (u8)((g->a & 1) ? FL_C : 0);\n'); return False
    if op == 0x0f: w('g->f = (u8)((g->a & 1) ? FL_C : 0); g->a = (u8)(g->a >> 1 | g->a << 7);\n'); return False
    if op == 0x17: w('{ const int c = g->a >> 7; g->a = (u8)(g->a << 1 | gb_cf(g)); g->f = (u8)(c ? FL_C : 0); }\n'); return False
    if op == 0x1f: w('{ const int c = g->a & 1; g->a = (u8)(g->a >> 1 | gb_cf(g) << 7); g->f = (u8)(c ? FL_C : 0); }\n'); return False
    if op == 0x08: w('{ const u16 t = %s; gb_write(g, t, (u8)g->sp); gb_write(g, (u16)(t + 1), (u8)(g->sp >> 8)); }%s\n' % (i16, brk_check())); return False
    if op == 0x10: w('gb_stop(g); %s\n' % leave(ad(nxt))); return True
    if op == 0x18: w('%s\n' % leave(rel())); return True
    if op in (0x20, 0x28, 0x30, 0x38):
        w('if (%s) { gb_tick(g, 1); %s }\n' % (COND[(op >> 3) & 3], leave(rel())))
        if ei_after or last: w('  %s\n' % leave(ad(nxt))); return True
        return False
    if op == 0x27: w('gb_daa(g);\n'); return False
    if op == 0x2f: w('g->a = (u8)~g->a; g->f |= FL_N | FL_H;\n'); return False
    if op == 0x37: w('g->f = (u8)((g->f & FL_Z) | FL_C);\n'); return False
    if op == 0x3f: w('g->f = (u8)((g->f & FL_Z) | ((g->f & FL_C) ^ FL_C));\n'); return False
    if op in (0xc0, 0xc8, 0xd0, 0xd8):
        w('if (%s) { gb_tick(g, 3); { const u16 r = gb_read16(g, g->sp); g->sp = (u16)(g->sp + 2); %s } }\n' % (COND[(op >> 3) & 3], leave('r')))
        if ei_after or last: w('  %s\n' % leave(ad(nxt))); return True
        return False
    if op == 0xc9: w('{ const u16 r = gb_read16(g, g->sp); g->sp = (u16)(g->sp + 2); %s }\n' % leave('r')); return True
    if op == 0xd9: w('{ const u16 r = gb_read16(g, g->sp); g->sp = (u16)(g->sp + 2); g->ime = 1; g->pc = r; return; }\n'); return True
    if op in (0xc1, 0xd1, 0xe1):
        w('gb_set_%s(g, gb_read16(g, g->sp)); g->sp = (u16)(g->sp + 2);\n' % RP[(op >> 4) & 3]); return False
    if op == 0xf1: w('gb_set_af(g, gb_read16(g, g->sp)); g->sp = (u16)(g->sp + 2);\n'); return False
    if op in (0xc5, 0xd5, 0xe5, 0xf5):
        v = 'gb_af(g)' if op == 0xf5 else 'gb_%s(g)' % RP[(op >> 4) & 3]
        w('{ const u16 v = %s; g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(v >> 8)); gb_write(g, g->sp, (u8)v); }%s\n' % (v, brk_check())); return False
    if op in (0xc2, 0xca, 0xd2, 0xda):
        w('if (%s) { gb_tick(g, 1); %s }\n' % (COND[(op >> 3) & 3], leave(i16)))
        if ei_after or last: w('  %s\n' % leave(ad(nxt))); return True
        return False
    if op == 0xc3: w('%s\n' % leave(i16)); return True
    if op == 0xe9: w('%s\n' % leave('gb_hl(g)')); return True
    if op in (0xc4, 0xcc, 0xd4, 0xdc):
        w('if (%s) { gb_tick(g, 3); g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(%s >> 8)); gb_write(g, g->sp, (u8)%s); %s }\n'
          % (COND[(op >> 3) & 3], ad(nxt), ad(nxt), leave(i16)))
        if ei_after or last: w('  %s\n' % leave(ad(nxt))); return True
        return False
    if op == 0xcd:
        w('{ const u16 t = %s; g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(%s >> 8)); gb_write(g, g->sp, (u8)%s); %s }\n' % (i16, ad(nxt), ad(nxt), leave('t'))); return True
    if (op & 0xc7) == 0xc7:
        w('g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(%s >> 8)); gb_write(g, g->sp, (u8)%s); %s\n' % (ad(nxt), ad(nxt), leave('0x%04x' % (op & 0x38)))); return True
    if op == 0xe0:
        w('gb_write(g, (u16)(0xff00 | %s), g->a);%s\n' % (i8, brk_check())); return False
    if op == 0xf0: w('g->a = gb_read(g, (u16)(0xff00 | %s));\n' % i8); return False
    if op == 0xe2: w('gb_write(g, (u16)(0xff00 | g->c), g->a);%s\n' % brk_check()); return False
    if op == 0xf2: w('g->a = gb_read(g, (u16)(0xff00 | g->c));\n'); return False
    if op == 0xea:
        chk = brk_check() if (tmpl or arg < 0x8000 or arg >= 0xff00) else ''
        w('gb_write(g, %s, g->a);%s\n' % (i16, chk)); return False
    if op == 0xfa: w('g->a = gb_read(g, %s);\n' % i16); return False
    if op == 0xe8: w('g->sp = gb_addsp(g, (s8)%s);\n' % i8); return False
    if op == 0xf8: w('gb_set_hl(g, gb_addsp(g, (s8)%s));\n' % i8); return False
    if op == 0xf9: w('g->sp = gb_hl(g);\n'); return False
    if op == 0xf3: w('g->ime = 0;\n'); return False
    if op == 0xfb: w('/* EI: on after the next instruction */\n'); return False
    w('g->pc = %s; g->halted = 1; return; /* locks up */\n' % ad(a)); return True

def alu(f, k, v):
    w = f.write
    if k == 0: w('gb_add8(g, %s, 0);\n' % v)
    elif k == 1: w('gb_add8(g, %s, 1);\n' % v)
    elif k == 2: w('g->a = gb_sub8f(g, %s, 0);\n' % v)
    elif k == 3: w('g->a = gb_sub8f(g, %s, 1);\n' % v)
    elif k == 4: w('gb_and8(g, %s);\n' % v)
    elif k == 5: w('gb_xor8(g, %s);\n' % v)
    elif k == 6: w('gb_or8(g, %s);\n' % v)
    else: w('(void)gb_sub8f(g, %s, 0);\n' % v)

def emit_block(f, name, blk, tmpl=False):
    f.write('void %s(Gb* g) {\n' % name)
    _base[0] = blk[0][0] if (tmpl and RAMANY) else None   # T99z88
    if _base[0] is not None: f.write('  const u16 B = g->pc;   /* T99z88: where the block runs */\n')
    ei = False; ended = False
    for i, (a, op, n, arg) in enumerate(blk):
        last = i == len(blk) - 1
        ended = emit_insn(f, a, op, n, arg, last, ei, tmpl)
        if ei and not ended:   # the instruction after EI ends the block, EI's effect applied after it (DI cancels it)
            f.write('  %sg->pc = %s; return;\n' % ('' if op == 0xf3 else 'g->ime = 1; ', ad(a + n))); ended = True
        if ended: break
        ei = op == 0xfb
    if not ended:
        a, op, n, arg = blk[-1]
        f.write('  %sg->pc = %s; return;\n' % ('g->ime = 1; ' if ei else '', ad(a + n)))
    f.write('}\n')
    _base[0] = None

if __name__ == '__main__':
    sys.exit(main())
