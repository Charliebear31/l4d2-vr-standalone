# Writes l4d2vr/dll-bases.txt: one fixed 32-bit guest slot per translated DLL.
# Valve's DLLs all prefer 0x10000000, so each gets its own slot; the loader maps the user's
# file there and applies its relocations, and Ghidra rebases its copy to the same address.
# usage: python -I make-bases.py <game folder> <l4d2vr folder>
import os, struct, sys

game, root = sys.argv[1], sys.argv[2]
DLLS = [
    ('d3d9', 'MOD:d3d9.dll'),  # L4D2VR 1.1.8 (bundled in the APK, never read from the game folder)
    ('tier0', 'bin/tier0.dll'), ('vstdlib', 'bin/vstdlib.dll'), ('launcher', 'bin/launcher.dll'),
    ('engine', 'bin/engine.dll'), ('filesystem_stdio', 'bin/filesystem_stdio.dll'),
    ('inputsystem', 'bin/inputsystem.dll'), ('materialsystem', 'bin/materialsystem.dll'),
    ('shaderapidx9', 'bin/shaderapidx9.dll'), ('stdshader_dx9', 'bin/stdshader_dx9.dll'),
    ('studiorender', 'bin/studiorender.dll'), ('datacache', 'bin/datacache.dll'),
    ('vphysics', 'bin/vphysics.dll'), ('soundemittersystem', 'bin/soundemittersystem.dll'),
    ('scenefilecache', 'bin/scenefilecache.dll'), ('vscript', 'bin/vscript.dll'),
    ('vgui2', 'bin/vgui2.dll'), ('vguimatsurface', 'bin/vguimatsurface.dll'),
    ('gameui', 'bin/gameui.dll'), ('serverbrowser', 'bin/serverbrowser.dll'),
    ('mss32', 'bin/mss32.dll'), ('vaudio_miles', 'bin/vaudio_miles.dll'),
    ('vaudio_speex', 'bin/vaudio_speex.dll'), ('binkw32', 'bin/binkw32.dll'),
    ('valve_avi', 'bin/valve_avi.dll'), ('soundsystem', 'bin/soundsystem.dll'),
    ('unicode', 'bin/unicode.dll'),
    ('client', 'left4dead2/bin/client.dll'), ('server', 'left4dead2/bin/server.dll'),
    ('matchmaking', 'left4dead2/bin/matchmaking.dll'),
    # the mod's C/C++ runtime, 32-bit, from the build PC's SysWOW64 (SYS:), translated like the
    # rest so only KERNEL32-level shims are needed (api-ms-win-crt-* -> ucrtbase)
    ('ucrtbase', 'SYS:ucrtbase.dll'), ('vcruntime140', 'SYS:vcruntime140.dll'),
    ('msvcp140', 'SYS:msvcp140.dll'),
]
MB = 0x100000
out = ['# name  guest-base  file (relative to the game folder; MOD: = bundled L4D2VR file)',
       '# written by tools/make-bases.py. left4dead2.exe keeps its own base. 1 MB slots + 1 MB gap.',
       'left4dead2  00400000  left4dead2.exe']
slot = 0x20000000
for name, rel in DLLS:
    if rel.startswith('MOD:'): path = os.path.join(root, 'modzip', rel[4:])
    elif rel.startswith('SYS:'): path = os.path.join(os.environ['SystemRoot'], 'SysWOW64', rel[4:])
    else: path = os.path.join(game, rel)
    b = open(path, 'rb').read(4096)
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    size = struct.unpack_from('<I', b, pe + 0x50)[0]
    out.append('%-20s %08x  %s' % (name, slot, rel))
    slot += ((size + MB - 1) // MB + 1) * MB
out.append('# end of DLL slots: %08x' % slot)
open(os.path.join(root, 'dll-bases.txt'), 'w', newline='\n').write('\n'.join(out) + '\n')
print('\n'.join(out[-4:]))
