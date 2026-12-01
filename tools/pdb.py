"""Minimal MSF/PDB reader: every function (S_GPROC32/S_LPROC32 from module streams) and every public/global
data symbol (S_PUB32/S_GDATA32/S_LDATA32), as RVA -> name. Read-only; no type info.

python3 -I tools/pdb.py as64.pdb out.tsv   -> rows: rva  size  kind  name
"""
import mmap
import struct
import sys


class MSF:
    def __init__(self, path):
        f = open(path, "rb")
        self.m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        assert self.m[:24] == b"Microsoft C/C++ MSF 7.00", "not an MSF 7.0 PDB"
        self.bs, _, _, ndir, _, bmap = struct.unpack_from("<6I", self.m, 32)
        nblk = -(-ndir // self.bs)
        dblocks = struct.unpack_from(f"<{nblk}I", self.m, bmap * self.bs)
        d = b"".join(self.m[b * self.bs:(b + 1) * self.bs] for b in dblocks)[:ndir]
        n = struct.unpack_from("<I", d)[0]
        sizes = [0 if s == 0xFFFFFFFF else s for s in struct.unpack_from(f"<{n}I", d, 4)]
        off, self.streams = 4 + 4 * n, []
        for s in sizes:
            k = -(-s // self.bs)
            self.streams.append((s, struct.unpack_from(f"<{k}I", d, off)))
            off += 4 * k

    def stream(self, i):
        size, blocks = self.streams[i]
        return b"".join(self.m[b * self.bs:(b + 1) * self.bs] for b in blocks)[:size]


def records(buf, off, end):
    while off + 4 <= end:
        ln, kind = struct.unpack_from("<HH", buf, off)
        if ln < 2:
            break
        yield kind, off + 4, buf[off + 4:off + 2 + ln]
        off += 2 + ln


def cstr(b, o):
    return b[o:b.index(b"\0", o)].decode("utf-8", "replace")


def read(path):
    msf = MSF(path)
    dbi = msf.stream(3)
    (_, _, _, gsi, _, psi, _, symrec, _, modsz, secsz, mapsz, srcsz, tsmsz, _, dbgsz, ecsz) = struct.unpack_from(
        "<iIIHHHHHHiiiiiIii", dbi)
    o = 64
    mods = dbi[o:o + modsz]
    dbg = dbi[o + modsz + secsz + mapsz + srcsz + tsmsz + ecsz:][:dbgsz]
    sh = struct.unpack_from("<H", dbg, 10)[0]  # optional debug header slot 5 = section headers
    shs = msf.stream(sh)
    secva = [struct.unpack_from("<I", shs, i + 12)[0] for i in range(0, len(shs), 40)]
    out = {}

    def put(seg, off, size, kind, name):
        if 1 <= seg <= len(secva):
            rva = secva[seg - 1] + off
            if kind == "func" or rva not in out:
                out[rva] = (size, kind, name)

    o = 0
    while o + 64 <= len(mods):
        modstream, symsz = struct.unpack_from("<HI", mods, o + 34)
        o += 64
        o = mods.index(b"\0", o) + 1
        o = mods.index(b"\0", o) + 1
        o = (o + 3) & ~3
        if modstream == 0xFFFF:
            continue
        s = msf.stream(modstream)
        for kind, p, r in records(s, 4, symsz):
            if kind in (0x1110, 0x110F, 0x1146, 0x1147):  # S_[GL]PROC32 (+ _ID)
                size, = struct.unpack_from("<I", r, 12)
                off, seg = struct.unpack_from("<IH", r, 28)
                put(seg, off, size, "func", cstr(r, 35))
    s = msf.stream(symrec)
    for kind, p, r in records(s, 0, len(s)):
        if kind == 0x110E:  # S_PUB32
            flags, off, seg = struct.unpack_from("<IIH", r)
            put(seg, off, 0, "pub" + ("f" if flags & 2 else ""), cstr(r, 10))
        elif kind in (0x110C, 0x110D):  # S_LDATA32 / S_GDATA32
            off, seg = struct.unpack_from("<IH", r, 4)
            put(seg, off, 0, "data", cstr(r, 10))
    return out


if __name__ == "__main__":
    syms = read(sys.argv[1])
    with open(sys.argv[2], "w") as f:
        for rva in sorted(syms):
            size, kind, name = syms[rva]
            f.write(f"{rva:#x}\t{size}\t{kind}\t{name}\n")
    print(len(syms), "symbols", sum(1 for v in syms.values() if v[1] == "func"), "functions")
