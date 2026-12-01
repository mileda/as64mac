# Extract the sounds runtime/miles_test.c plays from the vanilla paks (zip files; only read):
#   python3 -I tools/miles_sounds.py <out folder>   then   build/miles_test <out folder>
# One file per format sound.pak has (t<tag>_<ch>ch_<bits>b.wav: IMA ADPCM, PCM 8/16/24, stereo) + the smallest music MP3.
import os, struct, sys, zipfile
out = sys.argv[1]
res = os.path.join(os.environ.get('AS2_DIR', os.path.expanduser('~/Games/Men of War Assault Squad 2')), 'resource')
os.makedirs(out, exist_ok=True)
got = set()
z = zipfile.ZipFile(f'{res}/sound.pak')
for n in z.namelist():
    if not n.lower().endswith('.wav'):
        continue
    d = z.read(n)
    i, fmt = 12, None
    while d[:4] == b'RIFF' and i + 8 <= len(d):
        sz = struct.unpack('<I', d[i + 4:i + 8])[0]
        if d[i:i + 4] == b'fmt ':
            fmt = struct.unpack('<HHIIHH', d[i + 8:i + 24])
        i += 8 + ((sz + 1) & ~1)
    if fmt and (fmt[0], fmt[1], fmt[5]) not in got and 20000 < len(d) < 400000:
        got.add((fmt[0], fmt[1], fmt[5]))
        open(f'{out}/t{fmt[0]:x}_{fmt[1]}ch_{fmt[5]}b.wav', 'wb').write(d)
m = zipfile.ZipFile(f'{res}/music.pak')
n = min((i.file_size, i.filename) for i in m.infolist() if i.filename.endswith('.mp3'))[1]
open(f'{out}/music.mp3', 'wb').write(m.read(n))
print(sorted(got), n)
