#!/usr/bin/env python3
"""A synthetic CUSA00552 dump for the C++ preparation's tests (prep/tests/diff_test.py).

Plaintext SELF files built here, no game data: an eboot (base and update), libc.prx,
libSceFios2.prx and the param.sfo files. They exercise what prepare.py and link_modules.py
handle: every relocation kind, imports by function and object, libSceLibcInternal served by libc,
a TLS module relocation, a weak undefined symbol, fs loads, TLS and process parameter headers.
The update's eboot holds the bytes every patch of probe_tlou.py checks, so the patches apply; with
--code <shared object> its segments (compiled C code with .eh_frame_hdr, tests/redzone_code.c) are
part of the eboot for the red-zone table.

Usage: make_fixture.py <folder> [--code rz.so]   (writes <folder>/CUSA00552 and CUSA00552-patch)
"""
import argparse
import hashlib
import base64
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def nid(name):
    salt = bytes.fromhex('518d64a635ded8c1e6b039b1c3e55230')
    digest = hashlib.sha1(name.encode('ascii') + salt).digest()[:8][::-1]
    return base64.b64encode(digest).decode().rstrip('=').replace('/', '-')


def encode_id(value):
    alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-'
    result = alphabet[value & 63]
    value >>= 6
    while value:
        result = alphabet[value & 63] + result
        value >>= 6
    return result


def sfo(entries):
    keys, data, index = b'', b'', b''
    for key, value in entries:
        if isinstance(value, int):
            raw, fmt = struct.pack('<I', value), 0x404
        else:
            raw, fmt = value.encode() + b'\0', 0x204
        cap = (len(raw) + 3) & ~3
        index += struct.pack('<HHIII', len(keys), fmt, len(raw), cap, len(data))
        keys += key.encode() + b'\0'
        data += raw.ljust(cap, b'\0')
    keys = keys.ljust((len(keys) + 3) & ~3, b'\0')
    key_table = 20 + len(index)
    return b'\0PSF' + struct.pack('<IIII', 0x101, key_table, key_table + len(keys), len(entries)) + index + keys + data


class Module:
    """An ELF image of PS4 module format: segments, dynlib data (strings, symbols, relocations)."""

    def __init__(self):
        self.segments = []      # (type, flags, vaddr, data, memsz)
        self.strings = bytearray(b'\0')
        self.symbols = []       # (name offset, info, section, value, size)
        self.rela, self.jmprel = [], []
        self.tags = []          # (tag, value) besides the table tags

    def string(self, text):
        if not text:
            return 0
        at = len(self.strings)
        self.strings += text.encode() + b'\0'
        return at

    def symbol(self, name, kind=2, binding=1, section=0, value=0, size=0):
        self.symbols.append((self.string(name), binding << 4 | kind, section, value, size))
        return len(self.symbols) - 1

    def library(self, tag, name, ident, version=1):
        self.tags.append((tag, self.string(name) | version << 32 | ident << 48))

    def build(self):
        # Dynlib data: strings, symbols, rela, jmprel (offsets inside the blob).
        blob = bytearray()

        def put(data):
            at = len(blob)
            blob.extend(data)
            blob.extend(bytes(-len(blob) % 8))
            return at, len(data)
        str_at, str_size = put(bytes(self.strings))
        syms = b''.join(struct.pack('<IBBHQQ', n, info, 0, sec, v, s) for n, info, sec, v, s in self.symbols)
        sym_at, sym_size = put(syms)
        rela_at, rela_size = put(b''.join(struct.pack('<QQq', t, sym << 32 | kind, a) for t, kind, sym, a in self.rela))
        jmp_at, jmp_size = put(b''.join(struct.pack('<QQq', t, sym << 32 | kind, a) for t, kind, sym, a in self.jmprel))
        tags = self.tags + [(0x61000035, str_at), (0x61000037, str_size), (0x61000039, sym_at), (0x6100003f, sym_size),
                            (0x61000029, rela_at), (0x6100002d, rela_size), (0x6100002f, jmp_at), (0x61000031, jmp_size),
                            (0, 0)]
        dynamic = b''.join(struct.pack('<QQ', t, v) for t, v in tags)
        phdrs = list(self.segments) + [(2, 4, 0, dynamic, len(dynamic)), (0x61000000, 4, 0, bytes(blob), 0)]
        # ELF: header, program headers, then each segment's file bytes (page aligned).
        count = len(phdrs)
        offset = (64 + 56 * count + 0xfff) & ~0xfff
        layout = []
        for kind, flags, vaddr, data, memsz in phdrs:
            layout.append((kind, flags, offset, vaddr, data, memsz))
            offset = (offset + len(data) + 0xfff) & ~0xfff
        entry = next((v for k, f, v, d, m in phdrs if k == 1 and f & 1), 0)
        elf_header = struct.pack('<16sHHIQQQIHHHHHH', b'\x7fELF\x02\x01\x01\x09', 0xfe10, 62, 1, entry, 64, 0, 0,
                                 64, 56, count, 0, 0, 0)
        ph = b''.join(struct.pack('<IIQQQQQQ', k, f, off, v, v, len(d), max(m, len(d)), 0x1000)
                      for k, f, off, v, d, m in layout)
        # SELF: header, one entry per program header with file bytes, the ELF header and program
        # headers, then the segment bytes.
        with_data = [i for i, (k, f, off, v, d, m) in enumerate(layout) if d]
        self_header = bytearray(32)
        self_header[:4] = b'O\x15=\x1d'
        struct.pack_into('<H', self_header, 24, len(with_data))
        body_at = 32 + 32 * len(with_data) + len(elf_header) + len(ph)
        body_at = (body_at + 15) & ~15
        entries, body = b'', bytearray()
        for i in with_data:
            k, f, off, v, d, m = layout[i]
            entries += struct.pack('<QQQQ', 0x800 | i << 20, body_at + len(body), len(d), len(d))
            body += d
            body += bytes(-len(body) % 16)
        head = bytes(self_header) + entries + elf_header + ph
        return head + bytes(body_at - len(head)) + bytes(body)


def place(image, at, hexbytes):
    data = bytes.fromhex(hexbytes)
    image[at:at + len(data)] = data


def eboot(code=None, with_patch_bytes=True):
    m = Module()
    libc, internal, kernel, fios = 'A', 'B', 'C', 'D'
    m.library(0x61000013, 'libc', 0)
    m.library(0x61000015, 'libSceLibcInternal', 1)
    m.library(0x61000015, 'libkernel', 2)
    m.library(0x61000015, 'libSceFios2', 3)
    m.library(0x6100000d, 'libc', 0)
    m.library(0x6100000f, 'libSceLibcInternal', 1)
    m.library(0x6100000f, 'libkernel', 2)
    m.library(0x6100000f, 'libSceFios2', 3)
    m.tags.append((1, m.string('libc.prx')))
    m.tags.append((1, m.string('libSceFios2.prx')))
    size = 0x1700000
    image = bytearray(0x10000)
    if code:
        for vaddr, data, memsz, flags in code:
            image[vaddr:vaddr + len(data)] = data
    text = bytearray(0x1200000 - 0x10000)    # 0x10000 .. 0x1200000: code and read-only data
    relro = bytearray(0x100000)              # 0x1400000: the memory map table
    if with_patch_bytes:
        sys.path.insert(0, str(ROOT / 'tools'))
        import probe_tlou as p
        size_wide = (2560, 1080)
        lists = [p.CHEATS['flashlight'], p.JOB_SLEEP, p.PRO_SHADOWS, p.AMBIENT_SHADOWS_HALF, p.aim_assist_off_patch(),
                 p.render_size_patch(size_wide, p.render_extra_mib(size_wide)), p.aspect_patch(size_wide)]
        lists += list(p.FIXES.values())
        for changes in lists:
            for at, original, _ in changes:
                if 0x10000 <= at < 0x1200000:
                    place(text, at - 0x10000, original)
                elif 0x1400000 <= at < 0x1500000:
                    place(relro, at - 0x1400000, original)
                else:
                    raise SystemExit(f'patch site {at:#x} outside the fixture')
    else:
        text[0x697B98 - 0x10000:0x697B98 - 0x10000 + 9] = bytes.fromhex('C4C17A1195D4070000')
    # Code with an fs load in the main executable too.
    text[0x100:0x109] = bytes.fromhex('64488b042500000000')
    text[0x109] = 0xc3
    if code:
        for vaddr, data, memsz, flags in code:
            m.segments.append((1, flags, vaddr, bytes(image[vaddr:vaddr + len(data)]), memsz))
    else:
        m.segments.append((1, 5, 0x1000, b'\xc3' * 16, 16))
    m.segments.append((1, 5, 0x10000, bytes(text), len(text)))
    m.segments.append((0x61000010, 4, 0x1400000, bytes(relro), len(relro)))
    data = bytearray(0x8000)
    m.segments.append((1, 6, 0x1600000, bytes(data), 0x40000))
    m.segments.append((7, 4, 0x1600100, b'\x11' * 0x20, 0x80))           # TLS
    m.segments.append((0x61000001, 4, 0x1600200, b'\x22' * 0x40, 0x40))  # process parameters
    # Imports: functions, an object (kind 2), libSceLibcInternal served by libc, unresolved.
    memcpy = m.symbol(f"{nid('memcpy')}#{libc}#{libc}")
    malloc = m.symbol(f"{nid('malloc')}#{internal}#{internal}")
    errno = m.symbol(f"{nid('_errno_obj')}#{libc}#{libc}", kind=1)
    kern = m.symbol(f"{nid('sceKernelGetDirectMemorySize')}#{kernel}#{kernel}")
    fio = m.symbol(f"{nid('sceFiosInitialize')}#{fios}#{fios}")
    absolute = m.symbol('absolute_value', kind=1, section=0xfff1, value=0x1234)
    local = m.symbol('local_value', kind=1, section=3, value=0x1600010)
    base = 0x1600400
    m.rela += [(base + 0, 8, 0, 0x10100), (base + 8, 1, memcpy, 0), (base + 16, 6, errno, 16),
               (base + 24, 7, malloc, 0), (base + 32, 1, kern, 0), (base + 40, 1, absolute, 8),
               (base + 48, 1, local, 4), (base + 56, 1, memcpy, 0)]
    m.jmprel += [(base + 64, 7, fio, 0), (base + 72, 7, kern, 0)]
    return m.build()


def libc_prx(variant=0):
    m = Module()
    m.library(0x61000013, 'libc', 0)
    m.library(0x61000015, 'libkernel', 1)
    m.library(0x6100000d, 'libc', 0)
    m.library(0x6100000f, 'libkernel', 1)
    m.tags.append((12, 0x1010))                       # DT_INIT
    code = bytearray(0x200)
    code[0] = 0xc3                                    # _init_env: ret
    code[0x10] = 0xc3
    code[0x20:0x29] = bytes.fromhex('64488b042500000000')
    code[0x29] = 0xc3
    code[0x40] = variant
    m.segments.append((1, 5, 0x1000, bytes(code), len(code)))
    m.segments.append((1, 6, 0x4000, bytes(0x100), 0x1000))
    m.segments.append((7, 4, 0x4800, b'\x33' * 16, 0x40))   # TLS
    for name, value, kind in (('_init_env', 0x1000, 2), ('memcpy', 0x1010, 2), ('malloc', 0x1020, 2),
                              ('_errno_obj', 0x4010, 1), ('strlen', 0x1030, 2)):
        m.symbol(f"{nid(name)}#A#A", kind=kind, section=1, value=value, size=1 if name == '_init_env' else 16)
    weak = m.symbol('module_start', binding=2)
    tls = m.symbol('', kind=3)
    kern = m.symbol(f"{nid('sceKernelUsleep')}#B#B")
    m.rela += [(0x4000, 8, 0, 0x1010), (0x4008, 1, weak, 0), (0x4010, 16, tls, 0), (0x4018, 1, kern, 0)]
    return m.build()


def fios_prx():
    m = Module()
    m.library(0x61000013, 'libSceFios2', 0)
    m.library(0x61000015, 'libc', 1)
    m.library(0x6100000d, 'libSceFios2', 0)
    m.library(0x6100000f, 'libc', 1)
    m.segments.append((1, 5, 0x0, b'\xc3' * 0x40, 0x40))
    m.segments.append((1, 6, 0x2000, bytes(0x40), 0x100))
    m.symbol(f"{nid('sceFiosInitialize')}#A#A", kind=2, section=1, value=0x10, size=8)
    strlen = m.symbol(f"{nid('strlen')}#B#B")
    newimp = m.symbol(f"{nid('sceKernelOpen')}#B#B")
    m.rela += [(0x2000, 1, strlen, 0), (0x2008, 1, newimp, 0), (0x2010, 8, 0, 0x10)]
    return m.build()


def load_code(path):
    """PT_LOAD segments (vaddr, bytes, memsz, flags) of a compiled shared object."""
    data = Path(path).read_bytes()
    phoff, = struct.unpack_from('<Q', data, 0x20)
    phnum, = struct.unpack_from('<H', data, 0x38)
    out = []
    for i in range(phnum):
        kind, flags, offset, vaddr, _, filesz, memsz, _ = struct.unpack_from('<IIQQQQQQ', data, phoff + 56 * i)
        if kind == 1:
            if vaddr + memsz > 0x10000:
                raise SystemExit('the shared object is too large for the fixture')
            out.append((vaddr, data[offset:offset + filesz], memsz, flags))
    return out


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('folder', type=Path)
    a.add_argument('--code', type=Path)
    args = a.parse_args()
    code = load_code(args.code) if args.code else None
    game, update = args.folder / 'CUSA00552', args.folder / 'CUSA00552-patch'
    for folder in (game / 'sce_module', game / 'sce_sys', update / 'sce_module', update / 'sce_sys', game / 'dvdroot_ps4'):
        folder.mkdir(parents=True, exist_ok=True)
    common = [('TITLE_ID', 'CUSA00552'), ('TITLE', 'The Last of Us Remastered'), ('USER_DEFINED_PARAM_1', 7),
              ('USER_DEFINED_PARAM_3', 0x10203)]
    (game / 'sce_sys/param.sfo').write_bytes(sfo(common + [('APP_VER', '01.00'), ('CATEGORY', 'gd')]))
    (update / 'sce_sys/param.sfo').write_bytes(sfo(common + [('APP_VER', '01.11'), ('CATEGORY', 'gp'),
                                                              ('USER_DEFINED_PARAM_2', 5)]))
    (game / 'eboot.bin').write_bytes(eboot(code, with_patch_bytes=False))
    (update / 'eboot.bin').write_bytes(eboot(code, with_patch_bytes=True))
    (game / 'sce_module/libc.prx').write_bytes(libc_prx(0))
    (update / 'sce_module/libc.prx').write_bytes(libc_prx(1))
    (game / 'sce_module/libSceFios2.prx').write_bytes(fios_prx())
    (game / 'dvdroot_ps4/readme.txt').write_text('fixture\n')
    print(f'Fixture: {game} and {update}')


if __name__ == '__main__':
    main()
