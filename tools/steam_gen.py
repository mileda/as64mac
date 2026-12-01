"""Generate build/steam/steam_gen.inc for runtime/steam.cpp from the Steamworks SDK 1.65 headers (STEAMWORKS_SDK, the SDK AS64
is built with). clang supplies the facts:
  - MSVC vtable slot order of every ISteam* interface (x86_64-pc-windows-msvc, -fdump-vtable-layouts): the order the
    game's compiled code calls (MSVC groups overloads and reverses them);
  - record layouts for Windows (pack 8) and macOS arm64 (the SDK's VALVE_CALLBACK_PACK_SMALL, pack 4): the structs that
    differ get a field-by-field conversion.
Accessor macros (STEAM_DEFINE_*_INTERFACE_ACCESSOR) give the version string -> interface class map.
  .venv/bin/python -I tools/steam_gen.py
Outputs build/steam/steam_gen.inc (included by runtime/steam.cpp; read its header for the macros)."""
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDK = os.environ.get('STEAMWORKS_SDK') or sys.exit('tools/steam_gen.py: set STEAMWORKS_SDK to the Steamworks SDK 1.65 '
                                                   "'sdk/public' folder (the one holding steam/)")
OUT = os.path.join(ROOT, 'build/steam')
STUB = os.path.join(ROOT, 'tools/steam_stub')  # string.h/stdio.h stand-ins for the Windows target (no Windows SDK here)

# Calls that change the user's Steam account (stats, achievements, leaderboards, cloud files, workshop items,
# inventory): blocked with AS64MAC_STEAM_WRITE=0 (runtime/steam.cpp; on by default).
WRITES = {
    'ISteamUserStats': 'SetStat UpdateAvgRateStat SetAchievement ClearAchievement StoreStats IndicateAchievementProgress '
                       'ResetAllStats UploadLeaderboardScore AttachLeaderboardUGC',
    'ISteamRemoteStorage': 'FileWrite FileWriteAsync FileForget FileDelete FileShare SetSyncPlatforms FileWriteStreamOpen '
                           'FileWriteStreamWriteChunk FileWriteStreamClose FileWriteStreamCancel PublishWorkshopFile '
                           'CreatePublishedFileUpdateRequest UpdatePublishedFileFile UpdatePublishedFilePreviewFile '
                           'UpdatePublishedFileTitle UpdatePublishedFileDescription UpdatePublishedFileVisibility '
                           'UpdatePublishedFileTags CommitPublishedFileUpdate DeletePublishedFile SubscribePublishedFile '
                           'UnsubscribePublishedFile UpdatePublishedFileSetChangeDescription UpdateUserPublishedItemVote '
                           'SetUserPublishedFileAction PublishVideo',
    'ISteamUGC': 'CreateItem SubmitItemUpdate DeleteItem SubscribeItem UnsubscribeItem SetUserItemVote AddItemToFavorites '
                 'RemoveItemFromFavorites AddDependency RemoveDependency AddAppDependency RemoveAppDependency',
    'ISteamInventory': 'ConsumeItem ExchangeItems TransferItemQuantity GenerateItems GrantPromoItems AddPromoItem '
                       'AddPromoItems TriggerItemDrop StartPurchase SubmitUpdateProperties',
}


def run(args):
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode:
        sys.exit('clang failed:\n' + r.stderr[-3000:])
    return r.stdout


def headers():
    hs = ['steam/steam_api.h', 'steam/steam_gameserver.h']
    hs += sorted('steam/' + f for f in os.listdir(SDK + '/steam')
                 if f.startswith('isteam') and 'ps3' not in f and 'appticket' not in f)
    return ''.join(f'#include "{h}"\n' for h in hs)


def layouts(text):
    recs, cur = {}, None
    for line in text.splitlines():
        if line.startswith('*** Dumping AST Record Layout'):
            cur = None
            continue
        m = re.match(r'\s*(\d+)(:[\d-]+)? \| (\s*)(.*)$', line)
        if m:
            off, bits, ind, rest = int(m.group(1)), m.group(2), len(m.group(3)), m.group(4)
            if cur is None:
                rest = rest.removesuffix(' (empty)')  # clang marks a fieldless record so (SteamServersConnected_t)
                cur = recs.setdefault(rest, {'fields': [], 'size': None})  # 'struct X', 'class Y', 'union Z'
            else:
                cur['fields'].append((off, bits, ind, rest))
            continue
        m = re.search(r'\[sizeof=(\d+)', line)
        if m and cur is not None and cur['size'] is None:
            cur['size'] = int(m.group(1))
    return recs


def main():
    os.makedirs(os.path.join(OUT, 'sdk'), exist_ok=True)
    src = headers()
    allcpp = os.path.join(OUT, 'sdk/all.cpp')
    open(allcpp, 'w').write(src)
    win = ['clang++', '-target', 'x86_64-pc-windows-msvc', '-fms-extensions', '-fms-compatibility', '-I', SDK,
           '-isystem', STUB]
    mac = ['clang++', '-target', 'arm64-apple-macos13', '-I', SDK]
    W = layouts(run(win + ['-fsyntax-only', '-Xclang', '-fdump-record-layouts-complete', allcpp]))
    M = layouts(run(mac + ['-fsyntax-only', '-Xclang', '-fdump-record-layouts-complete', allcpp]))

    # interfaces: classes named ISteam* with a vftable pointer in the Windows layout
    ifaces = sorted(n.split()[-1] for n, r in W.items()
                    if n.split()[-1].startswith('ISteam') and any('vftable' in f[3] for f in r['fields']))
    # a member pointer to one (non-overloaded) method of each class forces its vftable layout (protected ones too)
    nested = {}
    ast, dec, k, names = run(win + ['-fsyntax-only', '-Xclang', '-ast-dump=json', '-Xclang', '-ast-dump-filter=ISteam', allcpp]), json.JSONDecoder(), 0, {}
    while True:
        while k < len(ast) and ast[k].isspace():
            k += 1
        if k >= len(ast):
            break
        o, k = dec.raw_decode(ast, k)
        if o.get('kind') == 'CXXRecordDecl' and o.get('completeDefinition') and o.get('name') in ifaces:
            ms = [m['name'] for m in o.get('inner', []) if m.get('kind') == 'CXXMethodDecl' and m.get('virtual')]
            names[o['name']] = next(n for n in ms if ms.count(n) == 1)
            nested[o['name']] = [m['name'] for m in o.get('inner', [])
                                 if m.get('kind') in ('EnumDecl', 'CXXRecordDecl', 'TypedefDecl') and m.get('name')]
    vtcpp = os.path.join(OUT, 'sdk/vt.cpp')
    vt = '#define protected public\n' + src + ''.join(f'auto vt_{i} = &{i}::{names[i]};\n' for i in ifaces)
    open(vtcpp, 'w').write(vt + 'auto vt_CCallbackBase = &CCallbackBase::GetCallbackSizeBytes;\n')
    dump = run(win + ['-S', '-emit-llvm', '-o', '/dev/null', '-Xclang', '-fdump-vtable-layouts', vtcpp])
    slots = {}
    for blk in re.finditer(r"VFTable indices for '(\w+)' \(\d+ entries\)\.\n((?:\s+\d+ \| .*\n)+)", dump):
        slots[blk.group(1)] = [re.match(r'\s+(\d+) \| (.*)$', l).groups() for l in blk.group(2).splitlines()]
    missing = [i for i in ifaces if i not in slots]
    if missing:
        sys.exit(f'no vftable for {missing}')
    cb = slots['CCallbackBase']
    assert [s for _, s in cb] == ['void CCallbackBase::Run(void *, bool, SteamAPICall_t)', 'void CCallbackBase::Run(void *)',
                                  'int CCallbackBase::GetCallbackSizeBytes()'], cb

    out = ['// Generated by tools/steam_gen.py from the Steamworks SDK 1.65 headers: do not edit.',
           '// STEAM_IFACE(class, "version"): the interface a version string names (the SDK\'s accessors).',
           '// STEAM_CLASS(class, slots); STEAM_SLOT(class, slot, method, write, member pointer type...): the MSVC vtable.',
           '// STEAM_DTOR(class, slot): a virtual destructor (MSVC scalar deleting destructor).',
           '// STEAM_RECORD(type): every struct of the SDK (steam.cpp keeps the callback ones).',
           '// STEAM_CONV(type, windows size, {win offset, mac offset, bytes}...): structs laid out differently.']
    seen = set()
    for f in sorted(os.listdir(SDK + '/steam')):
        for m in re.finditer(r'STEAM_DEFINE_\w*INTERFACE_ACCESSOR\(\s*(\w+)\s*\*(.*?)\)\s*;', open(SDK + '/steam/' + f, errors='replace').read(), re.S):
            cls, macro = m.group(1), re.findall(r'\b\w+\b', re.sub(r'"[^"]*"', '', m.group(2)))[-1]
            if (cls, macro) not in seen and macro.endswith(('_VERSION', '_INTERFACE_VERSION')):
                seen.add((cls, macro))
                out.append(f'STEAM_IFACE({cls}, {macro})')
    nslots = 0
    for i in ifaces:
        writes = set(WRITES.get(i, '').split())
        out.append(f'STEAM_CLASS({i}, {len(slots[i])})')
        for idx, sig in slots[i]:
            if '::~' in sig:
                out.append(f'STEAM_DTOR({i}, {idx})')
                nslots += 1
                continue
            m = re.match(r'(.*?)\b' + i + r'::(\w+)\((.*)\)(.*)$', sig)
            if not m:
                sys.exit(f'unparsed slot {i} {idx}: {sig}')
            ret, name, params, quals = m.groups()
            assert not quals.strip(), sig
            for t in nested.get(i, []):  # the dump prints nested types unqualified
                ret, params = (re.sub(r'(?<!::)\b' + t + r'\b', f'{i}::{t}', x) for x in (ret, params))
            out.append(f'STEAM_SLOT({i}, {idx}, {name}, {int(name in writes)}, {ret.strip()} ({i}::*)({params}))')
            nslots += 1
    for i, ws in WRITES.items():
        for w in ws.split():
            assert any(re.search(r'::' + w + r'\(', s) for _, s in slots[i]), (i, w)

    def same(n):
        return n in M and W[n]['size'] == M[n]['size'] and W[n]['fields'] == M[n]['fields']

    def copies(n, wbase, mbase):  # leaf copies of record n (a differing one) at the given bases
        fs = [f for f in W[n]['fields'] if f[2] == 2]
        ms = [f for f in M[n]['fields'] if f[2] == 2]
        assert len(fs) == len(ms) and all(a[3] == b[3] for a, b in zip(fs, ms)), n
        res = []
        for k, (wf, mf) in enumerate(zip(fs, ms)):
            assert not wf[1] and not mf[1], (n, wf)  # no bitfields in a converted record
            typ = wf[3].rsplit(' ', 1)[0]
            sub = next((r for r in W if r.split(' ', 1)[-1] == typ.replace('const ', '').split(' ', 1)[-1]
                        and r.split()[0] in ('struct', 'class', 'union') and r.split(' ', 1)[1] == typ.split(' ', 1)[-1]), None)
            if typ.startswith(('struct ', 'class ', 'union ')) and not typ.endswith(('*', ']')) and sub and not same(sub):
                res += copies(sub, wbase + wf[0], mbase + mf[0])
                continue
            assert not (typ.endswith(']') and re.match(r'(struct|class|union) ', typ) and
                        not same(next(r for r in W if r.split(' ', 1)[1] == typ.split(' ', 1)[1].split(' [')[0]))), (n, typ)
            wend = fs[k + 1][0] if k + 1 < len(fs) else W[n]['size']
            mend = ms[k + 1][0] if k + 1 < len(ms) else M[n]['size']
            res.append((wbase + wf[0], mbase + mf[0], min(wend - wf[0], mend - mf[0])))
        return res

    nconv = 0
    for n in sorted(W):
        kind, _, name = n.partition(' ')
        if kind != 'struct' or not re.fullmatch(r'\w+', name) or name.startswith(('ISteam', '__')) or n not in M:
            continue
        out.append(f'STEAM_RECORD({name})')
        if not same(n):
            cs = copies(n, 0, 0)
            out.append(f'STEAM_CONV({name}, {W[n]["size"]}, ' + ', '.join('{%d, %d, %d}' % c for c in cs) + ')')
            nconv += 1
    open(os.path.join(OUT, 'steam_gen.inc'), 'w').write('\n'.join(out) + '\n')
    print(f'{len(ifaces)} interfaces, {nslots} slots, {len(seen)} accessors, {nconv} converted structs -> build/steam/steam_gen.inc')


if __name__ == '__main__':
    main()
