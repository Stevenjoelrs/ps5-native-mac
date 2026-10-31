import sys, subprocess, collections
name=sys.argv[1]
import os
Q=os.environ.get("QEMU_X86_64","qemu-x86_64")
inp=open(name+".inp").read(); L=inp.splitlines()
o=subprocess.run([Q,"./%s.x86"%name],input=inp,capture_output=True,text=True).stdout.split()
g=subprocess.run(["./%s-O2"%name,name+".elf"],input=inp,capture_output=True,text=True).stdout.split()
def isnan32(x): return (x & 0x7f800000)==0x7f800000 and (x & 0x7fffff)
def isnan64(x): return (x>>52 & 0x7ff)==0x7ff and (x & (1<<52)-1)
cnt=collections.Counter(); ex={}
for l,x,y in zip(L,o,g):
    if x==y: continue
    f=l.split(); fn=f[0]; a=list(map(int,f[1:]))
    nan = isnan64 if fn in ('divsd_','subsd_','sqrtsd_','maxsd_','cvtsd2ss_','cvttsd2si_','cmpeqsd_','roundsd9_','fma213sd_','addsubpd_','mulpd2_') else isnan32
    if a[4]==1 and nan(a[1]&0xffffffffffffffff) and nan(a[2]): continue  # two-NaN choice (QEMU x87 rule)
    key=(fn, a[4], hex(int(x)^int(y)))
    cnt[key]+=1; ex.setdefault(key,(l,hex(int(x)),hex(int(y))))
for k,v in sorted(cnt.items()): print(v,k,ex[k])
