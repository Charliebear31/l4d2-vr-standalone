# After a Steam update: every function entry of the old translation should exist in the new one.
# Finds each old entry in the new DLL by its code bytes (relocations and call/jump displacements
# masked), near the place its neighbours moved to, and adds those the new analysis did not make a
# function to the entry list for translate.ps1 -AddEntries.
# usage: python -I carry-entries.py <old work folder> <new work folder> <entries folder> name...
import bisect, os, struct, sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OLD, NEW, ENT = sys.argv[1:4]
bases = {}
for l in open(os.path.join(HERE, 'dll-bases.txt')):
    p = l.split('#')[0].split()
    if len(p) >= 2: bases[p[0]] = int(p[1], 16)


def load(root, name):
    d = os.path.join(root, 'in', name)
    b = open(os.path.join(d, os.listdir(d)[0]), 'rb').read()
    pe, = struct.unpack_from('<I', b, 0x3c); ns, = struct.unpack_from('<H', b, pe + 6); oh, = struct.unpack_from('<H', b, pe + 20)
    size, = struct.unpack_from('<I', b, pe + 24 + 56); m = bytearray(size); ex = []
    for i in range(ns):
        vs, va, rs, ro = struct.unpack_from('<IIII', b, pe + 24 + oh + 40 * i + 8); ch, = struct.unpack_from('<I', b, pe + 24 + oh + 40 * i + 36)
        m[va:va + min(rs, size - va)] = b[ro:ro + min(rs, size - va)]
        if ch & 0x20000000: ex.append((va, va + vs))
    rr, rz = struct.unpack_from('<II', b, pe + 24 + 96 + 40); off = rr
    while off + 8 <= rr + rz:                     # relocated dwords -> 0
        page, sz = struct.unpack_from('<II', m, off)
        if sz < 8: break
        ents = struct.unpack_from('<%dH' % ((sz - 8) // 2), m, off + 8)
        for e in ents:
            if e >> 12 == 3: m[page + (e & 0xfff):page + (e & 0xfff) + 4] = b'\0\0\0\0'
        off += sz
    # rel32 of E8/E9/0F8x whose target is inside the code -> 0 (a false hit masks the same bytes in both)
    for lo, hi in ex:
        i = lo
        while i < hi - 6:
            c = m[i]; k = 1 if c in (0xe8, 0xe9) else 2 if c == 0x0f and 0x80 <= m[i + 1] <= 0x8f else 0
            if k:
                t = i + k + 4 + struct.unpack_from('<i', m, i + k)[0]
                if lo <= t < hi: m[i + k:i + k + 4] = b'\0\0\0\0'; i += k + 4; continue
            i += 1
    return bytes(m), ex


def funcs(root, name, base):
    s = set()
    for l in open(os.path.join(root, 'bin', name, 'funcs.tsv')):
        try: s.add(int(l.split('\t')[0], 16) - base)
        except ValueError: pass
    return s


for name in sys.argv[4:]:
    base = bases[name]
    a, ax = load(OLD, name); b, bx = load(NEW, name)
    fa, fb = sorted(funcs(OLD, name, base)), funcs(NEW, name, base)
    delta, miss, lost = 0, [], []
    for f in fa:
        hit = None
        for n in (48, 24, 12):
            k = a[f:f + n]
            if b[f + delta:f + delta + n] == k and n == 48: hit = f + delta; break
            w = 0x800; lo = max(0, f + delta - w); z = b[lo:f + delta + w + n]
            c = []; i = z.find(k)
            while i >= 0: c.append(lo + i); i = z.find(k, i + 1)
            if len(c) == 1 or (c and f + delta in c): hit = f + delta if f + delta in c else c[0]; break
        if hit is None: lost.append(f); continue
        if n == 48: delta = hit - f
        if hit not in fb: miss.append(hit)
    miss = sorted(set(miss))
    print('%s: %d old entries, %d new; matched but not a function now: %d; not found: %d' % (name, len(fa), len(fb), len(miss), len(lost)))
    if miss: print('   e.g. ' + ' '.join('%08x' % (x + base) for x in miss[:8]))
    if lost: print('   not found e.g. (old) ' + ' '.join('%08x' % (x + base) for x in lost[:8]))
    p = os.path.join(ENT, name + '.txt')
    t = open(p).read().rstrip('\n') if os.path.exists(p) else ''
    have = {l.strip() for l in t.split('\n')}
    add = ['%08x' % (x + base) for x in miss if '%08x' % (x + base) not in have]
    if add: open(p, 'w', newline='\n').write(t + '\n# entries of the previous translation (tools/carry-entries.py)\n' + '\n'.join(add) + '\n')
