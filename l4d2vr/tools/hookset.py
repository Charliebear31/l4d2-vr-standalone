# Takes the detour check out of every translated function the mod never detours (2026-12-23).
# pc2c --hookable gives each of the 197653 functions its own detour slot, read at every call; the mod uses ~126 of them.
#   hookset.py <hookset.txt> <bin folder> <host folder>          strip (only functions in the list keep the check)
#   hookset.py --undo <bin folder>                               put every check back
# hookset.txt = all addresses seen in "hooks: X detoured to" lines (315 logs) + mat_setvideomode. Also writes
# host/hookset.h, with which hooks.c logs an error if the mod ever detours a function that has no check.
# Run it again after regen.ps1 (that writes the checks back).
import sys, os, re, glob
from concurrent.futures import ThreadPoolExecutor
full = 'void f_%s(Cpu *c) { uint32_t t_ = __atomic_load_n(&hk_%s, __ATOMIC_RELAXED); if (__builtin_expect(t_ != 0, 0)) { call_ind(c, t_); return; } f_%s_orig(c); }'
bare = 'void f_%s(Cpu *c) { f_%s_orig(c); }'
rfull = re.compile(r'^void f_([0-9a-f]{8})\(Cpu \*c\) \{ uint32_t t_ = __atomic_load_n\(&hk_\1, __ATOMIC_RELAXED\); if \(__builtin_expect\(t_ != 0, 0\)\) \{ call_ind\(c, t_\); return; \} f_\1_orig\(c\); \}', re.M)
rbare = re.compile(r'^void f_([0-9a-f]{8})\(Cpu \*c\) \{ f_\1_orig\(c\); \}', re.M)
undo = sys.argv[1] == '--undo'
keep = set() if undo else {l.strip().lower() for l in open(sys.argv[1]) if l.strip()} | {'21ae14b0'}
seen = set()
def one(p):
    t = open(p, encoding='utf-8', newline='').read()
    n = [0, 0]
    def f(m):
        a = m.group(1)
        if a in keep: seen.add(a); n[1] += 1; return m.group(0)
        n[0] += 1; return bare % (a, a)
    if undo: r, n[0] = rbare.subn(lambda m: full % ((m.group(1),) * 3), t)
    else: r = rfull.sub(f, t)
    if r != t:
        q = p + '.tmp'
        with open(q, 'w', encoding='utf-8', newline='') as o: o.write(r)
        os.replace(q, p)
    return n
files = glob.glob(os.path.join(sys.argv[2], '*', 'gen', 'gen_[0-9]*.c'))
assert files
with ThreadPoolExecutor(6) as ex: res = list(ex.map(one, files))
print('files', len(files), 'changed', sum(r[0] for r in res), 'kept', sum(r[1] for r in res))
if not undo:
    miss = sorted(keep - seen)
    print('listed but not found with a check:', miss)
    with open(os.path.join(sys.argv[3], 'hookset.h'), 'w', newline='\n') as o:
        o.write('/* made by tools/hookset.py: the only functions that still look at their detour slot */\nstatic const uint32_t g_hookset[] = {\n')
        for a in sorted(keep): o.write('  0x%su,\n' % a)
        o.write('};\n')
