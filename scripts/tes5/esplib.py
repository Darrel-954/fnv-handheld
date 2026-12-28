# minimal TES5 plugin reader: tree of groups/records. Records: [sig, flags, fid, ts/ver bytes(8), raw payload as stored]
import struct
class G:
    __slots__=('label','gt','tail','kids')
    def __init__(s,label,gt,tail): s.label=label; s.gt=gt; s.tail=tail; s.kids=[]
class R:
    __slots__=('sig','flags','fid','tail','data')
    def __init__(s,*a): s.sig,s.flags,s.fid,s.tail,s.data=a
def rec(b,p):
    n,f,fid=struct.unpack_from('<III',b,p+4)
    return R(b[p:p+4],f,fid,b[p+16:p+24],b[p+24:p+24+n]),p+24+n
def subs(data):
    p=0; big=None
    while p<len(data):
        t=data[p:p+4]; n=struct.unpack_from('<H',data,p+4)[0]; p+=6
        if t==b'XXXX': big=struct.unpack_from('<I',data,p)[0]; p+=n; yield t,data[p-n:p]; continue
        if big is not None: n=big; big=None
        yield t,data[p:p+n]; p+=n
def load(path,tree=True):
    b=open(path,'rb').read(); hdr,p=rec(b,0)
    def walk(p,end):
        out=[]
        while p<end:
            if b[p:p+4]==b'GRUP':
                n,=struct.unpack_from('<I',b,p+4); gt,=struct.unpack_from('<I',b,p+12)
                g=G(b[p+8:p+12],gt,b[p+16:p+24]); g.kids=walk(p+24,p+n); out.append(g); p+=n
            else: r,p=rec(b,p); out.append(r)
        assert p==end; return out
    masters=[d.rstrip(b'\0').decode('cp1252') for t,d in subs(hdr.data) if t==b'MAST']
    return hdr,masters,walk(p,len(b)) if tree else None
