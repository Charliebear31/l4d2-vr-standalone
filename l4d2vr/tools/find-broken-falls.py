# Lists every place where translated code would continue at an address with no instruction and
# no function: an instruction that falls through (not JMP/RET/INT3/HLT/UD2) whose next address is
# not the next exported instruction and not a function entry. pc2c turns that into
# call_ind(next) -> "FATAL: call to X: not a translated function". Each is a future crash.
# usage: python -I find-broken-falls.py <bin dir> [module ...]
import os, sys

CALLS = os.environ.get('FALLS_CALLS') == '1'   # also list calls (some callees never return)
TERM = ('JMP', 'RET', 'INT3', 'HLT', 'UD2', 'IRET')
root = sys.argv[1]
mods = sys.argv[2:] or sorted(d for d in os.listdir(root) if os.path.exists(os.path.join(root, d, 'pcode', 'pcode.txt')))
total = 0
for m in mods:
    entries, ins, noret = set(), {}, set()
    for line in open(os.path.join(root, m, 'funcs.tsv')):
        p = line.split('\t')
        try: entries.add(int(p[0], 16))
        except ValueError: continue
        # CRT functions that have a RET in their body but never return
        nm = p[1].lower() if len(p) > 1 else ''
        if any(k in nm for k in ('throw', 'exit', 'abort', 'noreturn', 'gsfailure', 'terminate',
                                 'fastfail', 'watson', 'raise_securityfailure', 'longjmp', 'unexpected')):
            noret.add(int(p[0], 16))
    order = []
    returns, cur = set(), None   # functions with a RET in their exported body
    for line in open(os.path.join(root, m, 'pcode', 'pcode.txt')):
        if line.startswith('F '):
            cur = int(line.split(' ', 2)[1], 16)
        if line.startswith('I ') and cur is not None and line.split(' ', 3)[3:4] and line.split(' ', 3)[3].startswith('RET'):
            returns.add(cur)
        if line.startswith('I '):
            p = line.split(' ', 3)
            a, ln = int(p[1], 16), int(p[2])
            txt = p[3].strip() if len(p) > 3 else ''
            ins[a] = (ln, txt)
            order.append(a)
    bad = []
    for a in order:
        ln, txt = ins[a]
        op = txt.split(' ')[0]
        if op in TERM or op.startswith('RET'): continue
        if op == 'CALL':
            # a call to a no-return function legitimately has nothing after it; a direct call to a
            # function that has a RET must continue (client 0x25b0e9de CALL 0x2598bed0)
            t = txt.split(' ')[1] if len(txt.split(' ')) > 1 else ''
            if not t.startswith('0x'): continue
            if (int(t, 16) not in returns or int(t, 16) in noret) and not CALLS: continue
        n = a + ln
        if n in ins or n in entries: continue
        bad.append((a, n, txt))
    total += len(bad)
    if bad:
        print('== %s: %d' % (m, len(bad)))
        for a, n, txt in bad[:15]:
            print('  %08x %-40s -> %08x' % (a, txt[:40], n))
print('total', total)
