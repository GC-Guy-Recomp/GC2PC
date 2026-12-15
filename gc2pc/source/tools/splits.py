import re
def load(path):
    """-> list of (unit, {section:(start,end)})"""
    units=[];cur=None
    for l in open(path,encoding='utf-8',errors='replace'):
        l=l.rstrip('\n')
        if not l.strip() or l.startswith('Sections:'): continue
        if not l.startswith('\t') and l.rstrip().endswith(':') and not l.startswith(' '):
            cur=(l.rstrip()[:-1],{}); units.append(cur); continue
        if cur is not None:
            m=re.match(r'\s+(\.\w+)\s+start:0x([0-9A-Fa-f]+)\s+end:0x([0-9A-Fa-f]+)',l)
            if m: cur[1][m.group(1)]=(int(m.group(2),16),int(m.group(3),16))
    return units
