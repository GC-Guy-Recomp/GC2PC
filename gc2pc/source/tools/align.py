"""Align discovered US pieces to JP decomp functions (banded DP, allows k:1 merges)."""
import sys,pickle,json
import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import symbols,analyze,cfg
INF=10**9
def align(us,us_real,jp,band=260,maxk=8):
    n,m=len(us),len(jp)
    us_sz=[u[1] for u in us]; jp_sz=[j['size'] for j in jp]
    pre=[0]
    for s in us_sz: pre.append(pre[-1]+s)
    dp={}; bk={}
    def get(i,j): return dp.get((i,j),INF)
    dp[(0,0)]=0
    for i in range(n+1):
        jlo=max(0,i-band); jhi=min(m,i+band)
        for j in range(jlo,jhi+1):
            c=get(i,j)
            if c>=INF: continue
            if i<n and c+12<get(i+1,j): dp[(i+1,j)]=c+12; bk[(i+1,j)]=('skipus',i,j)
            if j<m and c+12<get(i,j+1): dp[(i,j+1)]=c+12; bk[(i,j+1)]=('skipjp',i,j)
            if i<n and j<m:
                for k in range(1,maxk+1):
                    if i+k>n: break
                    if k>1 and us_real[i+k-1]: break
                    s=pre[i+k]-pre[i]; t=jp_sz[j]
                    if s==t: cost=0 if k==1 else k-1
                    elif k==1 and 0.6<=s/max(t,1)<=1.7: cost=4+abs(s-t)*6//max(t,1)
                    elif k>1 and abs(s-t)<=max(16,t//8): cost=6+k
                    else: continue
                    if c+cost<get(i+k,j+1): dp[(i+k,j+1)]=c+cost; bk[(i+k,j+1)]=('match',i,j,k,s==t)
    out=[]; i,j=n,m
    while (i,j)!=(0,0):
        b=bk[(i,j)]
        if b[0]=='match': out.append((b[1],b[3],b[2],b[4])); i,j=b[1],b[2]
        else: i,j=b[1],b[2]
    return out[::-1],dp[(n,m)]
