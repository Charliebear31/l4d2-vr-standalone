# Makes a tiny L4D2 addon (VPK v1, files inside the _dir-less single .vpk) to test the mods folder.
import sys, struct, zlib, collections
out, title = sys.argv[1], sys.argv[2]
proof = sys.argv[3] if len(sys.argv) > 3 else 'a'      # cfg/modtest_<proof>.cfg writes cfg/modproof_<proof>.cfg when it runs
files = {
  ('txt', ' ', 'addoninfo'): '"AddonInfo"\n{\n\taddonSteamAppID\t\t550\n\taddontitle\t\t"%s"\n\taddonversion\t\t1.0\n\taddonauthor\t\t"port test"\n\taddonDescription\t\t"mods folder test"\n}\n' % title,
  ('nut', 'scripts/vscripts', 'modtest_' + proof): 'printl("MODTEST script from %s runs");\n' % title,
  ('cfg', 'cfg', 'modtest_' + proof): 'echo MODTEST cfg from %s runs\nhost_writeconfig modproof_%s\n' % (title, proof),
}
data = b''; tree = b''
by = collections.OrderedDict()
for (e, p, n), s in files.items(): by.setdefault(e, collections.OrderedDict()).setdefault(p, []).append((n, s.encode()))
for e, ps in by.items():
    tree += e.encode() + b'\0'
    for p, fs in ps.items():
        tree += p.encode() + b'\0'
        for n, d in fs:
            tree += n.encode() + b'\0' + struct.pack('<IHHIIH', zlib.crc32(d) & 0xffffffff, 0, 0x7fff, len(data), len(d), 0xffff); data += d
        tree += b'\0'
    tree += b'\0'
tree += b'\0'
open(out, 'wb').write(struct.pack('<III', 0x55aa1234, 1, len(tree)) + tree + data)
