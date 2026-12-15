"""selfpatch: apply the code patches a game's own entry stub writes at start-up.

Some games (Activision/Neversoft: Tony Hawk's Pro Skater 3, probably the other THPS/THAW and Spider-Man titles) start in a tiny stub that
patches an instruction of the SDK start-up code in memory and then jumps to it - Tony Hawk's Pro Skater 3 turns the `bl main` at 0x800031fc
into `bl <wrapper>` through the uncached mirror (0xC00031fc).  A static translator sees only the original bytes, so the patched call
never happened: the wrapper (which creates the engine singleton before main) never ran and the game crashed on a NULL virtual call.

This runs the first straight-line instructions of the entry function with a constant-tracking mini interpreter (only li/lis/addi/ori/oris/
add/subf/mr and stores) and writes every stw to a known code address into the DOL before translation.  It stops at the first branch,
call or instruction it does not know, so it can only ever apply stores the entry function certainly performs first."""
import struct


def _sections(d):
    off = struct.unpack('>18I', d[0:72]); addr = struct.unpack('>18I', d[0x48:0x90]); size = struct.unpack('>18I', d[0x90:0xd8])
    return [(off[i], addr[i], size[i], i < 7) for i in range(18) if size[i]]


def apply(path, log=print, max_insns=96):
    d = bytearray(open(path, 'rb').read())
    entry = struct.unpack('>I', d[0xe0:0xe4])[0]
    secs = _sections(d)

    def locate(a):
        for off, ad, sz, is_text in secs:
            if ad <= a < ad + sz: return off + a - ad, is_text
        return None, False

    def fetch(a):
        o, _ = locate(a)
        return None if o is None else struct.unpack('>I', d[o:o + 4])[0]

    R = {i: None for i in range(32)}
    M32 = 0xffffffff
    pc = entry; patched = []
    for _ in range(max_insns):
        w = fetch(pc)
        if w is None: break
        op = w >> 26; rd = (w >> 21) & 31; ra = (w >> 16) & 31; rb = (w >> 11) & 31
        simm = w & 0xffff
        if simm & 0x8000: simm -= 0x10000
        uimm = w & 0xffff
        xo = (w >> 1) & 0x3ff
        if op == 15:                                  # addis / lis
            base = 0 if ra == 0 else R[ra]
            R[rd] = None if base is None else (base + (simm << 16)) & M32
        elif op == 14:                                # addi / li
            base = 0 if ra == 0 else R[ra]
            R[rd] = None if base is None else (base + simm) & M32
        elif op == 24 or op == 25:                    # ori / oris   (rd field is rS, ra is the destination)
            v = R[rd]; R[ra] = None if v is None else (v | (uimm << (16 if op == 25 else 0))) & M32
        elif op == 31 and xo == 444:                  # or / mr   (rS=rd field, rA destination, rB)
            a, b = R[rd], R[rb]; R[ra] = None if a is None or b is None else (a | b) & M32
        elif op == 31 and xo == 266:                  # add
            a, b = R[ra], R[rb]; R[rd] = None if a is None or b is None else (a + b) & M32
        elif op == 31 and xo == 40:                   # subf: rd = rb - ra
            a, b = R[ra], R[rb]; R[rd] = None if a is None or b is None else (b - a) & M32
        elif op == 31 and xo == 339:                  # mfspr (mflr ...)
            R[rd] = None
        elif op == 37:                                # stwu: the base register becomes the effective address
            R[ra] = None if R[ra] is None else (R[ra] + simm) & M32
        elif op == 36:                                # stw rS, d(rA)
            if R[ra] is not None and R[rd] is not None:
                ea = (R[ra] + simm) & M32
                a = (ea & 0x01ffffff) | 0x80000000 if (ea >> 28) in (0x8, 0xC) else ea
                o, is_text = locate(a)
                if o is not None and is_text:
                    old = struct.unpack('>I', d[o:o + 4])[0]
                    if old != R[rd]:
                        d[o:o + 4] = struct.pack('>I', R[rd]); patched.append((a, old, R[rd]))
        elif op in (47, 46, 32, 34, 40, 35, 38, 44, 45):   # stmw, lmw, lwz, lbz, lhz, stwx-like loads/stores of unknown data
            if op in (32, 34, 40): R[rd] = None
            if op == 46:
                for i in range(rd, 32): R[i] = None
        elif w == 0x60000000:                         # nop
            pass
        else:
            break                                     # branch, call or anything else: stop
        pc += 4
    if patched:
        open(path, 'wb').write(d)
        for a, old, new in patched:
            log(f'      self-patch: the entry stub rewrites {a:08x}: {old:08x} -> {new:08x}')
    return patched
