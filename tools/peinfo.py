"""Dump PE32+ headers, sections, data directories and imports of a module (read-only)."""
import sys, pefile
pe = pefile.PE(sys.argv[1])
oh = pe.OPTIONAL_HEADER
print(f"magic={oh.Magic:#x} base={oh.ImageBase:#x} entry={oh.AddressOfEntryPoint:#x} size={oh.SizeOfImage:#x} dllchar={oh.DllCharacteristics:#x} subsys={oh.Subsystem}")
for s in pe.sections:
    print(f"SEC {s.Name.rstrip(b'\\0').decode():10} va={s.VirtualAddress:#10x} vsz={s.Misc_VirtualSize:#10x} raw={s.SizeOfRawData:#10x} ch={s.Characteristics:#x}")
for i, d in enumerate(oh.DATA_DIRECTORY):
    if d.Size: print(f"DIR {d.name:40} rva={d.VirtualAddress:#x} size={d.Size:#x}")
for d in getattr(pe, 'DIRECTORY_ENTRY_IMPORT', []):
    names = [(i.name.decode() if i.name else f'#{i.ordinal}') for i in d.imports]
    print(f"IMP {d.dll.decode()} {len(names)}: {' '.join(names)}")
for d in getattr(pe, 'DIRECTORY_ENTRY_DELAY_IMPORT', []):
    names = [(i.name.decode() if i.name else f'#{i.ordinal}') for i in d.imports]
    print(f"DELAY {d.dll.decode()} {len(names)}: {' '.join(names)}")
tls = getattr(pe, 'DIRECTORY_ENTRY_TLS', None)
if tls: print("TLS", tls.struct)
lc = getattr(pe, 'DIRECTORY_ENTRY_LOAD_CONFIG', None)
if lc: print("LOADCFG", {k: hex(v) for k, v in lc.struct.dump_dict().items() if isinstance(v, dict) and isinstance(v.get('Value'), int) for v in [v['Value']] } if False else lc.struct)
