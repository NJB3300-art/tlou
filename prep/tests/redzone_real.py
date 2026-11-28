#!/usr/bin/env python3
"""The red-zone table of real compiled code: C++ (Zydis) against red_zone_table.py (iced-x86).

  redzone_real.py <tlou-prep> <elf>... [--work DIR]

Each x86-64 ELF file (a system library, a program: compiler output with .eh_frame_hdr) is
wrapped as a G3PROBE5 linked image (its PT_LOAD segments at their addresses) and both tools make
its table; tests/diff_test.py compare_red_zone checks they protect the same instructions.
"""
import argparse
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import diff_test  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def wrap(elf_path, out):
    data = elf_path.read_bytes()
    phoff, = struct.unpack_from('<Q', data, 0x20)
    phnum, = struct.unpack_from('<H', data, 0x38)
    loads = []
    for i in range(phnum):
        kind, flags, offset, vaddr, _, filesz, memsz, _ = struct.unpack_from('<IIQQQQQQ', data, phoff + 56 * i)
        if kind == 1:
            loads.append((vaddr, memsz, flags, data[offset:offset + filesz]))
    size = max(v + m for v, m, f, d in loads)
    size = (size + 0xffff) & ~0xffff
    image = bytearray(size)
    for v, m, f, d in loads:
        image[v:v + len(d)] = d
    head = struct.pack('<8s6Q', b'G3PROBE5', size, 0, len(loads), 0, 0, 0) + struct.pack('<Q', 0) + bytes(32)
    head += struct.pack('<Q', 0) + struct.pack('<Q', 0)
    head += b''.join(struct.pack('<3Q', v, m, f) for v, m, f, d in loads)
    out.write_bytes(head + bytes(image))


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('tool', type=Path)
    a.add_argument('elfs', type=Path, nargs='+')
    a.add_argument('--work', type=Path, default=Path('/tmp/tlou-rz-real'))
    args = a.parse_args()
    for elf in args.elfs:
        work = args.work / elf.name
        (work / 'py').mkdir(parents=True, exist_ok=True)
        (work / 'cpp').mkdir(parents=True, exist_ok=True)
        linked = work / 'boot-linked.bin'
        wrap(elf, linked)
        print(f'== {elf} ({linked.stat().st_size:,} bytes)')
        py = subprocess.run([sys.executable, str(ROOT / 'gow3_pc/scripts/red_zone_table.py'), str(linked),
                             '--out', str(work / 'py'), '--isa', 'off'], capture_output=True, text=True)
        print('  python: ' + (py.stdout.strip().splitlines() or [''])[-1])
        cpp = subprocess.run([str(args.tool), '--red-zone-table', str(linked), '--out', str(work / 'cpp')],
                             capture_output=True, text=True)
        print('  C++:    ' + (cpp.stdout.strip() or cpp.stderr.strip()))
        diff_test.compare_red_zone(work / 'py', work / 'cpp')
    if diff_test.failures:
        print(f'{len(diff_test.failures)} check(s) failed')
        return 1
    print('All checks passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
