# usage: elf_jumptable.py <table_va hex> <n> [eboot.elf] : print n rel32 jump-table entries (entry, target = table+entry) and the program headers
import struct,sys
f=open(sys.argv[3] if len(sys.argv)>3 else 'eboot.elf','rb'); d=f.read(64)
phoff=struct.unpack_from('<Q',d,0x20)[0]; phn=struct.unpack_from('<H',d,0x38)[0]
f.seek(phoff); ph=[struct.unpack('<IIQQQQQQ',f.read(56)) for _ in range(phn)]
def rd(va,n):
    for t,fl,off,v,p,fs,ms,al in ph:
        if t==1 and v<=va<v+fs: f.seek(off+va-v); return f.read(n)
    return None
base=int(sys.argv[1],16); n=int(sys.argv[2])
b=rd(base,4*n)
for i in range(n):
    e=struct.unpack_from('<i',b,4*i)[0]; print(i,hex(e&0xffffffff),hex(base+e))
for t,fl,off,v,p,fs,ms,al in ph: print('PH',hex(t),hex(fl),hex(v),hex(fs),hex(ms))
