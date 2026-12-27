# Turns "code patch: ADDR size 4 bytes ..." lines of a run log (host/hooks.c) into
# patched\<module>.txt: "<imm32 address> <original value>" for pc2c --patched.
# Then: tools\regen.ps1 -Only <module>, and rebuild.
# usage: python -I find-code-patches.py <l4d2vr folder> <run log>
import os, re, struct, sys

root, logf = sys.argv[1], sys.argv[2]
mods = []
for line in open(os.path.join(root, 'dll-bases.txt')):
    line = line.split('#')[0].strip()
    if not line: continue
    name, base, rel = line.split(None, 2)
    mods.append((int(base, 16), name))
mods.sort()

def module_of(a):
    best = None
    for b, n in mods:
        if b <= a: best = (b, n)
    return best

def file_dword(name, base, a):
    d = os.path.join('E:\\l4d2vr\\in', name)
    f = os.path.join(d, os.listdir(d)[0])
    b = open(f, 'rb').read()
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    ns, so = struct.unpack_from('<H', b, pe + 6)[0], struct.unpack_from('<H', b, pe + 20)[0]
    rva = a - base
    for i in range(ns):
        vs, va, rs, ro = struct.unpack_from('<IIII', b, pe + 24 + so + 40 * i + 8)
        if va <= rva < va + max(vs, rs):
            return struct.unpack_from('<I', b, ro + rva - va)[0]
    return None

out = {}
for line in open(logf, encoding='utf-8', errors='replace'):
    m = re.search(r'code patch: ([0-9a-f]{8}) size (\d+)', line)
    if not m: continue
    a, n = int(m.group(1), 16), int(m.group(2))
    if n != 4:
        print('skipped %08x: %d bytes written (only imm32 patches are handled)' % (a, n)); continue
    mod = module_of(a)
    if not mod: print('skipped %08x: in no module' % a); continue
    v = file_dword(mod[1], mod[0], a)
    if v is None: print('skipped %08x: not in a section of %s' % (a, mod[1])); continue
    out.setdefault(mod[1], {})[a] = v

os.makedirs(os.path.join(root, 'patched'), exist_ok=True)
for name, sites in out.items():
    p = os.path.join(root, 'patched', name + '.txt')
    with open(p, 'w', newline='\n') as w:
        w.write('# run-time patched immediates (tools/find-code-patches.py from %s)\n' % os.path.basename(logf))
        for a in sorted(sites): w.write('%08x %08x\n' % (a, sites[a]))
    print('%s: %d sites -> %s' % (name, len(sites), p))
