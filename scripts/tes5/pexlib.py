# pexlib: read/write Skyrim Papyrus .pex (big-endian) with full fidelity, and a small builder for new scripts.
# Format: header (magic FA57C0DE, 3.x, game 1, time, source/user/machine), string table, debug info, user flags, objects.
import struct
OPS={0:('nop',0),1:('iadd',3),2:('fadd',3),3:('isub',3),4:('fsub',3),5:('imul',3),6:('fmul',3),7:('idiv',3),8:('fdiv',3),9:('imod',3),
     10:('not',2),11:('ineg',2),12:('fneg',2),13:('assign',2),14:('cast',2),15:('cmp_eq',3),16:('cmp_lt',3),17:('cmp_le',3),18:('cmp_gt',3),
     19:('cmp_ge',3),20:('jmp',1),21:('jmpt',2),22:('jmpf',2),23:('callmethod',3),24:('callparent',2),25:('callstatic',3),26:('return',1),
     27:('strcat',3),28:('propget',3),29:('propset',3),30:('array_create',2),31:('array_length',2),32:('array_getelement',3),
     33:('array_setelement',3),34:('array_findelement',4),35:('array_rfindelement',4)}
OPN={v[0]:k for k,v in OPS.items()}
VARARG=(23,24,25)
class R:
    def __init__(s,b): s.b=b; s.p=0
    def u(s,f): v=struct.unpack_from('>'+f,s.b,s.p); s.p+=struct.calcsize('>'+f); return v[0] if len(v)==1 else v
    def ws(s): n=s.u('H'); v=s.b[s.p:s.p+n]; s.p+=n; return v
class Wr:
    def __init__(s): s.o=bytearray()
    def u(s,f,*v): s.o+=struct.pack('>'+f,*v)
    def ws(s,v): s.u('H',len(v)); s.o+=v
# values: ('n',) none, ('i',idx) identifier, ('s',idx) string, ('int',v), ('f',v), ('b',v)  (idx into string table)
def rval(r):
    t=r.u('B')
    if t==0: return ('n',)
    if t in (1,2): return (('i','s')[t-1],r.u('H'))
    if t==3: return ('int',r.u('i'))
    if t==4: return ('f',r.u('f'))
    if t==5: return ('b',r.u('B'))
    raise ValueError(t)
def wval(w,v):
    k=v[0]
    if k=='n': w.u('B',0)
    elif k in ('i','s'): w.u('B',1 if k=='i' else 2); w.u('H',v[1])
    elif k=='int': w.u('B',3); w.u('i',v[1])
    elif k=='f': w.u('B',4); w.u('f',v[1])
    elif k=='b': w.u('B',5); w.u('B',v[1])
def rfunc(r):
    f={'ret':r.u('H'),'doc':r.u('H'),'uflags':r.u('I'),'flags':r.u('B')}
    f['params']=[(r.u('H'),r.u('H')) for i in range(r.u('H'))]
    f['locals']=[(r.u('H'),r.u('H')) for i in range(r.u('H'))]
    code=[]
    for i in range(r.u('H')):
        op=r.u('B'); a=[rval(r) for j in range(OPS[op][1])]
        if op in VARARG: n=rval(r); a.append(n); a+=[rval(r) for j in range(n[1])]
        code.append((op,a))
    f['code']=code; return f
def wfunc(w,f):
    w.u('HHIB',f['ret'],f['doc'],f['uflags'],f['flags'])
    for k in ('params','locals'):
        w.u('H',len(f[k]))
        for a,b in f[k]: w.u('HH',a,b)
    w.u('H',len(f['code']))
    for op,a in f['code']:
        w.u('B',op)
        for v in a: wval(w,v)
def read(b):
    r=R(b); P={}
    P['hdr']=r.u('IBBHQ'); P['src']=r.ws(); P['user']=r.ws(); P['machine']=r.ws()
    P['strings']=[r.ws() for i in range(r.u('H'))]
    P['debug']=None
    if r.u('B'):
        t=r.u('Q'); fs=[]
        for i in range(r.u('H')):
            a=r.u('HHHB'); n=r.u('H'); fs.append((a,[r.u('H') for j in range(n)]))
        P['debug']=(t,fs)
    P['uflags']=[(r.u('H'),r.u('B')) for i in range(r.u('H'))]
    objs=[]
    for i in range(r.u('H')):
        o={'name':r.u('H')}; r.u('I'); o.update(parent=r.u('H'),doc=r.u('H'),uflags=r.u('I'),autostate=r.u('H'))
        o['vars']=[(r.u('H'),r.u('H'),r.u('I'),rval(r)) for j in range(r.u('H'))]
        props=[]
        for j in range(r.u('H')):
            p={'name':r.u('H'),'type':r.u('H'),'doc':r.u('H'),'uflags':r.u('I'),'flags':r.u('B')}
            if p['flags']&4: p['auto']=r.u('H')
            else:
                if p['flags']&1: p['get']=rfunc(r)
                if p['flags']&2: p['set']=rfunc(r)
            props.append(p)
        o['props']=props
        o['states']=[(r.u('H'),[(r.u('H'),rfunc(r)) for k in range(r.u('H'))]) for j in range(r.u('H'))]
        objs.append(o)
    P['objects']=objs; assert r.p==len(b); return P
def write(P):
    w=Wr(); w.u('IBBHQ',*P['hdr']); w.ws(P['src']); w.ws(P['user']); w.ws(P['machine'])
    w.u('H',len(P['strings']))
    for s in P['strings']: w.ws(s)
    if P['debug'] is None: w.u('B',0)
    else:
        w.u('B',1); t,fs=P['debug']; w.u('Q',t); w.u('H',len(fs))
        for a,lines in fs:
            w.u('HHHB',*a); w.u('H',len(lines))
            for x in lines: w.u('H',x)
    w.u('H',len(P['uflags']))
    for a,b in P['uflags']: w.u('HB',a,b)
    w.u('H',len(P['objects']))
    for o in P['objects']:
        ow=Wr(); ow.u('HHIH',o['parent'],o['doc'],o['uflags'],o['autostate'])
        ow.u('H',len(o['vars']))
        for n,t,uf,v in o['vars']: ow.u('HHI',n,t,uf); wval(ow,v)
        ow.u('H',len(o['props']))
        for p in o['props']:
            ow.u('HHHIB',p['name'],p['type'],p['doc'],p['uflags'],p['flags'])
            if p['flags']&4: ow.u('H',p['auto'])
            else:
                if p['flags']&1: wfunc(ow,p['get'])
                if p['flags']&2: wfunc(ow,p['set'])
        ow.u('H',len(o['states']))
        for sn,fns in o['states']:
            ow.u('HH',sn,len(fns))
            for fnm,f in fns: ow.u('H',fnm); wfunc(ow,f)
        w.u('H',o['name']); w.u('I',len(ow.o)+4); w.o+=ow.o
    return bytes(w.o)
