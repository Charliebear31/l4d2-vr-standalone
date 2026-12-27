"""vk.xml + DXVK's function list -> host/vkthunk_gen.c

The translated DXVK (inside the mod's 32-bit d3d9.dll) calls Vulkan with 32-bit structures:
pointers, size_t and dispatchable handles are 4 bytes, uint64 is 8-aligned (MSVC x86). The host
Vulkan is 64-bit. For every command DXVK loads this writes a stdcall thunk that
  - reads the arguments off the guest stack (uint64 values take two slots),
  - converts input structures (and their pNext chains) to host layout with table-driven
    converters (vkthunk.c: vkt_in / vkt_out), passing plain data (identical layout) straight
    through as guest-memory pointers,
  - maps dispatchable handles (guest wrapper <-> host pointer + dispatch table),
  - calls the host function and converts outputs back.
Commands listed in SPECIAL are written by hand in vkthunk.c (instance/device creation, memory
mapping into the guest window, the window-system stand-in, proc-addr lookups).

usage: python gen-vkthunk.py <vk.xml> <dxvk vulkan_loader.h> <out.c>
"""
import re, sys
import xml.etree.ElementTree as ET

xml_path, loader_h, out_path = sys.argv[1:4]
root = ET.parse(xml_path).getroot()

def text_of(e):
    s = e.text or ''
    for ch in e:
        if ch.tag != 'comment': s += ''.join(ch.itertext())
        s += ch.tail or ''
    return s

def api_ok(e):
    a = e.get('api')
    return a is None or 'vulkan' in a.split(',')

# ------------------------------------------------------------------ extensions to leave out
bad_types, bad_cmds, bad_exts = set(), set(), []
ext_of_cmd = {}
for ext in root.find('extensions'):
    sup = ext.get('supported', '')
    bad = ('vulkan' not in sup.split(',')) or ext.get('platform') or ext.get('provisional') == 'true'
    if bad: bad_exts.append(ext.get('name'))
    for req in ext.findall('require'):
        if not api_ok(req): continue
        for t in req.findall('type'):
            if bad: bad_types.add(t.get('name'))
        for c in req.findall('command'):
            ext_of_cmd.setdefault(c.get('name'), ext.get('name'))
            if bad: bad_cmds.add(c.get('name'))

good_types = set()
for feat in root.findall('feature'):
    if 'vulkan' not in (feat.get('api') or '').split(','): continue
    for req in feat.findall('require'):
        if api_ok(req): good_types.update(t.get('name') for t in req.findall('type'))
for ext in root.find('extensions'):
    sup = ext.get('supported', '')
    if ('vulkan' not in sup.split(',')) or ext.get('platform') or ext.get('provisional') == 'true': continue
    for req in ext.findall('require'):
        if api_ok(req): good_types.update(t.get('name') for t in req.findall('type'))

# ------------------------------------------------------------------ constants
consts = {}
for en in root.findall('enums'):
    if en.get('name') == 'API Constants':
        for e in en.findall('enum'):
            v = e.get('value')
            if v and re.fullmatch(r'\d+U?', v): consts[e.get('name')] = int(v.rstrip('U'))
        for e in en.findall('enum'):
            if e.get('alias') and e.get('alias') in consts: consts[e.get('name')] = consts[e.get('alias')]

# ------------------------------------------------------------------ types
SCALAR = {   # name -> (guest size, guest align)
    'uint8_t': (1, 1), 'int8_t': (1, 1), 'char': (1, 1), 'uint16_t': (2, 2), 'int16_t': (2, 2),
    'uint32_t': (4, 4), 'int32_t': (4, 4), 'float': (4, 4), 'uint64_t': (8, 8), 'int64_t': (8, 8),
    'double': (8, 8), 'size_t': (4, 4),
}
types = {}          # name -> dict(category, ...)
aliases = {}
for t in root.find('types'):
    if t.tag != 'type' or not api_ok(t): continue
    cat = t.get('category')
    name = t.get('name') or (t.find('name').text if t.find('name') is not None else None)
    if not name: continue
    if t.get('alias'): aliases[name] = t.get('alias'); continue
    if cat == 'handle':
        disp = 'VK_DEFINE_HANDLE' in ''.join(t.itertext()) and 'NON_DISPATCHABLE' not in ''.join(t.itertext())
        types[name] = {'cat': 'dhandle' if disp else 'ndhandle'}
    elif cat == 'basetype':
        inner = t.find('type')
        txt = ''.join(t.itertext())
        if inner is not None and '*' not in txt: types[name] = {'cat': 'base', 'of': inner.text}
        else: types[name] = {'cat': 'opaque'}
    elif cat == 'bitmask':
        inner = t.find('type').text if t.find('type') is not None else 'VkFlags'
        types[name] = {'cat': 'base', 'of': 'uint64_t' if inner == 'VkFlags64' else 'uint32_t'}
    elif cat == 'enum':
        types[name] = {'cat': 'enum'}
    elif cat == 'funcpointer':
        types[name] = {'cat': 'pfn'}
    elif cat in ('struct', 'union'):
        mems = []
        for m in t.findall('member'):
            if not api_ok(m): continue
            mt = m.find('type').text
            mn = m.find('name').text
            full = text_of(m)
            tail = (m.find('name').tail or '')
            arr = None
            am = re.search(r'\[(\w+)\]', full[full.index(mn):])
            if am:
                a = am.group(1)
                arr = int(a) if a.isdigit() else consts.get(a)
                if arr is None: arr = -1
            enum_el = m.find('enum')
            if enum_el is not None: arr = consts.get(enum_el.text, -1)
            mems.append({'type': mt, 'name': mn, 'ptr': full.count('*'), 'const': full.strip().startswith('const'),
                         'arr': arr, 'len': m.get('len'), 'bits': ':' in tail, 'values': m.get('values'),
                         'optional': m.get('optional')})
        types[name] = {'cat': cat, 'mems': mems, 'extends': (t.get('structextends') or '').split(',') if t.get('structextends') else [],
                       'returnedonly': t.get('returnedonly') == 'true'}
    elif cat in ('define', 'include', None):
        if cat is None and name not in SCALAR: types[name] = {'cat': 'platform'}
for a, b in aliases.items():
    while b in aliases: b = aliases[b]
    if b in types and a not in types: types[a] = dict(types[b], alias_of=b)

def real(n):
    while n in aliases: n = aliases[n]
    return n

def scalar_of(n):
    n = real(n)
    if n in SCALAR: return n
    t = types.get(n)
    if not t: return None
    if t['cat'] == 'enum': return 'uint32_t'
    if t['cat'] == 'base': return scalar_of(t['of'])
    if t['cat'] == 'ndhandle': return 'uint64_t'
    return None

# ------------------------------------------------------------------ guest layout
layout = {}     # struct -> (size, align, plain, ok, members[(m, kind, gofs, size, sub)])
def struct_layout(n, stack=()):
    n = real(n)
    if n in layout: return layout[n]
    t = types.get(n)
    if not t or t['cat'] not in ('struct', 'union') or n in bad_types or n in stack:
        layout[n] = (0, 1, False, False, []); return layout[n]
    ofs = size = 0; align = 1; plain = True; ok = True; out = []
    for m in t['mems']:
        mt = real(m['type'])
        cnt = m['arr'] if m['arr'] else 1
        if cnt == -1 or m['bits']: ok = False; break
        if m['ptr']:
            msz = mal = 4; plain = False
            if m['name'] == 'pNext': kind = 'pnext'
            else: kind = 'ptr'
        elif scalar_of(mt):
            sc = scalar_of(mt)
            msz, mal = SCALAR[sc]
            if sc == 'size_t': kind = 'sizet'; plain = False
            elif m['name'] == 'sType': kind = 'stype'
            else: kind = 'copy'
            msz *= cnt
        elif types.get(mt, {}).get('cat') == 'dhandle':
            msz = mal = 4; plain = False; kind = 'dhandle'; msz *= cnt
        elif types.get(mt, {}).get('cat') in ('struct', 'union'):
            s2 = struct_layout(mt, stack + (n,))
            if not s2[3]: ok = False; break
            msz, mal = s2[0] * cnt, s2[1]
            if not s2[2]: plain = False
            kind = 'struct'
        elif types.get(mt, {}).get('cat') == 'pfn':
            msz = mal = 4; plain = False; kind = 'pfn'
        else:
            ok = False; break
        if t['cat'] == 'union':
            out.append((m, kind, 0, msz)); size = max(size, msz); align = max(align, mal)
            if kind != 'copy' and kind != 'struct': ok = False
        else:
            ofs = (ofs + mal - 1) // mal * mal
            out.append((m, kind, ofs, msz)); ofs += msz; align = max(align, mal)
    if t['cat'] == 'struct': size = ofs
    size = (size + align - 1) // align * align
    if t['cat'] == 'union' and not plain: ok = False
    layout[n] = (size, align, plain and ok, ok, out)
    return layout[n]

# ------------------------------------------------------------------ commands
cmds = {}
cmd_alias = {}
for c in root.find('commands'):
    if not api_ok(c): continue
    if c.get('alias'): cmd_alias[c.get('name')] = c.get('alias'); continue
    proto = c.find('proto')
    name = proto.find('name').text
    ret = proto.find('type').text
    params = []
    for p in c.findall('param'):
        if not api_ok(p): continue
        full = text_of(p)
        params.append({'type': p.find('type').text, 'name': p.find('name').text, 'ptr': full.count('*'),
                       'const': full.strip().startswith('const'), 'len': p.get('len'), 'optional': p.get('optional'),
                       'arr': re.search(r'\[(\d+)\]', full)})
    cmds[name] = {'ret': ret, 'params': params}
def cmd_real(n):
    while n in cmd_alias: n = cmd_alias[n]
    return n

want = re.findall(r'VULKAN_FN\((\w+)\)', open(loader_h, encoding='utf-8').read())
want = list(dict.fromkeys(['vkGetInstanceProcAddr', 'vkGetDeviceProcAddr', 'vkCreateInstance',
                           'vkEnumerateInstanceExtensionProperties', 'vkEnumerateInstanceLayerProperties',
                           'vkEnumerateInstanceVersion'] + want))

SPECIAL = {
    'vkGetInstanceProcAddr', 'vkGetDeviceProcAddr', 'vkCreateInstance', 'vkDestroyInstance',
    'vkCreateDevice', 'vkDestroyDevice', 'vkEnumerateInstanceExtensionProperties',
    'vkEnumerateDeviceExtensionProperties', 'vkEnumerateInstanceLayerProperties',
    'vkEnumerateDeviceLayerProperties', 'vkEnumerateInstanceVersion',
    'vkAllocateMemory', 'vkFreeMemory', 'vkMapMemory', 'vkUnmapMemory', 'vkMapMemory2KHR', 'vkUnmapMemory2KHR',
    'vkMapMemory2', 'vkUnmapMemory2',
    'vkCreateWin32SurfaceKHR', 'vkDestroySurfaceKHR', 'vkGetPhysicalDeviceWin32PresentationSupportKHR',
    'vkGetPhysicalDeviceSurfaceSupportKHR', 'vkGetPhysicalDeviceSurfaceCapabilitiesKHR',
    'vkGetPhysicalDeviceSurfaceFormatsKHR', 'vkGetPhysicalDeviceSurfacePresentModesKHR',
    'vkGetPhysicalDeviceSurfaceCapabilities2KHR', 'vkGetPhysicalDeviceSurfaceFormats2KHR',
    'vkCreateSwapchainKHR', 'vkDestroySwapchainKHR', 'vkGetSwapchainImagesKHR', 'vkAcquireNextImageKHR',
    'vkQueuePresentKHR', 'vkGetPhysicalDeviceSurfacePresentModes2EXT', 'vkAcquireFullScreenExclusiveModeEXT',
    'vkReleaseFullScreenExclusiveModeEXT', 'vkGetDeviceGroupSurfacePresentModes2EXT',
    'vkReleaseSwapchainImagesEXT', 'vkReleaseSwapchainImagesKHR', 'vkSetHdrMetadataEXT',
    'vkCreateDebugUtilsMessengerEXT', 'vkDestroyDebugUtilsMessengerEXT', 'vkSubmitDebugUtilsMessageEXT',
    'vkWaitForPresentKHR', 'vkSetLatencySleepModeNV', 'vkLatencySleepNV', 'vkSetLatencyMarkerNV',
    'vkGetLatencyTimingsNV', 'vkQueueNotifyOutOfBandNV',
    'vkGetMemoryHostPointerPropertiesEXT', 'vkGetMemoryWin32HandleKHR', 'vkGetSemaphoreWin32HandleKHR',
    'vkImportSemaphoreWin32HandleKHR', 'vkQueueSubmit', 'vkQueueSubmit2', 'vkQueueSubmit2KHR',
}

# ------------------------------------------------------------------ which structs
def is_plain(n): return struct_layout(n)[2]
needed = []
seen = set()
def need(n):
    n = real(n)
    if n in seen: return
    t = types.get(n)
    if not t or t['cat'] not in ('struct', 'union'): return
    lay = struct_layout(n)
    if not lay[3]: return
    seen.add(n); needed.append(n)
    for m, kind, _, _ in lay[4]:
        if types.get(real(m['type']), {}).get('cat') in ('struct', 'union'): need(m['type'])

gen_cmds = []
skipped = []
for w in want:
    r = cmd_real(w)
    if r not in cmds: skipped.append(w + ' (unknown)'); continue
    if w in bad_cmds or r in bad_cmds:
        if w not in SPECIAL: skipped.append(w + ' (platform/disabled extension)'); continue
    gen_cmds.append((w, r))
    for p in cmds[r]['params']:
        if types.get(real(p['type']), {}).get('cat') in ('struct', 'union'): need(p['type'])
# structures that extend needed ones (pNext)
changed = True
while changed:
    changed = False
    for n, t in list(types.items()):
        if t.get('alias_of') or t['cat'] != 'struct' or n in seen or n in bad_types or n not in good_types: continue
        if any(real(e) in seen for e in t.get('extends', [])):
            if struct_layout(n)[3] and n not in ('VkDebugUtilsMessengerCreateInfoEXT', 'VkDebugReportCallbackCreateInfoEXT'):
                before = len(needed); need(n)
                if len(needed) != before: changed = True

# ------------------------------------------------------------------ output
o = []
w = o.append
w('/* generated by tools/gen-vkthunk.py from vk.xml -- do not edit */')
w('#include "vkthunk.h"')
w('')
index = {n: i for i, n in enumerate(needed)}

def len_member(t, m):
    l = m['len']
    if not l: return -1
    first = l.split(',')[0]
    for i, mm in enumerate(t['mems']):
        if mm['name'] == first: return i
    return -2   # an expression

# member tables
for n in needed:
    t = types[real(n)]
    size, align, plain, ok, mems = struct_layout(n)
    rows = []
    for i, (m, kind, gofs, msz) in enumerate(mems):
        hof = 'offsetof(%s, %s)' % (n, m['name'])
        mt = real(m['type'])
        cnt = m['arr'] or 1
        if kind == 'copy': rows.append('{ MK_COPY, %d, %s, %d, -1, -1, %d }' % (gofs, hof, msz, cnt))
        elif kind == 'stype': rows.append('{ MK_STYPE, %d, %s, 4, -1, -1, 1 }' % (gofs, hof))
        elif kind == 'pnext': rows.append('{ MK_PNEXT, %d, %s, 4, -1, -1, 1 }' % (gofs, hof))
        elif kind == 'sizet': rows.append('{ MK_SIZET, %d, %s, 4, -1, -1, %d }' % (gofs, hof, cnt))
        elif kind == 'dhandle': rows.append('{ MK_DHANDLE, %d, %s, 4, -1, -1, %d }' % (gofs, hof, cnt))
        elif kind == 'pfn': rows.append('{ MK_PFN, %d, %s, 4, -1, -1, 1 }' % (gofs, hof))
        elif kind == 'struct':
            sub = index.get(real(m['type']), -1)
            if sub < 0 or is_plain(m['type']): rows.append('{ MK_COPY, %d, %s, %d, -1, -1, %d }' % (gofs, hof, msz, cnt))
            else: rows.append('{ MK_STRUCT, %d, %s, %d, %d, -1, %d }' % (gofs, hof, msz, sub, cnt))
        elif kind == 'ptr':
            li = len_member(t, m)
            pt = types.get(mt, {}).get('cat')
            if m['ptr'] == 2 and mt == 'char':
                rows.append('{ MK_PTR_STRARR, %d, %s, 4, -1, %d, 1 }' % (gofs, hof, li))
            elif m['ptr'] == 2 and pt in ('struct', 'union') and not is_plain(mt):
                rows.append('{ MK_PTR_STRUCTPTRS, %d, %s, 4, %d, %d, 1 }' % (gofs, hof, index.get(mt, -1), li))
            elif m['ptr'] == 1 and pt in ('struct', 'union') and not is_plain(mt) and mt in index:
                rows.append('{ MK_PTR_STRUCT, %d, %s, 4, %d, %d, 1 }' % (gofs, hof, index[mt], li))
            elif m['ptr'] == 1 and pt == 'dhandle':
                rows.append('{ MK_PTR_DHANDLE, %d, %s, 4, -1, %d, 1 }' % (gofs, hof, li))
            elif m['ptr'] == 1 and scalar_of(mt) == 'size_t':
                rows.append('{ MK_PTR_SIZET, %d, %s, 4, -1, %d, 1 }' % (gofs, hof, li))
            else:
                rows.append('{ MK_PTR_DIRECT, %d, %s, 4, -1, -1, 1 }' % (gofs, hof))
    w('static const VktMem vm_%s[] = {' % n)
    for r in rows: w('    %s,' % r)
    if not rows: w('    { 0 }')
    w('};')
w('const VktStruct vkt_structs[] = {')
for n in needed:
    t = types[real(n)]
    size, align, plain, ok, mems = struct_layout(n)
    st = '0'
    for m, kind, _, _ in mems:
        if kind == 'stype' and m['values']: st = m['values'].split(',')[0]
    w('    { "%s", %d, sizeof(%s), %s, %d, vm_%s, %d },' % (n, size, n, st, 1 if plain else 0, n, len(mems)))
w('};')
w('const unsigned vkt_nstructs = %d;' % len(needed))
w('')

# dispatch table
dh = ['/* generated by tools/gen-vkthunk.py -- do not edit */', '#pragma once', 'struct VktDisp {']
for name, r in gen_cmds: dh.append('    %s %s;' % ('PFN_vkVoidFunction' if (name in bad_cmds or r in bad_cmds) else 'PFN_' + name, name))
dh.append('};')
open(out_path.replace('_gen.c', '_disp.h'), 'w', newline='\n').write('\n'.join(dh) + '\n')
w('#include "vkthunk_disp.h"')
w('const char *const vkt_disp_names[] = {')
for name, r in gen_cmds: w('    "%s",' % name)
w('    0 };')
w('const unsigned vkt_ndisp = %d;' % len(gen_cmds))
w('')

def slots_of(p):
    if p['ptr'] or p['arr']: return 1
    sc = scalar_of(p['type'])
    return 2 if sc and SCALAR[sc][0] == 8 else 1

thunks = []
for name, r in gen_cmds:
    cmd = cmds[r]
    if name in SPECIAL:
        thunks.append((name, 'vks_' + name)); w('void vks_%s(Cpu *c);' % name); continue
    ps = cmd['params']
    body = []; args = []; post = []; slot = 0; nslots = sum(slots_of(p) for p in ps)
    disp_from = None
    bad = None
    for i, p in enumerate(ps):
        pt = real(p['type']); cat = types.get(pt, {}).get('cat'); v = 'p%d' % i
        sc = scalar_of(pt)
        if p['name'] == 'pAllocator':
            args.append('NULL'); slot += 1; continue
        if not p['ptr'] and not p['arr']:
            if cat == 'dhandle':
                body.append('%s %s = (%s)vkt_host(ARG(%d));' % (pt, v, pt, slot))
                if disp_from is None: disp_from = 'vkt_disp(ARG(%d))' % slot
            elif sc and SCALAR[sc][0] == 8:
                body.append('%s %s = (%s)((uint64_t)ARG(%d) | (uint64_t)ARG(%d) << 32);' % (p['type'], v, p['type'], slot, slot + 1))
            elif sc == 'float':
                body.append('float %s; { uint32_t u_ = ARG(%d); memcpy(&%s, &u_, 4); }' % (v, slot, v))
            elif sc == 'size_t':
                body.append('size_t %s = (size_t)ARG(%d);' % (v, slot))
            elif sc:
                body.append('%s %s = (%s)ARG(%d);' % (p['type'], v, p['type'], slot))
            else: bad = 'by-value ' + pt
            args.append(v); slot += slots_of(p); continue
        # pointers (and fixed arrays like float blendConstants[4])
        g = 'ARG(%d)' % slot
        lenp = None
        if p['len']:
            first = p['len'].split(',')[0]
            for j, q in enumerate(ps):
                if q['name'] == first: lenp = j
            if lenp is None and '->' in first:   # pAllocateInfo->commandBufferCount
                s_, f_ = first.split('->')
                for j, q in enumerate(ps):
                    if q['name'] == s_: lenp = ('member', j, f_)
        def count_expr():
            if lenp is None: return '1'
            if isinstance(lenp, tuple): return '(p%d ? p%d->%s : 0)' % (lenp[1], lenp[1], lenp[2])
            q = ps[lenp]
            return '(ARG_PTR_OK(%s) ? M4(%s) : 0)' % ('p%draw' % lenp, 'p%draw' % lenp) if q['ptr'] else 'p%d' % lenp
        body.append('uint32_t %sraw = %s;' % (v, g))
        if cat in ('struct', 'union') and p['ptr'] == 1:
            if is_plain(pt) or pt not in index:
                if not is_plain(pt) and pt not in index: bad = 'struct ' + pt
                body.append('%s%s *%s = %sraw ? (%s%s *)GP(%sraw) : NULL;' % ('const ' if p['const'] else '', pt, v, v, 'const ' if p['const'] else '', pt, v))
            else:
                si = index[pt]
                body.append('uint32_t %sn = %sraw ? %s : 0;' % (v, v, count_expr()))
                body.append('%s *%s = %sraw ? (%s *)vkt_in_array(%d, %sraw, %sn) : NULL;' % (pt, v, v, pt, si, v, v))
                if not p['const']:
                    # output: count may change (two-call idiom): re-read after the call
                    if lenp is not None and not isinstance(lenp, tuple) and ps[lenp]['ptr']:
                        post.append('if (%s) vkt_out_array(%d, %s, %sraw, ARG_PTR_OK(p%draw) ? M4(p%draw) : 0);' % (v, si, v, v, lenp, lenp))
                    else:
                        post.append('if (%s) vkt_out_array(%d, %s, %sraw, %sn);' % (v, si, v, v, v))
        elif cat == 'dhandle':
            if p['const']:
                body.append('uint32_t %sn = %sraw ? %s : 0;' % (v, v, count_expr()))
                body.append('%s *%s = %sraw ? (%s *)vkt_dh_array_in(%sraw, %sn) : NULL;' % (pt, v, v, pt, v, v))
            else:
                body.append('uint32_t %sn = %sraw ? %s : 0;' % (v, v, count_expr()))
                body.append('%s *%s = %sraw ? (%s *)vkt_alloc(8 * (%sn ? %sn : 1)) : NULL;' % (pt, v, v, pt, v, v))
                post.append('if (%s && r_ >= 0) vkt_dh_array_out((void **)%s, %sraw, %sn, %s);' % (v, v, v, v, disp_from or 'NULL'))
        elif sc == 'size_t':
            body.append('size_t %sv = %sraw ? M4(%sraw) : 0; size_t *%s = %sraw ? &%sv : NULL;' % (v, v, v, v, v, v))
            post.append('if (%sraw) M4(%sraw) = (uint32_t)%sv;' % (v, v, v))
        elif p['ptr'] == 2:
            bad = 'double pointer ' + p['name']
        else:
            ctype = p['type'] if pt != 'void' else 'void'
            body.append('%s%s *%s = %sraw ? (%s%s *)GP(%sraw) : NULL;' % ('const ' if p['const'] else '', ctype, v, v, 'const ' if p['const'] else '', ctype, v))
        args.append(v); slot += 1
    if bad:
        skipped.append('%s (%s)' % (name, bad)); thunks.append((name, None)); continue
    if disp_from is None: bad = 'no dispatchable first parameter'; skipped.append(name + ' (' + bad + ')'); thunks.append((name, None)); continue
    ret = cmd['ret']
    w('static void vkt_%s(Cpu *c) {' % name)
    w('    vkt_arena_reset();')
    for b in body: w('    ' + b)
    w('    VktDisp *d_ = %s;' % disp_from)
    w('    if (!d_ || !d_->%s) { vkt_missing("%s"); RET_STD(%d, 0); }' % (name, name, nslots))
    call = 'd_->%s(%s)' % (name, ', '.join(args))
    if ret == 'void':
        w('    int r_ = 0; %s;' % call)
    elif ret == 'VkResult':
        w('    int r_ = (int)%s;' % call)
    else:
        sc = scalar_of(ret)
        if sc and SCALAR[sc][0] == 8: w('    uint64_t r64_ = (uint64_t)%s; int r_ = 0;' % call)
        else: w('    uint32_t r32_ = (uint32_t)%s; int r_ = 0;' % call)
    for pp in post: w('    ' + pp)
    if ret == 'VkResult': w('    if (r_ < 0) vkt_failed("%s", r_);' % name)
    w('    (void)r_;')
    if ret == 'void': w('    RET_STD(%d, 0);' % nslots)
    elif ret == 'VkResult': w('    RET_STD(%d, (uint32_t)r_);' % nslots)
    elif scalar_of(ret) and SCALAR[scalar_of(ret)][0] == 8: w('    RET_STD64(%d, r64_);' % nslots)
    else: w('    RET_STD(%d, r32_);' % nslots)
    w('}')
    thunks.append((name, 'vkt_' + name))

w('')
w('const ShimEnt shims_vulkan[] = {')
for name, fn in thunks:
    if fn: w('    { "VULKAN-1", "%s", %s },' % (name, fn))
w('    { 0, 0, 0 }')
w('};')
w('const char *const vkt_bad_exts[] = {')
for e in bad_exts: w('    "%s",' % e)
w('    0 };')
w('/* not provided (DXVK checks for NULL): */')
for s in skipped: w('/*   %s */' % s)
open(out_path, 'w', newline='\n').write('\n'.join(o) + '\n')
print('%d commands (%d by hand), %d structures, %d skipped' % (sum(1 for _, f in thunks if f), sum(1 for _, f in thunks if f and f.startswith('vks_')), len(needed), len(skipped)))
for s in skipped: print('  skipped', s)
