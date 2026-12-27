# Does the L4D2VR mod still find its functions after a Steam update?
# Looks up every Offset signature of modsrc/L4D2VR/offsets.h in two copies of the game DLLs and
# prints where each was and is now. Also finds the extra hook targets of entries/client.txt
# (addresses inside other functions) in the new DLL by their code bytes, relocations masked.
# usage: python -I check-mod-sigs.py <old folder with <name>/x.dll> <new folder>
import os, re, struct, sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OLD, NEW = sys.argv[1], sys.argv[2]
bases = {}
for l in open(os.path.join(HERE, 'dll-bases.txt')):
    p = l.split('#')[0].split()
    if len(p) >= 2: bases[p[0]] = int(p[1], 16)


class Img:
    """a PE file laid out as in memory"""
    def __init__(self, root, name):
        d = os.path.join(root, name)
        b = open(os.path.join(d, os.listdir(d)[0]), 'rb').read()
        pe = struct.unpack_from('<I', b, 0x3c)[0]
        ns, = struct.unpack_from('<H', b, pe + 6); oh, = struct.unpack_from('<H', b, pe + 20)
        size, = struct.unpack_from('<I', b, pe + 24 + 56)
        m = bytearray(size); m[:0x400] = b[:0x400]
        for i in range(ns):
            vs, va, rs, ro = struct.unpack_from('<IIII', b, pe + 24 + oh + 40 * i + 8)
            m[va:va + min(rs, size - va)] = b[ro:ro + min(rs, size - va)]
        self.m = bytes(m); self.rel = set()
        rr, rz = struct.unpack_from('<II', b, pe + 24 + 96 + 40)
        off = rr
        while off + 8 <= rr + rz:
            page, sz = struct.unpack_from('<II', self.m, off)
            if sz < 8: break
            for k in range((sz - 8) // 2):
                e, = struct.unpack_from('<H', self.m, off + 8 + 2 * k)
                if e >> 12 == 3: self.rel.add(page + (e & 0xfff))
            off += sz


cache = {}
def img(root, n):
    if (root, n) not in cache:
        cache[root, n] = Img(root, n) if os.path.isdir(os.path.join(root, n)) else None
    return cache[root, n]


def rx(sig): return re.compile(b''.join(b'.' if x.startswith('?') else re.escape(bytes([int(x, 16)])) for x in sig.split()), re.S)
def hits(i, r): return [m.start() for m in r.finditer(i.m)]


bad = n = 0
src = open(os.path.join(HERE, 'modsrc', 'L4D2VR', 'offsets.h'), encoding='utf-8', errors='replace').read()
for m in re.finditer(r'Offset\s+(\w+)\s*=\s*\{\s*"(\w+)\.dll"\s*,\s*(\w+)\s*,\s*"([^"]+)"([^}]*)\}', src):
    name, dll, off, sig, rest = m.groups(); off = int(off, 0); dll = dll.lower()
    a, b = img(OLD, dll), img(NEW, dll)
    if not a or not b: continue
    n += 1; r = rx(sig); ha, hb = hits(a, r), hits(b, r)
    note = ''
    if not hb: note = 'LOST' if ha else 'was not found before either'
    elif len(ha) != len(hb): note = 'match count changed'
    if note.startswith(('LOST', 'match')): bad += 1
    print('%-44s %-12s old %s new %s %s%s' % (name, dll, [hex(x) for x in ha[:3]], [hex(x) for x in hb[:3]], note, ' (optional)' if 'true' in rest else ''))
print('%d signatures, %d lost or ambiguous' % (n, bad))

a, b = img(OLD, 'client'), img(NEW, 'client'); base = bases['client']
for l in open(os.path.join(HERE, 'entries', 'client.txt')):
    l = l.split('#')[0].strip()
    if not l: continue
    o = int(l, 16) - base
    for back, size in ((0, 24), (0, 40), (16, 56), (32, 96)):
        p = b''; i = o - back
        while i < o - back + size:
            if i in a.rel: p += b'....'; i += 4
            elif a.m[i] in (0xe8, 0xe9): p += re.escape(a.m[i:i + 1]) + b'....'; i += 5
            else: p += re.escape(a.m[i:i + 1]); i += 1
        h = hits(b, re.compile(p, re.S))
        if len(h) == 1: break
    print('entry %s -> %s' % (l, ['%08x' % (x + back + base) for x in h[:4]]))
