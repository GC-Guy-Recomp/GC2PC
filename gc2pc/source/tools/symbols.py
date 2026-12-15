import re
LINE=re.compile(r'^(\S+) = (\.\w+):0x([0-9A-Fa-f]+);\s*//\s*(.*)$')
def load(path):
    out=[]
    for l in open(path,encoding='utf-8',errors='replace'):
        m=LINE.match(l.strip())
        if not m: continue
        name,sec,addr,attrs=m.groups(); d={'name':name,'sec':sec,'addr':int(addr,16)}
        for a in attrs.split():
            if ':' in a:
                k,v=a.split(':',1); d[k]=int(v,16) if k=='size' else v
        out.append(d)
    return out
