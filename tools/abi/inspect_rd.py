"""Read-only AArch64 inspection. All input addresses are ELF VAs in hex."""
import argparse
import mmap
import struct
from pathlib import Path

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
from elftools.elf.elffile import ELFFile

# Address points and Context::renderFrame landmarks from REPORT-2.
BUILDS = {
    '52': ('52.3', 0x131b50d8, 0x113c0b74),
    '60': ('60.4', 0x13ed1910, 0x11d89a1c),
    '66': ('66.1', 0x13ed24a0, 0x11d8a57c),
    '70': ('70.3', 0x13fffa88, 0x135adcc0),
}
ROOT = Path(__file__).resolve().parents[3] / 'levi-litematica/re'


class Image:
    def __init__(self, build, root=ROOT):
        version, self.vptr, self.render = BUILDS[build]
        with (root / f'mcpe-1.26.{version}/libminecraftpe.so').open('rb') as f:
            self.data = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        elf = ELFFile(self.data)
        self.id = next(elf.get_section_by_name('.note.gnu.build-id').iter_notes()).n_desc
        assert elf['e_machine'] == 'EM_AARCH64'
        rx = next(p for p in elf.iter_segments() if p['p_type'] == 'PT_LOAD')
        assert rx['p_vaddr'] == rx['p_offset'] == 0
        self.limit = rx['p_filesz']
        self.eh = elf.get_section_by_name('.eh_frame_hdr')['sh_addr']
        assert self.data[self.eh:self.eh+4] == bytes.fromhex('011b033b')
        self.n = self.read('I', self.eh+8)
        r = elf.get_section_by_name('.rela.dyn')
        self.slots = []
        pos = r["sh_offset"]
        for i in range(59):
            target = self.vptr + i*8
            pos = self.data.find(struct.pack('<QQ', target, 1027), pos,
                                 r['sh_offset'] + r['sh_size'])
            assert pos >= 0, hex(target)
            self.slots.append(self.read('Q', pos+16))
        self.cs = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)

    def read(self, fmt, va):
        assert va < self.limit
        return struct.unpack_from('<'+fmt, self.data, va)[0]

    def start(self, i):
        return self.eh + self.read('i', self.eh+12+i*8)

    def span(self, va):
        lo, hi = 0, self.n
        while lo+1 < hi:
            mid = (lo+hi)//2
            if self.start(mid) <= va:
                lo = mid
            else:
                hi = mid
        return self.start(lo), self.start(hi)

    def code(self, a, b):
        assert 0 <= a < b <= self.limit
        return self.cs.disasm_lite(self.data[a:b], a)

    def function(self, addr):
        return self.code(*self.span(addr))

    def executor(self):
        calls = [int(op[1:], 0) for _, _, m, op in self.function(self.render) if m == 'bl']
        return next(t for t in calls if calls.count(t) == 2 and self.span(t)[1]-t > 0x900)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-b', choices=BUILDS, default='70')
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('ranges', nargs='*', help='s51, render, exec, VA or start:end (exclusive)')
    args = parser.parse_args()
    lib = Image(args.b, args.root)
    if not args.ranges:
        print(lib.id, 'executor', hex(lib.executor()))
        for i, addr in enumerate(lib.slots):
            print(f'{i:2} {addr:x} {lib.span(addr)[1]-addr:5}', ' '.join(
                f'{m} {op}' for _, _, m, op in lib.code(addr, min(addr+12, lib.span(addr)[1]))))
    for spec in args.ranges:
        if ':' in spec:
            a, b = (int(v, 16) for v in spec.split(':'))
        else:
            if spec.startswith('s'):
                a = lib.slots[int(spec[1:])]
            elif spec == 'render':
                a = lib.render
            elif spec == 'exec':
                a = lib.executor()
            else:
                a = int(spec, 16)
            a, b = lib.span(a)
        for va, _, m, op in lib.code(a, b):
            print(f'{va:x} {m} {op}')


if __name__ == '__main__':
    main()
