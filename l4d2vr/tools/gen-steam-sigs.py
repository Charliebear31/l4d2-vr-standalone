# Generates host/steam_sigs.h: vtable layout of every Steam interface version L4D2 asks for,
# as a 32-bit MSVC program sees it. For each virtual method, in vtable order:
#   argument bytes the method pops (thiscall: `this` in ECX, the rest on the stack, callee pops;
#   a class returned by value adds a hidden return pointer as the first stack argument)
#   return kind: R_EAX (int/bool/pointer/enum), R_U64 (EDX:EAX), R_F32/R_F64 (x87 ST0),
#   R_SRET (CSteamID/CGameID... by value: written through the hidden pointer, EAX = it), R_VOID
# MSVC puts overloaded virtuals together at the first one's place, in reverse declaration order.
# Headers: Goldberg emulator fork (gbe_fork, sdk/steam), which keeps every interface version.
# usage: python -I gen-steam-sigs.py <gbe sdk/steam folder> <out .h>
import os, re, sys

sdk, out = sys.argv[1], sys.argv[2]
# version string -> header (versioned file when the current header has moved on)
IFACES = [
    ('SteamClient020', 'isteamclient020.h'), ('SteamUser021', 'isteamuser021.h'),
    ('SteamFriends017', 'isteamfriends017.h'), ('SteamUtils010', 'isteamutils010.h'),
    ('SteamMatchMaking009', 'isteammatchmaking.h'), ('SteamMatchMakingServers002', 'isteammatchmaking.h'),
    ('STEAMUSERSTATS_INTERFACE_VERSION012', 'isteamuserstats012.h'),
    ('STEAMAPPS_INTERFACE_VERSION008', 'isteamapps008.h'),
    ('SteamNetworking006', 'isteamnetworking.h'),
    ('STEAMREMOTESTORAGE_INTERFACE_VERSION016', 'isteamremotestorage.h'),
    ('STEAMSCREENSHOTS_INTERFACE_VERSION003', 'isteamscreenshots.h'),
    ('STEAMHTTP_INTERFACE_VERSION003', 'isteamhttp.h'),
    ('SteamController008', 'isteamcontroller.h'), ('SteamInput006', 'isteaminput006.h'),
    ('STEAMUGC_INTERFACE_VERSION016', 'isteamugc016.h'),
    ('STEAMAPPLIST_INTERFACE_VERSION001', 'isteamapplist.h'),
    ('STEAMMUSIC_INTERFACE_VERSION001', 'isteammusic.h'),
    ('STEAMMUSICREMOTE_INTERFACE_VERSION001', 'isteammusicremote.h'),
    ('STEAMHTMLSURFACE_INTERFACE_VERSION_005', 'isteamhtmlsurface.h'),
    ('STEAMINVENTORY_INTERFACE_V003', 'isteaminventory.h'),
    ('STEAMVIDEO_INTERFACE_V007', 'isteamvideo.h'),
    ('STEAMPARENTALSETTINGS_INTERFACE_VERSION001', 'isteamparentalsettings.h'),
    ('SteamMatchGameSearch001', 'isteamgamesearch001.h'),
    ('STEAMTIMELINE_INTERFACE_V001', 'isteamtimeline001.h'),
    ('SteamGameServer014', 'isteamgameserver014.h'),
    ('SteamGameServerStats001', 'isteamgameserverstats.h'),
    ('SteamGameCoordinator001', 'isteamgamecoordinator.h'),
    ('SteamGameStats001', 'isteamgamestats.h'),
]
CLASS_HINT = {'SteamMatchMakingServers002': 'ISteamMatchmakingServers', 'SteamMatchMaking009': 'ISteamMatchmaking'}

SIZE8 = {'uint64', 'int64', 'uint64_t', 'int64_t', 'double', 'CSteamID', 'CGameID', 'SteamAPICall_t',
         'PublishedFileId_t', 'UGCHandle_t', 'UGCQueryHandle_t', 'UGCUpdateHandle_t', 'SteamLeaderboard_t',
         'SteamLeaderboardEntries_t', 'UGCFileWriteStreamHandle_t', 'PartyBeaconID_t', 'SteamItemInstanceID_t',
         'SteamInventoryUpdateHandle_t', 'HTTPCookieContainerHandle_t', 'ControllerHandle_t',
         'ControllerActionSetHandle_t', 'ControllerDigitalActionHandle_t', 'ControllerAnalogActionHandle_t',
         'InputHandle_t', 'InputActionSetHandle_t', 'InputDigitalActionHandle_t', 'InputAnalogActionHandle_t',
         'SteamInventoryResult_t_64', 'uint64_steamid', 'uint64_gameid', 'GID_t', 'JobID_t', 'TxnID_t',
         'ManifestId_t', 'SiteId_t', 'TimelineEventHandle_t', 'RTime64'}
SRET = {'CSteamID': 8, 'CGameID': 8, 'InputAnalogActionData_t': 12, 'InputDigitalActionData_t': 2,
        'InputMotionData_t': 40, 'ControllerAnalogActionData_t': 12, 'ControllerDigitalActionData_t': 2,
        'ControllerMotionData_t': 40, 'SteamIPAddress_t': 20, 'FriendGameInfo_t': 24}
BYVAL = {'SteamIPAddress_t': 20, 'MatchMakingKeyValuePair_t': 512, 'servernetadr_t': 8}
FLOAT = {'float'}

def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', t)

def find_class(text, ver):
    hint = CLASS_HINT.get(ver)
    for m in re.finditer(r'\bclass\s+(ISteam\w+)\s*(?::[^{]*)?\{', text):
        name = m.group(1)
        if hint and name != hint: continue
        depth, i = 1, m.end()
        while depth and i < len(text):
            if text[i] == '{': depth += 1
            elif text[i] == '}': depth -= 1
            i += 1
        body = text[m.end():i - 1]
        if 'virtual' in body: return name, body
    raise SystemExit('no class for %s' % ver)

def clean(stmt):
    stmt = re.sub(r'STEAM_PRIVATE_API\s*\(', '', stmt)
    # annotations: STEAM_X( ... ) with nested parens, and bare STEAM_X words
    while True:
        m = re.search(r'\bSTEAM_\w+\s*\(', stmt)
        if not m: break
        depth, i = 1, m.end()
        while depth and i < len(stmt):
            depth += {'(': 1, ')': -1}.get(stmt[i], 0); i += 1
        stmt = stmt[:m.start()] + ' ' + stmt[i:]
    stmt = re.sub(r'\bSTEAM_\w+\b', ' ', stmt)
    return re.sub(r'\s+', ' ', stmt).strip()

def split_params(p):
    out, depth, cur = [], 0, ''
    for ch in p:
        if ch in '(<': depth += 1
        elif ch in ')>': depth -= 1
        if ch == ',' and depth == 0: out.append(cur); cur = ''
        else: cur += ch
    if cur.strip(): out.append(cur)
    return [x.strip() for x in out if x.strip() and x.strip() != 'void']

def base_type(t):
    t = re.sub(r'\b(const|volatile|struct|class|enum|unsigned)\b', ' ', t)
    return t.split()[-1] if t.split() else ''

def param_size(p):
    p = p.split('=')[0].strip()
    if '*' in p or '&' in p or '[' in p: return 4
    toks = p.split()
    ty = ' '.join(toks[:-1]) if len(toks) > 1 else p
    b = base_type(ty)
    if b in SIZE8: return 8
    if b in BYVAL: return BYVAL[b]
    return 4

def methods(body):
    stmts = [s for s in clean(strip_comments(body)).split(';')]
    res = []
    for s in stmts:
        s = s.strip()
        if 'virtual' not in s: continue
        s = s[s.index('virtual') + 7:].strip()
        m = re.match(r'(.*?)\b(\w+)\s*\((.*)\)\s*(const)?\s*(=\s*0)?\s*$', s, re.S)
        if not m: raise SystemExit('cannot parse: ' + s)
        ret, name, params = m.group(1).strip(), m.group(2), m.group(3)
        if name.startswith('~'): continue
        argb = sum(param_size(x) for x in split_params(params))
        rb = base_type(ret) if '*' not in ret and '&' not in ret else '*'
        if rb == 'void' and '*' not in ret: kind = 'R_VOID'
        elif rb in SRET: kind = 'R_SRET'; argb += 4
        elif rb in FLOAT: kind = 'R_F32'
        elif rb == 'double': kind = 'R_F64'
        elif rb in SIZE8: kind = 'R_U64'
        else: kind = 'R_EAX'
        res.append((name, argb, kind, SRET.get(rb, 0)))
    # MSVC: overloads grouped at the first one's slot, reverse declaration order
    order, groups = [], {}
    for mth in res:
        if mth[0] not in groups: groups[mth[0]] = []; order.append(mth[0])
        groups[mth[0]].append(mth)
    flat = []
    for n in order: flat.extend(reversed(groups[n]))
    return flat

o = ['/* generated by tools/gen-steam-sigs.py from Steamworks headers (gbe_fork sdk/steam); do not edit */',
     'enum { R_EAX, R_U64, R_F32, R_F64, R_SRET, R_VOID };',
     'typedef struct { const char *name; unsigned short argb; unsigned char ret, sret_size; } SteamSlot;',
     'typedef struct { const char *ver, *cls; const SteamSlot *slots; unsigned n; } SteamIfaceSig;']
tab = []
for ver, hdr in IFACES:
    text = strip_comments(open(os.path.join(sdk, hdr), encoding='latin-1').read())
    cls, body = find_class(text, ver)
    ms = methods(body)
    ident = re.sub(r'\W', '_', ver)
    o.append('static const SteamSlot ss_%s[] = {' % ident)
    for name, argb, kind, ss in ms:
        o.append('    { "%s", %d, %s, %d },' % (name, argb, kind, ss))
    o.append('};')
    tab.append('    { "%s", "%s", ss_%s, %d },' % (ver, cls, ident, len(ms)))
    print('%-45s %-28s %3d methods' % (ver, cls, len(ms)))
o.append('static const SteamIfaceSig steam_ifaces[] = {')
o.extend(tab)
o.append('};')
open(out, 'w', newline='\n').write('\n'.join(o) + '\n')
