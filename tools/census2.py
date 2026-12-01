"""Recursive-descent census (follows branches inside each .pdata range, decodes jump tables), so data inside
.text is not counted as code. Output: per-category instruction counts with function names (build/syms.tsv)."""
import bisect, collections, pickle, struct, sys
import capstone, pefile
pe = pefile.PE(sys.argv[1], fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
img = pe.get_memory_mapped_image()
syms = {}
for l in open('build/syms.tsv'):
    r, sz, k, n = l.rstrip('\n').split('\t', 3)
    if k in ('func', 'pubf'): syms.setdefault(int(r, 16), n)
ks = sorted(syms)
def name(r): i = bisect.bisect_right(ks, r) - 1; return syms[ks[i]] if i >= 0 else '?'
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
rf = sorted({(e.struct.BeginAddress, e.struct.EndAddress) for e in pe.DIRECTORY_ENTRY_EXCEPTION})
mn = collections.Counter(); byfn = collections.defaultdict(collections.Counter); insns = {}
COND = {'je','jne','jb','jae','jbe','ja','jl','jge','jle','jg','js','jns','jp','jnp','jo','jno','jrcxz','jecxz','loop','loope','loopne'}
for b, e in rf:
    work, seen = [b], set()
    while work:
        a = work.pop()
        while b <= a < e and a not in seen:
            seen.add(a)
            ins = next(md.disasm_lite(img[a:a + 15], a), None)
            if not ins: break
            _, size, m, ops = ins
            insns[a] = (size, m, ops)
            nxt = a + size
            if m in COND or m == 'jmp':
                if ops.startswith('0x'): work.append(int(ops, 16))
                elif m == 'jmp':  # jump table: look back for "mov r32, dword ptr [rX + rY*4 + table]"
                    for back in range(1, 40):
                        p = insns.get(a - back)
                        if p and p[1] == 'mov' and '*4 + 0x' in p[2] and 'dword ptr' in p[2]:
                            t = int(p[2].rsplit('+ 0x', 1)[1].rstrip(']'), 16)
                            for k in range(512):
                                v = struct.unpack_from('<I', img, t + 4 * k)[0]
                                if not (b <= v < e): break
                                work.append(v)
                            break
                if m == 'jmp': break
            if m in ('ret', 'int3', 'ud2') or (m == 'int' and ops == '0x29'): break
            a = nxt
nf = 0
for a, (size, m, ops) in insns.items():
    mn[m] += 1
pickle.dump(insns, open('build/insns.pkl', 'wb'))
def cat(m, ops):
    if (m.startswith('f') and m not in ('fxsave', 'fxrstor', 'fnop')) or m == 'wait': return 'x87'
    if any(k in m for k in ('fmadd', 'fmsub', 'fnmadd', 'fnmsub')): return 'fma'
    if m.lstrip('v') in ('rcpps', 'rcpss', 'rsqrtps', 'rsqrtss'): return 'approx'
    if m.lstrip('v') in ('dpps', 'dppd', 'haddps', 'hsubps', 'haddpd', 'roundss', 'roundps', 'roundsd', 'roundpd'): return 'sse-order/round:' + m
    if m.startswith('v'): return 'avx'
    if m in ('cpuid', 'rdtsc', 'rdtscp', 'xgetbv', 'syscall', 'int', 'ud2', 'pause', 'prefetchw', 'ldmxcsr', 'stmxcsr', 'popcnt', 'lzcnt', 'tzcnt', 'crc32', 'pcmpestri', 'pcmpistri', 'pcmpestrm', 'pcmpistrm', 'cmpxchg16b', 'movbe', 'shlx', 'shrx', 'sarx', 'rorx', 'andn', 'bzhi', 'pdep', 'pext', 'xchg', 'lahf', 'sahf', 'rep movsb', 'rep stosb', 'rep movsq', 'rep stosq', 'sfence', 'lfence', 'mfence'): return m
    if 'gs:' in ops: return 'gs:'
    if m.startswith('lock'): return 'lock'
for a, (size, m, ops) in insns.items():
    c = cat(m, ops)
    if c: byfn[c][name(a)] += 1
print('pdata ranges', len(rf), 'decoded insns', len(insns))
print('mnemonics', len(mn)); print(' '.join(f'{m}:{n}' for m, n in mn.most_common()))
for c, d in sorted(byfn.items(), key=lambda kv: -sum(kv[1].values())):
    print(f'\n## {c}: {sum(d.values())} insns in {len(d)} functions')
    for f, n in d.most_common(300 if c in ('x87', 'fma', 'approx') or c.startswith('sse-order') else 12): print(f'  {n:6} {f}')
