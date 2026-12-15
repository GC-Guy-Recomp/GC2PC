"""One-screen summary of converted games' logs (Ports/<Game>/<Exe>.log), for triage without reading whole logs.

usage: python logsummary.py <log or folder> [...]
Per game: frames shown, draws/copies per 30 frames (first/last), frame timing, hang/crash markers with the guest
main-thread backtrace, and the most repeated non-routine lines (what the game was doing over and over)."""
import collections, os, re, sys

NOISE = re.compile(r'^(\[frame|\[audio\]|\[texstats|\[tex\]|\[ttyd\] audio|OSAllocFromHeap|DVDReadPrio|\s+#\d+ (ntdll|KERNEL|\?)|  thread \d+:|\[prof\])')


def summarize(path):
    L = open(path, encoding='utf-8', errors='replace').read().splitlines()
    out = [f'=== {os.path.basename(os.path.dirname(path)) or path}  ({len(L)} lines)']
    fr = [l for l in L if re.match(r'\[frame \d+\] draws=', l)]
    tm = [l for l in L if 'timing: game+present' in l]
    if fr:
        last = int(re.match(r'\[frame (\d+)\]', fr[-1]).group(1))
        out.append(f'frames shown: ~{last}   first: {fr[min(1, len(fr) - 1)][fr[0].index("draws"):][:70]}')
        out.append(f'                       last:  {fr[-1][fr[-1].index("draws"):][:70]}')
    else:
        out.append('frames shown: 0 (never presented a frame)')
    if tm:
        ms = [float(re.search(r'avg ([\d.]+) ms', l).group(1)) for l in tm]
        out.append(f'frame interval avg: start {ms[0]:.1f} ms, median {sorted(ms)[len(ms) // 2]:.1f}, end {ms[-1]:.1f}')
    for i, l in enumerate(L):
        if '*** HANG' in l or '[crash]' in l.lower() or 'EXCEPTION' in l or '[abort]' in l:
            out.append('!! ' + l.strip()[:140])
            for k in L[i + 1:i + 12]:
                if 'guest thread 0' in k or k.strip().startswith(('lr ', '#')) and 'ntdll' not in k:
                    out.append('   ' + k.strip()[:120])
            break
    c = collections.Counter(l.strip()[:120] for l in L if l.strip() and not NOISE.match(l))
    out.append('most repeated:')
    for l, n in c.most_common(8): out.append(f'  {n:6d}  {l}')
    tail = [l for l in L if l.strip() and not NOISE.match(l)][-6:]
    out.append('last lines:')
    out += ['  ' + l.strip()[:140] for l in tail]
    return '\n'.join(out)


if __name__ == '__main__':
    for a in sys.argv[1:]:
        fs = [a] if os.path.isfile(a) else [os.path.join(r, f) for r, _, fl in os.walk(a) for f in fl
                                            if f.endswith('.log') and not f.endswith('_renderer.log')]
        for f in sorted(fs): print(summarize(f)); print()
