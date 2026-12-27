import re,sys
FR={'pads':12000/43.8,'nopads':12000/35.1}   # frames in the 12 s
def load(p,incl):
    d={}
    for line in open(p,encoding='utf-8',errors='replace'):
        if incl: m=re.match(r'\s*([\d.]+)%\s+([\d.]+)%\s+(\d+)\s+(\S.*)$',line)
        else: m=re.match(r'\s*([\d.]+)%\s+(\d+)\s+(\S.*)$',line)
        if not m: continue
        if incl: d[m.group(4).strip()]=float(m.group(1))
        else: d[m.group(3).strip()]=float(m.group(1))
    return d
tot={}
for n in ('pads','nopads'):
    for line in open(r'E:\l4d2vr\fixbench\rep-%s.txt'%n,encoding='utf-8',errors='replace'):
        m=re.match(r'Samples: (\d+)',line)
        if m: tot[n]=int(m.group(1))
print('samples',tot)
def ms(pct,n): return pct/100*tot[n]/FR[n]   # ms per frame (1 sample = 1 ms)
mods=[(0x20000000,'d3d9'),(0x21a00000,'engine'),(0x22700000,'matsys'),(0x22e00000,'studiorender'),(0x24100000,'vguimatsurface'),(0x25800000,'client'),(0x26300000,'server'),(0x27000000,'ucrt')]
def nm(s):
    m=re.match(r'f_([0-9a-f]{8})',s)
    if not m: return s[:44]
    a=int(m.group(1),16); b=None
    for base,name in mods:
        if a>=base: b=(base,name)
    return '%s+%x%s'%(b[1],a-b[0],' (orig)' if s.endswith('_orig') else '') if b else s
for incl,title in ((True,'INCLUSIVE'),(False,'SELF')):
    a=load(r'E:\l4d2vr\fixbench\%s-pads.txt'%('rep' if incl else 'self'),incl); b=load(r'E:\l4d2vr\fixbench\%s-nopads.txt'%('rep' if incl else 'self'),incl)
    ks=sorted(set(a)|set(b), key=lambda k:-(ms(a.get(k,0),'pads')-ms(b.get(k,0),'nopads')))
    print(title,'ms/frame: pads nopads diff   (on-CPU total %.1f vs %.1f)'%(tot['pads']/FR['pads'],tot['nopads']/FR['nopads']))
    for k in ks[:45 if incl else 30]:
        print('  %5.2f %5.2f %+6.2f  %s'%(ms(a.get(k,0),'pads'),ms(b.get(k,0),'nopads'),ms(a.get(k,0),'pads')-ms(b.get(k,0),'nopads'),nm(k)))