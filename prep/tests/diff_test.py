#!/usr/bin/env python3
"""The C++ preparation (tlou-prep) against the Python scripts it replaces, on a synthetic dump.

  diff_test.py <tlou-prep> [--work DIR] [--code rz.so]

1. tests/make_fixture.py writes a dump (game and update) into the work folder.
2. probe_tlou.py --stage runs the Python pipeline on it (prepare.py, link_modules.py,
   content_profile.py, red_zone_table.py when iced-x86 is installed, the patches); prepare.py and
   link_modules.py also run on their own for boot.bin and eboot.elf.
3. tlou-prep writes the same, for several patch settings.
4. boot.bin, eboot.elf, boot-linked.bin, content.bin and patches.bin must be byte for byte the
   same; boot.json the same command line, environment and files. The red-zone table (iced and
   Zydis encode some instructions differently) must protect the same instructions with the same
   patch layout, and its stubs must decode to the same instructions.
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / 'gow3_pc/scripts'
failures = []


def check(condition, message):
    print(('ok   ' if condition else 'FAIL ') + message)
    if not condition:
        failures.append(message)


def python_stage(work, game, env_extra):
    """probe_tlou.py --stage with its ROOT in the work folder (it writes analysis/ there)."""
    root = work / 'pyroot'
    if root.exists():
        shutil.rmtree(root)
    (root / 'gow3_pc').mkdir(parents=True)
    (root / 'tools').mkdir()
    try:
        os.symlink(SCRIPTS, root / 'gow3_pc/scripts', target_is_directory=True)
    except OSError:                       # Windows without the symlink privilege
        shutil.copytree(SCRIPTS, root / 'gow3_pc/scripts')
    shutil.copy(ROOT / 'tools/probe_tlou.py', root / 'tools/probe_tlou.py')
    user = root / 'analysis/tlou-user'
    user.mkdir(parents=True)
    ini = env_extra.pop('ini', None)
    if ini:
        (user / 'tlou.ini').write_text(ini)
    stage = work / 'stage-py'
    if stage.exists():
        shutil.rmtree(stage)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('GOW3_', 'TLOU_'))}
    env.update(env_extra)
    env['PYTHONPATH'] = str(root / 'out/pydeps')
    subprocess.run([sys.executable, str(root / 'tools/probe_tlou.py'), '--game', str(game), '--stage', str(stage)],
                   check=True, env=env, cwd=root, stdout=subprocess.DEVNULL)
    return root / 'analysis/tlou', stage


def cpp_stage(tool, work, game, args):
    out = work / 'stage-cpp'
    if out.exists():
        shutil.rmtree(out)
    subprocess.run([str(tool), '--game', str(game), '--out', str(out), '--intermediate', '--made', 'test'] + args,
                   check=True, stdout=subprocess.DEVNULL)
    return out


def same_file(a, b, name):
    x, y = (a / name).read_bytes(), (b / name).read_bytes()
    if x == y:
        check(True, f'{name}: identical ({len(x):,} bytes)')
        return
    first = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
    check(False, f'{name}: differs (python {len(x):,} bytes, C++ {len(y):,}; first difference at {first:#x})')


def compare_json(py_stage, cpp_stage_dir, red_zone):
    p = json.loads((py_stage / 'boot.json').read_text())
    c = json.loads((cpp_stage_dir / 'boot.json').read_text())
    check(p['args'] == c['args'], f"boot.json args: {' '.join(c['args'][1:])}" if p['args'] == c['args'] else
          f"boot.json args differ:\n  python {p['args']}\n  C++    {c['args']}")
    pe, ce = dict(p['env']), dict(c['env'])
    missing = sorted(set(pe) - set(ce))
    extra = sorted(set(ce) - set(pe))
    changed = sorted(k for k in set(pe) & set(ce) if pe[k] != ce[k])
    check(not missing and not extra and not changed,
          f'boot.json env: {len(ce)} variables' + (f' missing {missing} extra {extra} changed {changed}'
                                                    if missing or extra or changed else ''))
    check(p['files'] == c['files'], f"boot.json files: {c['files']}")
    check(p['game_version'] == c['game_version'] and p['has_update'] == c['has_update'],
          f"boot.json version {c['game_version']}, update {c['has_update']}")


# ---- the red-zone table ----

def parse_table(data):
    magic, size, sha, section_bytes = struct.unpack_from('<8sQ32sQ', data, 0)
    section = data[56:]
    magic2, code_offset, code_bytes, ngroups, group_bytes, version, crc = struct.unpack_from('<8sQIIIII', section, 0)
    stats = struct.unpack_from('<11I', section, 36)
    code = section[80:80 + code_bytes]
    pos = 80 + code_bytes
    groups = []
    for _ in range(ngroups):
        site, stub_at, stub_len, protected, npatches = struct.unpack_from('<QIIHH', section, pos)
        pos += 20
        patches = []
        for _ in range(npatches):
            offset, length = struct.unpack_from('<QH', section, pos)
            pos += 10
            patches.append((offset, section[pos:pos + length], section[pos + length:pos + 2 * length]))
            pos += 2 * length
        groups.append(dict(site=site, stub_at=stub_at, stub_len=stub_len, protected=protected, patches=patches))
    return dict(size=size, sha=sha, code_offset=code_offset, stats=stats, code=code, groups=groups, version=version)


def stub_text(code, code_offset, at, length):
    import iced_x86
    formatter = iced_x86.Formatter(iced_x86.FormatterSyntax.INTEL)
    formatter.rip_relative_addresses = False
    formatter.show_branch_size = False
    formatter.branch_leading_zeros = False
    out = []
    for ins in iced_x86.Decoder(64, code[at:at + length], ip=code_offset + at):
        text = formatter.format(ins)
        if text != 'int3':                # the padding between two stubs of one group (never run)
            out.append(text)
    return out


def patch_shape(patch, code_offset, stub_index_of):
    """A patch's replacement as (jump kind, target) list: stub targets as the group's stub number."""
    offset, original, new = patch
    shape, pos = [], 0
    while pos < len(new):
        b = new[pos]
        if b == 0xe9:
            rel, = struct.unpack_from('<i', new, pos + 1)
            target = offset + pos + 5 + rel
            shape.append(('near', stub_index_of(target) if target >= code_offset else target))
            pos += 5
        elif b == 0xeb:
            rel = struct.unpack_from('<b', new, pos + 1)[0]
            shape.append(('short', offset + pos + 2 + rel))
            pos += 2
        elif b == 0x90:
            shape.append(('nop',))
            pos += 1
        else:
            shape.append(('byte', b))
            pos += 1
    return (offset, original, shape)


def compare_red_zone(py_out, cpp_out):
    try:
        import iced_x86  # noqa: F401
    except ImportError:
        print('skip red-zone table: iced-x86 is not installed (pip install iced-x86)')
        return
    made = [(out / 'red-zone.bin').is_file() for out in (py_out, cpp_out)]
    check(made[0] == made[1], f'red-zone.bin made by Python: {made[0]}, by C++: {made[1]}')
    if not all(made):
        return
    p, c = parse_table((py_out / 'red-zone.bin').read_bytes()), parse_table((cpp_out / 'red-zone.bin').read_bytes())
    check(p['size'] == c['size'] and p['sha'] == c['sha'] and p['code_offset'] == c['code_offset'],
          f"red-zone.bin header: image {c['size']:,} bytes, stubs at {c['code_offset']:#x}")
    names = ('functions', 'red_zone_functions', 'conservative_functions', 'candidates', 'protected', 'groups',
             'short_relays', 'skipped_stack', 'skipped_control', 'skipped_isa', 'skipped_unrelocatable')
    check(p['stats'] == c['stats'], 'red-zone.bin stats: ' + ', '.join(f'{n}={v}' for n, v in zip(names, c['stats']))
          + ('' if p['stats'] == c['stats'] else '\n  python ' + str(dict(zip(names, p['stats'])))))
    check(len(p['groups']) == len(c['groups']), f"red-zone.bin groups: {len(c['groups'])}")
    for table in (p, c):
        starts = sorted((g['stub_at'], i) for i, g in enumerate(table['groups']))
        table['stub_index'] = lambda target, t=table, s=starts: next(
            (i for at, i in reversed(s) if t['code_offset'] + at <= target), None)
    differ = 0
    stubs_differ = 0
    for i, (gp, gc) in enumerate(zip(p['groups'], c['groups'])):
        sp = [patch_shape(x, p['code_offset'], p['stub_index']) for x in gp['patches']]
        sc = [patch_shape(x, c['code_offset'], c['stub_index']) for x in gc['patches']]
        if gp['site'] != gc['site'] or gp['protected'] != gc['protected'] or sp != sc:
            differ += 1
            if differ <= 5:
                print(f"  group {i}: python site {gp['site']:#x} {sp}\n           C++    site {gc['site']:#x} {sc}")
            continue
        tp = stub_text(p['code'], p['code_offset'], gp['stub_at'], gp['stub_len'])
        tc = stub_text(c['code'], c['code_offset'], gc['stub_at'], gc['stub_len'])
        if tp != tc:
            stubs_differ += 1
            if stubs_differ <= 5:
                print(f"  stub of group {i} (site {gc['site']:#x}):\n    python {tp}\n    C++    {tc}")
    check(differ == 0, f'red-zone.bin: every group at the same site with the same patches ({len(c["groups"])} groups)')
    check(stubs_differ == 0, 'red-zone.bin: every stub decodes to the same instructions')
    # The C++ table must also load: the loader's own checks (src/red_zone.c section_valid).
    check(c['version'] == 1 and all(g['stub_at'] + g['stub_len'] <= len(c['code']) for g in c['groups']),
          'red-zone.bin: stubs inside the code section')


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('tool', type=Path)
    a.add_argument('--work', type=Path, default=Path('/tmp/tlou-prep-test'))
    a.add_argument('--code', type=Path, help='shared object from tests/redzone_code.c (clang -shared)')
    args = a.parse_args()
    work = args.work.resolve()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    fixture = [sys.executable, str(Path(__file__).with_name('make_fixture.py')), str(work)]
    subprocess.run(fixture + (['--code', str(args.code)] if args.code else []), check=True, stdout=subprocess.DEVNULL)
    game = work / 'CUSA00552'
    try:
        import iced_x86  # noqa: F401
        red_zone = True
    except ImportError:
        red_zone = False

    cases = [
        ('defaults', {}, []),
        ('2560x1080, aim assist off', {'ini': 'output_res=2560x1080\naim_assist=0\n'}, ['--resolution', '2560x1080', '--aim-assist-off']),
        ('3840x2160', {'TLOU_RESOLUTION': '3840x2160'}, ['--resolution', '3840x2160']),
    ]
    for title, py_env, cpp_args in cases:
        print(f'== {title}')
        py_out, py_stage_dir = python_stage(work, game, dict(py_env))
        cpp = cpp_stage(args.tool, work, game, cpp_args + ([] if red_zone else ['--no-red-zone']))
        if title == 'defaults':
            # prepare.py on its own for boot.bin and eboot.elf (probe_tlou keeps them in analysis/tlou).
            for name in ('boot.bin', 'eboot.elf', 'boot-linked.bin', 'content.bin'):
                same_file(py_out, cpp, name)
        same_file(py_stage_dir, cpp, 'patches.bin')
        compare_json(py_stage_dir, cpp, red_zone)
        if red_zone and title == 'defaults':
            compare_red_zone(py_out, cpp)
    print()
    if failures:
        print(f'{len(failures)} check(s) failed')
        return 1
    print('All checks passed' + ('' if red_zone else ' (red-zone table not compared: iced-x86 missing)'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
