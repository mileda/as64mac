"""Load AS64's PE32+ modules at their chosen guest bases and expose sections, relocations, imports, exports, .pdata.
Adapted from ~/mow4mac/tools/pe.py (PE32). Guest address = host address (docs/PLAN.md K1), so bases must be free in
a macOS arm64 process: below the dyld shared cache (0x180000000+) and above the host executable (0x1xxxxxxxx low)."""
import os
import struct
from functools import cached_property
from pathlib import Path

import pefile

ROOT = Path(__file__).parent.parent
# The virtual game root (tools/make_game_root.sh): the AS64 package's as64.exe and DLLs are linked there.
DEFAULT_GAME_DIR = Path(__file__).resolve().parent.parent / "game"

# short name -> (file in the game dir, guest base). as64.exe has no relocations: it must sit at 0x140000000. The DLLs
# prefer 0x180000000 (inside the dyld shared cache on arm64 macOS) and are rebased via their DIR64 relocations.
MODULES = {
    "as64": ("as64.exe", 0x140000000),        # size 0x2566000 (1.2.15)
    "icuuc77": ("icuuc77.dll", 0x150000000),  # size 0x274000
    "icuin77": ("icuin77.dll", 0x150400000),  # size 0x371000
    "icudt77": ("icudt77.dll", 0x150800000),  # size 0x1e6e000, data only
    "vcomp140": ("vcomp140.dll", 0x150780000),  # size 0x35000, in the gap after icuin77 (below LOOKUP_HI); MSVC OpenMP, nothing imports it (TODO 62)
    # Miles Sound System 9.3b x64, recompiled (user 2026-12-05: the real Miles, its 3D and speaker modes): mss64.dll,
    # imported by as64.exe, and the providers AIL_startup loads from the redist directory ("*mss": game/mss). In the gap
    # after as64.exe, mapped at startup (runtime/main.c, lazy_dll.c)
    "mss64": ("mss64.dll", 0x14a000000),                 # size 0xa8000
    "mssbink": ("mss/binkawin64.asi", 0x14a100000),      # size 0x20000
    "mssdolby": ("mss/mss64dolby.flt", 0x14a140000),     # size 0x10000
    "mssds3d": ("mss/mss64ds3d.flt", 0x14a180000),       # size 0x17000
    "mssdsp": ("mss/mss64dsp.flt", 0x14a1c0000),         # size 0x2a000
    "msseax": ("mss/mss64eax.flt", 0x14a200000),         # size 0x26000
    "mssmp3": ("mss/mss64mp3.asi", 0x14a240000),         # size 0x29000
    "mssogg": ("mss/mss64ogg.asi", 0x14a280000),         # size 0x21000
    "msssrs": ("mss/mss64srs.flt", 0x14a2c0000),         # size 0x15000
}
MILES = ("mss64", "mssbink", "mssdolby", "mssds3d", "mssdsp", "msseax", "mssmp3", "mssogg", "msssrs")

# Same operation under another name (the Miles DLLs): `repz ret` (AMD's branch-predictor idiom) and `bnd ret` return;
# movnti is a non-temporal hint on a plain store (the host has no use for it).
ALIASES = {"repz ret": "ret", "rep ret": "ret", "bnd ret": "ret", "movnti": "mov"}


def game_dir() -> Path:
    return Path(os.environ.get("AS64_DIR", DEFAULT_GAME_DIR))


def build_dir(module: str) -> Path:
    return ROOT / "build" / module


class Image:
    """A PE32+ image mapped at `base` (default: its preferred base), with DIR64 relocations applied."""

    def __init__(self, path: Path, base: int | None = None):
        self.path = path
        self.pe = pefile.PE(str(path), fast_load=False)
        assert self.pe.OPTIONAL_HEADER.Magic == 0x20B, f"{path} is not PE32+"
        self.pref_base = self.pe.OPTIONAL_HEADER.ImageBase
        self.base = self.pref_base if base is None else base
        self.size = self.pe.OPTIONAL_HEADER.SizeOfImage
        self.entry = self.base + self.pe.OPTIONAL_HEADER.AddressOfEntryPoint
        self.sections = []
        for s in self.pe.sections:
            name = s.Name.rstrip(b"\0").decode()
            va = self.base + s.VirtualAddress
            self.sections.append((name, va, va + max(s.Misc_VirtualSize, s.SizeOfRawData), s))
        self.mem = self.pe.get_memory_mapped_image()
        delta = (self.base - self.pref_base) & 0xFFFFFFFFFFFFFFFF
        if delta:
            # icudt77.dll is data only (no code, no pointers), so it moves without relocations
            assert self.relocs or not any(s.Characteristics & 0x20000000 for *_, s in self.sections), \
                f"{path} has code but no relocations and cannot move from {self.pref_base:#x}"
            mem = bytearray(self.mem)
            for site in self.relocs:
                off = site - self.base
                v = struct.unpack_from("<Q", mem, off)[0]
                struct.pack_into("<Q", mem, off, (v + delta) & 0xFFFFFFFFFFFFFFFF)
            self.mem = bytes(mem)

    def section(self, name):
        for n, lo, hi, _ in self.sections:
            if n == name:
                return lo, hi
        raise KeyError(name)

    @cached_property
    def code_sections(self):
        """(lo, hi) of each executable section. as64 and ICU have only .text; the Miles DLLs add MSSMIXER, RADCODE,
        BINK and a `text` section of math routines after their data."""
        return [(lo, hi) for _, lo, hi, s in self.sections if s.Characteristics & 0x20000000]

    def code_span(self):
        """From the first executable section's start to the last one's end (data between them is never decoded: only
        the code_sections are, tools/discover.py)."""
        cs = self.code_sections
        return cs[0][0], cs[-1][1]

    def in_code(self, va):
        return any(lo <= va < hi for lo, hi in self.code_sections)

    def section_of(self, va):
        for n, lo, hi, _ in self.sections:
            if lo <= va < hi:
                return n
        return None

    def read(self, va, n):
        off = va - self.base
        return self.mem[off:off + n]

    def u32(self, va):
        return struct.unpack_from("<I", self.mem, va - self.base)[0]

    def u64(self, va):
        return struct.unpack_from("<Q", self.mem, va - self.base)[0]

    @cached_property
    def relocs(self) -> list[int]:
        """VAs of every absolute 64-bit address stored in the image (DIR64 relocations)."""
        out = []
        for block in getattr(self.pe, "DIRECTORY_ENTRY_BASERELOC", []):
            for e in block.entries:
                if e.type == 10:
                    out.append(self.base + e.rva)
                elif e.type not in (0,):
                    raise ValueError(f"unexpected relocation type {e.type} at {e.rva:#x}")
        return sorted(out)

    @cached_property
    def imports(self) -> dict[int, tuple[str, str]]:
        """IAT slot VA -> (dll, symbol)."""
        out = {}
        for d in getattr(self.pe, "DIRECTORY_ENTRY_IMPORT", []):
            dll = d.dll.decode()
            for imp in d.imports:
                name = imp.name.decode() if imp.name else f"#{imp.ordinal}"
                out[imp.address - self.pref_base + self.base] = (dll, name)
        return out

    @cached_property
    def exports(self) -> dict[int, list[str]]:
        """Exported VA -> names (forwarders excluded)."""
        out = {}
        d = getattr(self.pe, "DIRECTORY_ENTRY_EXPORT", None)
        for e in d.symbols if d else []:
            if e.forwarder is None:
                out.setdefault(self.base + e.address, []).append(e.name.decode() if e.name else f"#{e.ordinal}")
        return out

    @cached_property
    def pdata(self) -> list[tuple[int, int, int]]:
        """(begin VA, end VA, UNWIND_INFO VA) for every RUNTIME_FUNCTION, sorted by begin."""
        rva, size = (self.pe.OPTIONAL_HEADER.DATA_DIRECTORY[3].VirtualAddress,
                     self.pe.OPTIONAL_HEADER.DATA_DIRECTORY[3].Size)
        out = []
        for i in range(0, size - size % 12, 12):
            b, e, u = struct.unpack_from("<III", self.mem, rva + i)
            if b:
                out.append((self.base + b, self.base + e, self.base + (u & ~1)))
        return sorted(out)

    def stamp(self) -> str:
        """Which build of the file this is (PE link time, checksum, size): discover.pkl and build/fn_table.c record it so
        an analysis of another version of the file is never used (an in-place upgrade keeps build/)."""
        h = self.pe.FILE_HEADER, self.pe.OPTIONAL_HEADER
        return f"{h[0].TimeDateStamp:08x}-{h[1].CheckSum:08x}-{h[1].SizeOfImage:x}"

    def unwind_flags(self, uw: int) -> int:
        """UNW_FLAG_* bits of the UNWIND_INFO at VA `uw` (1 EHANDLER, 2 UHANDLER, 4 CHAININFO)."""
        return self.mem[uw - self.base] >> 3


def load(module="as64") -> Image:
    file, base = MODULES[module]
    return Image(game_dir() / file, base)


if __name__ == "__main__":  # self-check: every module loads at its base, ranges don't overlap and stay below 0x180000000
    spans = []
    for m in MODULES:
        img = load(m)
        spans.append((img.base, img.base + img.size, m))
        primary = sum(1 for _, _, u in img.pdata if not img.unwind_flags(u) & 4)
        print(f"{m:8} base={img.base:#x} size={img.size:#x} relocs={len(img.relocs)} imports={len(img.imports)} "
              f"pdata={len(img.pdata)} (primary {primary}) entry={img.entry:#x}")
    spans.sort()
    for (a, b, m), (c, d, n) in zip(spans, spans[1:]):
        assert b <= c, f"{m} overlaps {n}"
    assert spans[-1][1] <= 0x180000000, "module range reaches the dyld shared cache"
    as64 = load("as64")
    assert as64.u64(0x142510000) == 1 and as64.section_of(as64.u64(0x142510008)) == ".text"  # .gem: count, then code
    print("ok")
