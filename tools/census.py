"""Instruction census over every .pdata function range of as64.exe: mnemonic counts, and per-function hits for
x87, FMA, approximate reciprocals, AVX/VEX, and other host-sensitive instructions. Names from build/syms.tsv."""
import bisect, collections, pickle, struct, sys
import capstone, pefile
EXE = sys.argv[1]
pe = pefile.PE(EXE, fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
img = pe.get_memory_mapped_image(); B = pe.OPTIONAL_HEADER.ImageBase
syms = {}
for l in open('build/syms.tsv'):
    r, sz, k, n = l.rstrip('\n').split('\t', 3)
    if k in ('func', 'pubf') or k == 'pub' and int(r, 16) < 0x1023000: syms.setdefault(int(r, 16), n)
ks = sorted(syms)
def name(rva):
    i = bisect.bisect_right(ks, rva) - 1
    return syms[ks[i]] if i >= 0 else '?'
rf = [(e.struct.BeginAddress, e.struct.EndAddress) for e in pe.DIRECTORY_ENTRY_EXCEPTION]
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
mn = collections.Counter(); hits = collections.defaultdict(collections.Counter); total = 0; gaps = 0
X87 = lambda m: m.startswith('f') and m not in ('fxsave', 'fxrstor', 'fnop') or m in ('wait',)
for b, e in rf:
    a = b
    for (addr, size, m, ops) in md.disasm_lite(img[b:e], b):
        total += 1; mn[m] += 1; a = addr + size
        cat = None
        if X87(m): cat = 'x87'
        elif 'fmadd' in m or 'fmsub' in m or 'fnmadd' in m or 'fnmsub' in m: cat = 'fma'
        elif m in ('rcpps', 'rcpss', 'rsqrtps', 'rsqrtss', 'vrcpps', 'vrcpss', 'vrsqrtps', 'vrsqrtss'): cat = 'approx'
        elif m in ('cpuid', 'rdtsc', 'rdtscp', 'xgetbv', 'int3', 'int', 'syscall', 'ud2', 'pause', 'lfence', 'mfence', 'sfence', 'prefetchw', 'stmxcsr', 'ldmxcsr', 'fxsave', 'fxrstor', 'xsave', 'xrstor', 'rdrand', 'crc32', 'popcnt', 'lzcnt', 'tzcnt', 'bmi', 'pdep', 'pext', 'shlx', 'shrx', 'sarx', 'rorx', 'andn', 'bextr', 'blsr', 'blsi', 'blsmsk', 'movbe', 'aesenc', 'pclmulqdq', 'sha1msg1'): cat = m
        elif m.startswith('v'): cat = 'avx'
        elif 'gs:' in ops: cat = 'gs'
        elif m.startswith('lock') or m.startswith('xchg') or m.startswith('cmpxchg'): cat = 'atomic'
        if cat: hits[cat][b] += 1
    if a != e: gaps += 1
print('functions(pdata)', len(rf), 'insns', total, 'ranges not fully decoded', gaps)
print('top mnemonics', mn.most_common(40))
for cat, c in sorted(hits.items(), key=lambda kv: -sum(kv[1].values())):
    print(f'\n## {cat}: {sum(c.values())} insns in {len(c)} functions')
    agg = collections.Counter()
    for b, n in c.items(): agg[name(b)] += n
    for nm, n in agg.most_common(25 if cat not in ('x87', 'fma', 'approx') else 200): print(f'  {n:6} {nm}')
pickle.dump((mn, dict(hits)), open('build/census.pkl', 'wb'))
