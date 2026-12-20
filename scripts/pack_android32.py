#!/usr/bin/env python3
"""AArch32 (32-bit ARM) prototype packer for the Android launcher.

This is the dedicated path for AArch32 programs (Mario 3D All-Stars program 3,
Super Mario Galaxy): it never calls patch_nso.py or the AArch64 checks. It
requires the profile's `arch 32` row and an AArch32 NPDM, translates every
module offline with dm/tools/arm32_xlate.c (ARM/Thumb interworking included),
and writes the ELF32 loader's artifacts beside pack.tsv:

  <module>.bin, .tr.bin, .tr.idx, .fixups.tsv   arm32_xlate outputs
  <module>.android.key                          sha256(original module) + " arch32"
  pack.tsv                                      format 1, target android, arch 32
  game.tsv                                      the profile it was made with

Ordinary scripts/pack_android.py keeps its strict check_aarch64 guard.
Usage: pack_android32.py <game folder | .nup file> --program N [--version N]
       [--out DIR] [--xlate PATH]
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'scripts'))
sys.path.insert(0, str(REPO / 'dm/games'))
sys.path.insert(0, str(REPO / 'dm/tools'))
import pack_dump
import game

FORMAT = 1


class Error(Exception):
    pass


def write_lf(path, text):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def commit():
    try:
        r = subprocess.run(['git', '-C', str(REPO), 'rev-parse', '--short=12', 'HEAD'], capture_output=True, text=True)
        s = r.stdout.strip()
        if r.returncode == 0 and s:
            d = subprocess.run(['git', '-C', str(REPO), 'status', '--porcelain'], capture_output=True, text=True).stdout.strip()
            return s + ('+dirty' if d else '')
    except OSError:
        pass
    return 'unknown'


def build_id(b):
    if len(b) < 0x60 or b[:4] != b'NSO0':
        raise Error('not an NSO0 module')
    return b[0x40:0x50].hex()


def check_aarch32(npdm_bytes, what):
    if len(npdm_bytes) < 0x14 or npdm_bytes[:4] != b'META':
        raise Error(f'{what}: not an NPDM')
    if struct.unpack_from('<I', npdm_bytes, 0xC)[0] & 1:
        raise Error(f'{what}: the program is AArch64; this packer is only for AArch32 programs (use scripts/pack_android.py)')
    if len(npdm_bytes) < 0x80:
        raise Error(f'{what}: NPDM is too short to read its program ID')
    off, size = struct.unpack_from('<II', npdm_bytes, 0x70)
    if off + 0x18 > len(npdm_bytes) or npdm_bytes[off:off + 4] != b'ACI0':
        raise Error(f'{what}: NPDM has no ACI0 section')
    return struct.unpack_from('<Q', npdm_bytes, off + 0x10)[0]


def main():
    ap = argparse.ArgumentParser(description='Pack an AArch32 (32-bit ARM) dump for the Android prototype host (no A64 rewriter).')
    ap.add_argument('game', type=Path, help='the game dump folder or .nup file')
    ap.add_argument('--program', type=int, default=0, help='program N (Galaxy is program 3 of Super Mario 3D All-Stars)')
    ap.add_argument('--version', type=int, help='the update version (default: newest)')
    ap.add_argument('--out', type=Path, help='pack folder (default: <title>-work/android-pack32)')
    ap.add_argument('--xlate', type=Path, help='arm32_xlate binary (default: dm/tools/arm32_xlate)')
    ap.add_argument('--probe', help='guest .text offset of main at which to log the registers, or several separated by commas (arm32_xlate --probe, host "dm.probe"); main only')
    a = ap.parse_args()
    folder = a.game.resolve()
    try:
        app, vers, _dlc = pack_dump.scan(folder)
        if a.program:
            found = pack_dump.program_dir(folder, a.program)
            if found is None:
                raise Error(f'{folder}: no program/{a.program} package with exefs/main.npdm')
            ver, vdir = found
            exe, romfs = vdir / 'exefs', vdir / 'romfs'
            conorig = pack_dump.version_part(folder, vers, max(vers, default=0), 'romfs')
            app = pack_dump.program_id(exe / 'main.npdm')
            if (app & 0xFF) != a.program:
                raise Error(f'{vdir}: program ID {app:016X} is not program {a.program}')
            app0 = app & ~0xFF
        else:
            ver = a.version if a.version is not None else max(vers, default=0)
            exe = pack_dump.version_part(folder, vers, ver, 'exefs')
            romfs = pack_dump.version_part(folder, vers, ver, 'romfs')
            conorig = None
            app0 = app
        if a.version is not None and not a.program:
            ver = a.version
        try:
            g = game.load(f'{app:016X}')
        except SystemExit as e:
            raise Error(f'no profile dm/games/{app:016X}') from e
        if g.get('arch', '') != '32':
            raise Error(f'{g.id}: archive profile not marked arch 32')
        npdm_path = exe / 'main.npdm'
        pid = check_aarch32(npdm_path.read_bytes(), str(npdm_path))
        if pid != app:
            raise Error(f'{npdm_path}: program ID {pid:016X}, expected {app:016X}')
        mods = g.words('modules')
        missing = [m for m in mods if not (exe / m).is_file()]
        if missing:
            raise Error(f'{exe}: missing modules: {", ".join(missing)}')
        out = (a.out or folder.parent / f'{app:016X}-work' / 'android-pack32').resolve()
        try:
            out.relative_to(REPO)
            raise Error(f'{out} is inside the repository: packs never go there')
        except ValueError:
            pass
        out.mkdir(parents=True, exist_ok=True)
        xlate_src = REPO / 'dm/tools/arm32_xlate.c'
        xlate = (a.xlate or REPO / 'dm/tools/arm32_xlate').resolve()
        if not xlate.is_file():
            raise Error(f'{xlate} is missing: build it with: clang -O2 -I dm/host dm/tools/arm32_xlate.c -o dm/tools/arm32_xlate')
        thumb = REPO / 'dm/tools/arm32_thumb.py'
        if not thumb.is_file():
            raise Error(f'{thumb} is missing')
        tmp_root = Path(tempfile.mkdtemp(prefix='.a32-src-', dir=str(out.parent)))
        try:
            ids = {}
            for m in mods:
                src = exe / m
                raw = src.read_bytes()
                ids[m] = build_id(raw)
                inp = tmp_root / m
                inp.write_bytes(raw)
                for suffix in ('.bin', '.tr.bin', '.tr.idx', '.fixups.tsv'):
                    (out / (m + suffix)).unlink(missing_ok=True)
                cmd = [sys.executable, str(thumb), str(xlate), str(inp), str(out / m)]
                if a.probe and m == 'main':
                    # A one-instruction execution probe (translator --probe): logs the guest registers at that site. The offset
                    # names a site in main, so it is not applied to the other modules, whose .text differs.
                    cmd += ['--probe', a.probe]
                print(f'arm32: {m} ({len(raw)} bytes, build {ids[m]})', flush=True)
                r = subprocess.run(cmd, capture_output=True, text=True)
                if r.returncode != 0:
                    sys.stderr.write(r.stdout)
                    sys.stderr.write(r.stderr)
                    raise Error(f'arm32_xlate failed for {m} (exit {r.returncode})')
                need = [out / (m + s) for s in ('.bin', '.tr.bin', '.tr.idx', '.fixups.tsv')]
                lost = [p.name for p in need if not p.is_file()]
                if lost:
                    raise Error(f'arm32_xlate produced no {", ".join(lost)}')
                # The key binds the pack's code to the original module bytes (PackCheck.code in the launcher).
                key = hashlib.sha256(raw).hexdigest() + ' arch32'
                write_lf(out / f'{m}.android.key', key + '\n')
            shutil.copyfile(g.dir / 'game.tsv', out / 'game.tsv')
            top = folder.parent if pack_dump.nup.is_nup(folder) else folder
            def rel(p):
                try:
                    return p.relative_to(top).as_posix()
                except ValueError:
                    return str(p)
            rows = [('format', str(FORMAT)), ('target', 'android'), ('arch', '32'),
                    ('title_id', f'{app:016X}'), ('name', g.get('name', '')), ('version', str(ver)),
                    ('modules', ' '.join(mods)), *[('build', f'{m}={ids[m]}') for m in mods],
                    ('romfs', rel(romfs))]
            if a.program:
                rows += [('program', str(a.program)), ('application', f'{app0:016X}'),
                         ('romfs_program', f'0\t{rel(conorig)}'), ('romfs_program', f'{a.program}\t{rel(romfs)}')]
            rows += [('packer', commit())]
            tmp = out / 'pack.tsv.partial'
            write_lf(tmp, ''.join(f'{k}\t{v}\n' for k, v in rows))
            os.replace(tmp, out / 'pack.tsv')
        finally:
            shutil.rmtree(tmp_root, ignore_errors=True)
        print(f'done: {out} (AArch32 prototype pack; modules {" ".join(mods)})')
    except (Error, pack_dump.Error) as e:
        sys.exit(f'[RED] {e}')


if __name__ == '__main__':
    main()
