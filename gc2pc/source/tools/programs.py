"""T99z17 gc2pc_programs: programs a disc starts besides its own (program switch, plan: findings/Test_145_findings.md).

A disc can hold whole other programs and start them the console's way (read a loader to 0x81300000 with the new program's disc
offset at 0x812ffff8, jump there).  The Legend of Zelda: Collector's Edition keeps each of its games in a .tgc file (a GameCube
disc inside a file); demo and compilation discs use the same SDK format.  Every such program is translated here as program k
(1..n) into <out>/prog<k>/ and linked into the same exe: the symbols its generated files define get the prefix p<k>_, so two
programs at the same addresses do not clash, and prog_desc.c describes each program to the runtime (runtime/progsw.h).
Nothing here is looked up by game.  GC2PC_NO_PROGRAMS=1: the disc's own program only (as before).
"""
import os, re, struct, subprocess, sys, glob, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import tgc

# per-program globals the generated files define (func_table.c, modules.c); runtime/progsw.h lists the same set
GLOBALS = ['g_func_table', 'g_func_table_n', 'g_fname_table', 'g_fname_table_n', 'g_a2m_desc', 'g_a2m_disc', 'g_a2m_disc_n',
           'g_a2m_n', 'g_a2m_sig', 'g_ovl_desc', 'g_ovl_n', 'g_ovl_sig', 'g_ovl_slot', 'g_ovl_slot_n', 'g_live_hits', 'g_live_last',
           'g_live_n', 'g_live_names', 'g_arena_lo_init', 'g_arena_sda_hi', 'g_arena_sda_lo', 'g_arena_sda_ok', 'g_arq_defer_cb',
           'g_currheap_sda', 'g_currheap_sda_ok', 'g_dol_bss_end', 'g_game_DVDFSInit', 'g_game_id', 'g_hwbase_init',
           'g_legacy_sched', 'g_rel_hi', 'g_rel_lo', 'g_stack_addr_init', 'g_stack_end_init', 'g_vi_retrace_sda',
           'g_vi_retrace_sda_ok', 'rt_find_module', 'rt_module_at', 'rt_module_count', 'rt_module_data_range',
           'rt_module_data_range_i', 'rt_reset_module', 'rt_reset_module_i']


def fst_files(disc):
    """{path relative to files/ ('/'-separated, as on the disc): (disc offset, size)} from sys/fst.bin"""
    p = os.path.join(disc, 'sys', 'fst.bin')
    if not os.path.exists(p): return {}
    f = open(p, 'rb').read(); out = {}
    try:
        ents = tgc.fst_entries(f)
    except Exception:
        return {}
    stack = [(len(ents), '')]
    for i, (fl, nm, a, b) in enumerate(ents):
        if i == 0: continue
        while stack and i >= stack[-1][0]: stack.pop()
        base = stack[-1][1] if stack else ''
        q = base + '/' + nm if base else nm
        if fl: stack.append((b, q))
        else: out[q] = (a, b)
    return out


DOLPROG_MAX = 1 << 30   # T99z19: every plain DOL the program names is translated (the tester: accuracy over conversion time); GC2PC_NO_DOLPROG=1: none


def is_dol(head, size):
    """T99z19 gc2pc_dolprog: a plain DOL executable (header: 7 text + 11 data section offsets, addresses, sizes; bss; entry)"""
    if len(head) < 0x100 or size < 0x100: return False
    w = struct.unpack('>64I', head[:0x100])
    offs, addrs, sizes = w[0:18], w[18:36], w[36:54]
    bss_a, bss_s, entry = w[54], w[55], w[56]
    have_text = False
    for i in range(18):
        if not sizes[i]: continue
        if offs[i] < 0x100 or offs[i] + sizes[i] > size: return False
        if not (0x80000000 <= addrs[i] < 0x81800000) or addrs[i] + sizes[i] > 0x81800000: return False
        if i < 7 and addrs[i] <= entry < addrs[i] + sizes[i]: have_text = True
    return have_text and (bss_s == 0 or 0x80000000 <= bss_a < 0x81800000)


def find(disc):
    """[(relative path, host path, disc offset of the inner program's DOL, kind)] for every file on the disc that is a whole program:
    a .tgc (a disc inside a file) or a plain .dol other than the disc's own main.dol (T99z19: Call of Duty 2's prologue.dol)"""
    if os.environ.get('GC2PC_NO_PROGRAMS'): return []
    offs = fst_files(disc); out = []
    main = os.path.join(disc, 'sys', 'main.dol'); main_bytes = None
    for rel, (off, size) in sorted(offs.items()):
        hp = os.path.join(disc, 'files', *rel.split('/'))
        if size < 64 or not os.path.isfile(hp): continue
        with open(hp, 'rb') as fh: head = fh.read(0x100)
        if tgc.is_tgc(head):
            h = tgc.header(head)
            if not h[7] or not h[8]: continue   # no program in it
            out.append((rel, hp, off + h[7], 'tgc')); continue
        if rel.lower().endswith('.dol') and not os.environ.get('GC2PC_NO_DOLPROG') and is_dol(head, size):
            if main_bytes is None: main_bytes = open(main, 'rb').read() if os.path.exists(main) else b''
            if open(hp, 'rb').read() == main_bytes: continue   # the disc's own program again
            # only a DOL the disc's program names (Call of Duty 2 names each mission: "prologue", "%s.dol"); a stray build left on the
            # disc (a debug copy, a linker-map twin) is not started by the game and would only double the conversion
            stem = os.path.splitext(os.path.basename(rel))[0].lower().encode('latin-1', 'replace')
            ml = main_bytes.lower()
            if not any((a + stem + b) in ml for a in (b'\0', b'/') for b in (b'\0', b'.dol')):
                print(f'note: {rel} is a program file the disc\'s own program does not name: not translated'); continue
            out.append((rel, hp, off, 'dol'))
    return out


def unpack(disc, rel, hp, log=print, kind='tgc'):
    """the inner disc in <disc>/gc2pc_programs/<name>/ (written once; a size stamp tells when the .tgc changed).
    T99z19: a plain DOL gets a folder with sys/main.dol and the outer disc's header files, and no files/ and no fst.bin: it reads
    the outer disc (the runtime then keeps the disc's own files, rt.c psw_apply)"""
    name = re.sub(r'[^A-Za-z0-9_.-]+', '_', os.path.splitext(rel)[0])
    d = os.path.join(disc, 'gc2pc_programs', name); stamp = os.path.join(d, 'gc2pc_unpacked.txt')
    want = f'{kind} {os.path.getsize(hp)}\n' if kind != 'tgc' else f'{os.path.getsize(hp)}\n'
    if os.path.exists(stamp) and open(stamp).read() == want and os.path.exists(os.path.join(d, 'sys', 'main.dol')): return d, name
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d, exist_ok=True)
    if kind == 'dol':
        os.makedirs(os.path.join(d, 'sys'), exist_ok=True)
        shutil.copyfile(hp, os.path.join(d, 'sys', 'main.dol'))
        for f in ('boot.bin', 'bi2.bin', 'apploader.img'):
            src = os.path.join(disc, 'sys', f)
            if os.path.exists(src): shutil.copyfile(src, os.path.join(d, 'sys', f))
        log(f'program: {rel} is a plain DOL on this disc: translated from {d}')
    else:
        gid = tgc.unpack(hp, d, log)
        if gid is None: return None, name
    open(stamp, 'w').write(want)
    return d, name


def prefix_outputs(out, k, log=print):
    """rename every symbol program k's generated files define: f_XXXXXXXX, the host-function stubs, the per-program globals"""
    p = f'p{k}_'
    stubs = set()
    hs = os.path.join(out, 'hle_stubs.c')
    if os.path.exists(hs):
        stubs = set(re.findall(r'^void (hle_\w+)\(Ctx\* c\)\s*\{', open(hs, encoding='utf-8', errors='replace').read(), re.M))
    names = set(GLOBALS) | stubs
    word = re.compile(r'\b(' + '|'.join(sorted(map(re.escape, names), key=len, reverse=True)) + r')\b') if names else None
    fpat = re.compile(r'\bf_([0-9a-fA-F]{8})')
    n = 0
    for fn in sorted(glob.glob(os.path.join(out, '*.c')) + glob.glob(os.path.join(out, '*.h'))):
        t = open(fn, encoding='utf-8', errors='replace').read()
        t2 = fpat.sub(p + r'f_\1', t)
        if word: t2 = word.sub(lambda m: p + m.group(1), t2)
        if t2 != t: open(fn, 'w', encoding='utf-8', newline='\n').write(t2); n += 1
    log(f'program {k}: symbols renamed with the prefix {p} in {n} generated file(s) ({len(stubs)} host-function stub(s))')


def desc(out, k, name, dol_off, game_dir, entry):
    """prog_desc.c: the record runtime/progsw.h reads for program k (k = 0: the disc's own program)"""
    p = f'p{k}_' if k else ''
    gd = game_dir.replace('\\', '/').replace('"', '\\"')
    src = f'''/* generated by tools/programs.py (T99z17 program switch): program {k} ({name}) */
#include "rt.h"
#include "progsw.h"
PROGSW_DECLARE({p})
const GcProgram {p}g_program = PROGSW_RECORD({p}, {k}, "{name}", "{('prog%d.img' % k) if k else 'ttyd.img'}", 0x{entry:08x}u, 0x{dol_off:08x}u, "{gd}");
'''
    open(os.path.join(out, 'prog_desc.c'), 'w', newline='\n').write(src)


def list_file(out, progs):
    """programs.c in the main program's folder: every program of this exe, program 0 first"""
    lines = ['/* generated by tools/programs.py (T99z17 program switch) */', '#include "rt.h"', '#include "progsw.h"',
             'extern const GcProgram g_program;']
    for k, _ in progs: lines.append(f'extern const GcProgram p{k}_g_program;')
    lines.append('const GcProgram* const g_programs[] = {&g_program' + ''.join(f', &p{k}_g_program' for k, _ in progs) + '};')
    lines.append(f'const int g_programs_n = {1 + len(progs)};')
    open(os.path.join(out, 'programs.c'), 'w', newline='\n').write('\n'.join(lines) + '\n')


def image_entry(img):
    with open(img, 'rb') as f: h = f.read(16)
    return struct.unpack('>I', h[12:16])[0] if h[:8] == b'TTYDIMG1' else 0


def translate_all(disc, out, translate_py, log=print):
    """translate every inner program of the disc; returns [(k, name)]"""
    for old in glob.glob(os.path.join(out, 'prog[0-9]*')): shutil.rmtree(old, ignore_errors=True)
    progs = []
    for rel, hp, dol_off, kind in find(disc):
        d, name = unpack(disc, rel, hp, log, kind)
        if not d: continue
        k = len(progs) + 1; po = os.path.join(out, f'prog{k}')
        log(f'program {k}: {rel} (its program is at disc offset {dol_off:#x}): translating from {d}')
        rc = subprocess.call([sys.executable, '-I', translate_py, '--game', d, '--out', po, '--as-program', str(k)])
        if rc:
            log(f'note: program {k} ({rel}) did not translate (exit {rc}): left out'); shutil.rmtree(po, ignore_errors=True); continue
        img = os.path.join(po, 'ttyd.img')
        shutil.copyfile(img, os.path.join(po, f'prog{k}.img'))
        desc(po, k, name, dol_off, d if kind != 'dol' else '', image_entry(img))   # T99z19: '' = reads the disc's own files
        progs.append((k, name))
    return progs
