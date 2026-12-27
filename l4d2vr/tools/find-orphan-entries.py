# Code that only data points at, and that Ghidra never made a function: SEH filter/handler blocks
# (scope tables used by _except_handler4), C++ EH unwind funclets, CRT initializer table entries
# (d3d9 0x20593b19, called by ucrtbase _initterm: "call to 20593b19: not a translated function").
# Uses each binary's .reloc table, so only real pointers count, and lists every relocated dword in
# a data section that points into executable code no function covers, as a load address.
# Writes entries\<name>.txt for AddEntries.java (translate.ps1 -AddEntries).
# usage: python -I find-orphan-entries.py   (reads dll-bases.txt, E:\l4d2vr\in, E:\l4d2vr\bin)
import os, struct, bisect, sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# optional: <work folder with bin\ and in\> <folder for the lists> (a Steam update next to the one in use)
ROOT = sys.argv[1] if len(sys.argv) > 1 else r'E:\l4d2vr'
ENT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, 'entries')


def pe_info(d):
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    ib = struct.unpack_from('<I', d, pe + 0x34)[0]
    ns = struct.unpack_from('<H', d, pe + 6)[0]
    oh = struct.unpack_from('<H', d, pe + 20)[0]
    ddir = pe + 24 + 96          # PE32 optional header: data directories at +96
    rel_rva, rel_size = struct.unpack_from('<II', d, ddir + 5 * 8)
    secs = []
    for i in range(ns):
        o = pe + 24 + oh + 40 * i
        vs, va, rs, ro = struct.unpack_from('<IIII', d, o + 8)
        ch = struct.unpack_from('<I', d, o + 36)[0]
        secs.append((va, max(vs, rs), ro, rs, ch))
    return ib, secs, rel_rva, rel_size


def rva_to_off(secs, rva):
    for va, vs, ro, rs, ch in secs:
        if va <= rva < va + rs: return ro + rva - va
    return None


def relocs(d, secs, rel_rva, rel_size):
    off = rva_to_off(secs, rel_rva)
    out = []
    if off is None: return out
    end = off + rel_size
    while off + 8 <= end:
        page, size = struct.unpack_from('<II', d, off)
        if size < 8: break
        for k in range((size - 8) // 2):
            e = struct.unpack_from('<H', d, off + 8 + 2 * k)[0]
            if e >> 12 == 3: out.append(page + (e & 0xfff))     # IMAGE_REL_BASED_HIGHLOW
        off += size
    return out


def main():
    os.makedirs(ENT, exist_ok=True)
    total = 0
    for line in open(os.path.join(HERE, 'dll-bases.txt')):
        p = line.split('#')[0].split()
        if len(p) < 2: continue
        name, lb = p[0], int(p[1], 16)
        ind = os.path.join(ROOT, 'in', name)
        ft = os.path.join(ROOT, 'bin', name, 'funcs.tsv')
        if not os.path.isdir(ind) or not os.path.exists(ft): continue
        d = open(os.path.join(ind, os.listdir(ind)[0]), 'rb').read()
        ib, secs, rr, rsz = pe_info(d)
        rng = []
        for l in open(ft):
            q = l.rstrip('\n').split('\t')
            if len(q) < 3: continue
            for part in q[2].replace(';', ',').split(','):
                ab = part.split('-')
                if len(ab) == 2:
                    try: rng.append((int(ab[0], 16), int(ab[1], 16)))
                    except ValueError: pass
        rng.sort()
        starts = [r[0] for r in rng]
        maxlen = max((b - a for a, b in rng), default=0)

        def covered(v):
            i = bisect.bisect_right(starts, v) - 1
            while i >= 0 and v - starts[i] <= maxlen:
                if rng[i][0] <= v <= rng[i][1]: return True
                i -= 1
            return False

        def exec_rva(rva):
            return any(va <= rva < va + vs and ch & 0x20000000 for va, vs, ro, rs, ch in secs)

        hits = set()
        allrel = relocs(d, secs, rr, rsz)
        # relocated dwords in code: operands and jump tables; nothing starts on/inside one
        crel = set(r for r in allrel if exec_rva(r))

        def in_reloc(v):
            return any(k in crel for k in range(v - 3, v + 1))
        for r in allrel:
            if exec_rva(r): continue                    # pointers inside code: jump tables etc.
            off = rva_to_off(secs, r)
            if off is None or off + 4 > len(d): continue
            v = struct.unpack_from('<I', d, off)[0] - ib
            if not exec_rva(v) or in_reloc(v): continue
            g = lb + v
            if not covered(g): hits.add(g)
        with open(os.path.join(ENT, name + '.txt'), 'w') as f:
            f.write('# code only data points at (tools/find-orphan-entries.py)\n')
            for h in sorted(hits): f.write('%08x\n' % h)
        total += len(hits)
        print('%-20s %5d' % (name, len(hits)))
    print('total', total)


if __name__ == '__main__':
    main()
