import re,sys,collections
def load(p):
    mods=collections.defaultdict(list); pages=collections.defaultdict(list); frames=[]
    for line in open(p,encoding='utf-8',errors='replace'):
        m=re.search(r't1mod:\s+([\d.]+)%\s+\S+\s+(\S+)',line)
        if m: mods[m.group(2)].append(float(m.group(1)))
        m=re.search(r't1page:\s+([\d.]+)%\s+(\S+)',line)
        if m: pages[m.group(2)].append(float(m.group(1)))
        m=re.search(r't1prof: 4000 samples, (\d+) frames',line)
        if m: frames.append(int(m.group(1)))
    k=3
    f=sum(frames[-k:])/k
    return {a:sum(v[-k:])/k for a,v in mods.items()},{a:sum(v[-k:])/k for a,v in pages.items()},f
a,ap,af=load(sys.argv[1]); b,bp,bf=load(sys.argv[2])
ma=4000.0/af; mb=4000.0/bf
print('ms per frame: pads %.1f  nopads %.1f'%(ma,mb))
print('module ms/frame: pads, nopads, diff')
for k in sorted(set(a)|set(b), key=lambda k:-(a.get(k,0)*ma-b.get(k,0)*mb)):
    print('  %-18s %5.1f %5.1f  %+5.1f'%(k,a.get(k,0)*ma/100,b.get(k,0)*mb/100,(a.get(k,0)*ma-b.get(k,0)*mb)/100))
print('pages on stack, ms/frame: pads, nopads, diff (top 40 by diff)')
for k in sorted(set(ap)|set(bp), key=lambda k:-(ap.get(k,0)*ma-bp.get(k,0)*mb))[:40]:
    print('  %-28s %5.1f %5.1f  %+5.1f'%(k,ap.get(k,0)*ma/100,bp.get(k,0)*mb/100,(ap.get(k,0)*ma-bp.get(k,0)*mb)/100))