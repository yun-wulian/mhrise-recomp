"""Extract conservative read-only shader certificates from a completed, private baseline cache."""
import struct
from pathlib import Path
def fnv(buf):
    h=14695981039346656037
    for b in buf:h=((h^b)*1099511628211)&0xffffffffffffffff
    return h

def pure(words,stage):
    if len(words)<5 or words[0]!=0x07230203:return False
    pointers={};types={};glsl=set();entries=[];i=5;logical=False
    while i<len(words):
        n,op=words[i]>>16,words[i]&65535
        if n==0 or i+n>len(words):return False
        a=words[i+1:i+n];i+=n
        # Core declarations, scalar/vector arithmetic, image reads, structured control,
        # group value operations. Extensions with unrecognized memory semantics stay synchronous.
        if not (op<=217 or 245<=op<=257 or 333<=op<=366 or op in (4416,5380,5381)):return False
        if op in (99,):return False # OpImageWrite
        if op==17 and a[0] in (4,6,53,4441,4442,5347):return False
        if op==15:entries.append(a[0])
        if op==14:logical=a[0]==0
        if op==16 and a[1]==11:return False # Xfb
        if op in (71,72) and a[1 if op==71 else 2] in (36,37):return False
        if op==11:
            text=struct.pack("<"+"I"*(len(a)-1),*a[1:]).split(b"\0")[0]
            if text!=b"GLSL.std.450":return False
            glsl.add(a[0])
        if op==12 and (a[2] not in glsl or a[3] in (35,51) or not 1<=a[3]<=81):return False
        if op==32:types[a[0]]=a[1]
        if op in (55,57,59,65,66,67,70,83,169,245) and len(a)>=2 and a[0] in types:pointers[a[1]]=types[a[0]]
        if op in (62,63,64) and pointers.get(a[0]) not in (3,6,7):return False
    return logical and entries==[stage]

def extract(blob,certfile,out):
    if len(blob)<32 or blob[:8]!=b"NVSPIRV1" or struct.unpack_from("<I",blob,8)[0]!=1:raise ValueError("invalid baseline cache header")
    tf=struct.unpack_from("<Q",blob,16)[0]
    cert={tuple(int(w,16) for w in line.split()) for line in Path(certfile).read_text().splitlines() if line.strip()}
    accepted={};i=32
    while i<len(blob):
        if i+32>len(blob):raise ValueError("truncated record header")
        magic,size,a,b,checksum=struct.unpack_from("<IIQQQ",blob,i);i+=32
        if magic!=0x52565053 or i+size>len(blob):raise ValueError("corrupt record extent")
        buf=memoryview(blob)[i:i+size];i+=size
        key=(a,b)
        if key not in cert:continue
        accepted.pop(key,None)
        if fnv(buf)!=checksum:raise ValueError("certificate record checksum mismatch")
        stage,n=struct.unpack_from("<II",buf)
        if stage not in (0,4):continue
        k=8+4*n
        if k+4>size:raise ValueError("corrupt module extent")
        count=struct.unpack_from("<I",buf,k)[0];k+=4
        if k+72*count+108!=size:raise ValueError("invalid reflection")
        if any(struct.unpack_from("<I",buf,k+72*j+24)[0] for j in range(count)):continue
        if not pure(struct.unpack_from("<"+"I"*n,buf,8),stage):continue
        accepted[key]=(stage,struct.unpack_from("<I",buf,size-16)[0])
    if {s for s,_ in accepted.values()}!={0,4}:raise ValueError("no certified read-only VS/FS pair in baseline")
    Path(out).write_text(f"VIS1 {tf:016x}\n"+"".join(f"{a:016x} {b:016x} {s} {mask:08x}\n" for (a,b),(s,mask) in sorted(accepted.items())))
    return len(accepted)
if __name__=="__main__":
    import argparse
    p=argparse.ArgumentParser(__doc__);p.add_argument("cache",type=Path);p.add_argument("cert",type=Path);p.add_argument("out",type=Path)
    a=p.parse_args();print(extract(a.cache.read_bytes(),a.cert,a.out))

