# Lists the files in a Valve VPK (v1/v2, single file or _dir.vpk).
# usage: python -I vpkls.py <file.vpk>
import struct, sys

b = open(sys.argv[1], 'rb').read()
sig, ver, tree = struct.unpack_from('<III', b, 0)
if sig != 0x55aa1234: sys.exit('not a vpk')
p = 12 if ver == 1 else 28
end = p + tree

def cstr():
    global p
    e = b.index(b'\0', p); s = b[p:e].decode('latin-1'); p = e + 1; return s

total = 0
while p < end:
    ext = cstr()
    if not ext: break
    while True:
        path = cstr()
        if not path: break
        while True:
            name = cstr()
            if not name: break
            crc, pre, arc, off, ln, term = struct.unpack_from('<IHHIIH', b, p); p += 18 + pre
            total += ln + pre
            print('%9d  %s/%s.%s' % (ln + pre, path.strip(' '), name, ext))
print('total %d bytes' % total)
