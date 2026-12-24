#!/usr/bin/env python3
"""The shaders in a job tools/hangdump.py has decoded, one instruction a
line, and the state no draw had set before the first one ran.

    hangdump.py HangJob -n core/linux -w > job.txt
    shaderdis.py job.txt [-a]        (-a: every draw's, not the first two's)

Instructions are numbered from the start of the shared memory: a draw's
vertex and fragment shaders are the ranges on its line (end, start)."""
import hashlib, re, sys
OP={0:'nop',1:'add',2:'mad',3:'mul',5:'dp3',6:'dp4',7:'dsx',8:'dsy',9:'mov',0xa:'movar',0xc:'rcp',0xd:'rsq',0xf:'select',0x10:'set',0x11:'exp',0x12:'log',0x13:'frc',0x14:'call',0x15:'ret',0x16:'branch',0x17:'texkill',0x18:'texld',0x19:'texldb',0x1a:'texldd',0x1b:'texldl',0x21:'sqrt',0x22:'sin',0x23:'cos',0x25:'floor',0x26:'ceil',0x27:'sign'}
C=['','gt','lt','ge','le','eq','ne','and','or','xor','not','nz','gez','gz','lez','lz']
G={0:'t',1:'i',2:'u',3:'u+128',4:'th'}
def sw(s): return ''.join('xyzw'[(s>>(2*i))&3] for i in range(4))
def src(use,reg,s,n,a,am,rg):
    if not use: return '-'
    if rg==7: return 'imm(%x)'%(reg|s<<9|n<<17|a<<18)
    return ('-' if n else '')+('|' if a else '')+'%s%d%s.%s'%(G.get(rg,'?%d'%rg),reg,'[a]' if am else '',sw(s))
def dis(w):
    a,b,c,d=w; op=(a&63)|((c>>16)&1)<<6
    o=OP.get(op,'op%02x'%op); cn=C[(a>>6)&31] if (a>>6)&31<16 else ''
    comps=(a>>23)&15
    dst='t%d.%s'%((a>>16)&127,''.join(x if comps>>i&1 else '_' for i,x in enumerate('xyzw'))) if a>>12&1 else '-'
    s0=src(b>>11&1,b>>12&511,b>>22&255,b>>30&1,b>>31,c&7,c>>3&7)
    s1=src(c>>6&1,c>>7&511,c>>17&255,c>>25&1,c>>26&1,c>>27&7,d&7)
    s2=src(d>>3&1,d>>4&511,d>>14&255,d>>22&1,d>>23&1,d>>25&7,d>>28&7)
    t=' tex%d.%s'%(a>>27,sw(b>>3&255)) if op in(0x18,0x19,0x1a,0x1b) else ''
    return '%s%s%s %s%s, %s, %s, %s'%(o,'.'+cn if cn else '','.sat' if a>>11&1 else '',dst,t,s0,s1,s2)
R=re.compile(r'^(>>)?\s*&(\w+)\s+0?(\w{5})\s.*= (\w{8})')
mem={}; draw=0; cur={}; seen={}
for l in open(sys.argv[1]):
    m=R.match(l)
    if m:
        ad=int(m[3],16); v=int(m[4],16); cur[ad]=v
        seen.setdefault(ad,draw)
    if 'DRAW' in l:
        draw+=1; code={k:v for k,v in cur.items() if 0xc000<=k<0xd000}
        print('--- draw',draw,l.strip()); print('  vs %08x ps %08x temps vs %x ps %x in %x'%tuple(cur.get(k,0) for k in(0x85c,0x101c,0x80c,0x100c,0x1008)))
        print('  code',hashlib.md5(repr(sorted(code.items())).encode()).hexdigest()[:8])
        if draw in(1,2) or '-a' in sys.argv:
            for p in range(0xc000,max(code)+1,16):
                try: print('  %2d'%((p-0xc000)//16),dis([code[p+4*i] for i in range(4)]))
                except KeyError: print('  gap')
print('First set only after draw 1:',' '.join('%05x'%k for k,v in sorted(seen.items()) if v>=1 and k<0xc000 and not 0x5000<=k<0x8000))
