import sys,struct,collections
import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import ppc,dol
d=dol.Dol(sys.argv[1]); tot=0; bad=collections.Counter(); badx=[]
for base,blob in d.text():
    for i in range(0,len(blob),4):
        w=struct.unpack('>I',blob[i:i+4])[0]; tot+=1
        if ppc.decode(w) is None:
            bad[w>>26]+=1
            if len(badx)<12: badx.append((base+i,w))
print("insns",tot,"undecoded",sum(bad.values()),dict(bad))
for a,w in badx: print(hex(a),f"{w:08x}")
