#!/usr/bin/env python3
# A game's dump folder (its files already extracted, made from your own console) → the layout build_ipa_from_nsp.py builds from. build_ipa_from_nsp.py calls this for its
# dump folder, and goes on with its other steps; run on its own, this script does only this step.
# The dump folder holds the console's packages, one folder for each content meta record (the console's layout; scripts/dump_layout.py puts a dump in it):
#   base/program/<index>/{exefs,romfs,control,meta}/   the application (exefs: main, main.npdm, sdk, rtld, subsdk*); each content at its program index
#   updates/<version>/program/<index>/...               its updates (patches); <version> is the title version in decimal, 458752 = 0x70000
#   dlc/<DLC title ID>/<version>/base/program/<index>/romfs/                     add-ons (the DLC title ID in hex)
#   dlc/<DLC title ID>/<version>/updates/<patch version>/program/<index>/romfs/  their data patches: the newest one's RomFS, the patched tree, is used (dlc_romfs)
# Program 0 is the game (package_root); a Switch 2 Edition's program/1 is another program, found by program_dir. base/romfs may be left out when an update has its romfs: that
# one is the whole tree. The flattened layout is read too: base/exefs/, base/romfs/, updates/<version>/{exefs,romfs}/ (program 0's folders in the version folder)
# and dlc/<DLC title ID>/<version>/romfs/ (the add-on's RomFS with its patch applied); NSP-Box and nxnative take only that one.
# An update's RomFS in such a dump is the patched RomFS (base + the update's BKTR patch, the tree the game sees), not a patch: it is packed on its own, never laid over the base
# (Donkey Kong Bananza 458752 drops 42 base files, among them the Product.100 tables its Product.200 ones replace).
# Writes, under the build folder (<dump folder>/<title ID>_build unless --work-dir names another):
#   extract/v<version>/ExeFS/   the newest version's code modules (APFS clones, or copies on another volume)
#   extract/v<version>/RomFS.img   its RomFS as one image (dm/tools/romfs_image.py: the host's DM_ROMFS, the IPA's romfs.img)
#   aoc/<index>.img   each DLC's RomFS (index = DLC title ID − base title ID − 0x1000), the host's DM_AOC_DIR
# A dump in the console's layout has its control data (control/ with control.nacp and the icons; the launcher shows them, Nacp.java), which is not packed here.
# A NUP file (one file holding base, updates and add-ons, peanuts-docs/development/android/NUP.md) stands for such a folder: its base, update/<version> and addon/<title ID> packages are
# read in place (dm/tools/nup.py through romfs.py) as base/, updates/<version>/ and dlc/<title ID>/<n>/ are, and the build folder goes beside it.
# The title ID is the program ID in main.npdm. A repeat run keeps code modules that are the same and an image whose source tree, packer and image are unchanged (romfs_image.py --reuse).
# Usage: pack_dump.py <dump folder | .nup file> [--version N] [--work-dir DIR]   (exit 1 on error)
import argparse, filecmp, os, re, shutil, struct, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'dm/tools'))
import cnmt, nup, romfs, romfs_image

TITLE_NUMBER = 0x00FF_FFFF_FFFF_FFFF   # a title ID without its platform byte (01 Switch, 04 Switch 2)

def dlc_index(tid, app):
    """An add-on's index (its DM_AOC_DIR name) for the game whose program ID is app: related without the platform byte (a Switch 2 Edition's add-on keeps the
    application's 01…, its program 1 is 04…) and to the application, the program index (app's low byte) left out"""
    return (tid & TITLE_NUMBER) - (app & TITLE_NUMBER & ~0xFF) - 0x1000


class Error(Exception): pass


def program_id(npdm):   # the ACI0 program ID of main.npdm
    d = npdm.read_bytes()
    if d[:4] != b'META': raise Error(f'{npdm}: not an NPDM')
    off, size = struct.unpack_from('<II', d, 0x70)
    if d[off:off + 4] != b'ACI0' or size < 0x18: raise Error(f'{npdm}: no ACI0 section')
    return struct.unpack_from('<Q', d, off + 0x10)[0]


def in_nup(p): return nup.split(p) is not None   # a path inside a NUP file (romfs.Path), read through romfs.py


# PEANUTS begin: direct NSP/XCI dump folder (nsp-direct.tsv beside extracted exefs/; zero RomFS copy)
def is_direct(folder):
    return isinstance(folder, Path) and (folder / 'nsp-direct.tsv').is_file()


def _direct_manifest(folder):
    pdir = str(Path(__file__).resolve().parents[1] / 'dm/peanuts')
    if pdir not in sys.path: sys.path.insert(0, pdir)
    import nsp_romfs
    return nsp_romfs.parse_manifest(folder / 'nsp-direct.tsv')
# PEANUTS end


def clone(src, dst):   # an APFS clone on the same volume, else a copy (Windows has no cp); a file of a NUP package is written out
    if in_nup(src): dst.write_bytes(src.read_bytes()); return
    try: cloned = os.name != 'nt' and subprocess.run(['cp', '-c', src, dst], capture_output=True).returncode == 0
    except OSError: cloned = False
    if not cloned: shutil.copy2(src, dst)


def same(f, d): return d.is_file() and (f.read_bytes() == d.read_bytes() if in_nup(f) else filecmp.cmp(f, d, shallow=False))


def exefs(src, dst):
    files = sorted(f for f in src.iterdir() if f.is_file() and not f.name.startswith('.'))
    if dst.is_dir() and {f.name for f in files} == {f.name for f in dst.iterdir()} and all(same(f, dst / f.name) for f in files): return
    tmp = dst.with_name(dst.name + '.partial')
    shutil.rmtree(tmp, ignore_errors=True); tmp.mkdir(parents=True)
    for f in files: clone(f, tmp / f.name)
    shutil.rmtree(dst, ignore_errors=True); os.replace(tmp, dst)


def pack(src, img, say=print):
    img.parent.mkdir(parents=True, exist_ok=True)
    say(f'packing {src} → {img}')
    try: n = romfs_image.pack(src, img, reuse=True)
    except RuntimeError as e: raise Error(f'{src}: {e}') from e   # the files changed while packing
    say(f'  {n:,} entries, {img.stat().st_size / 2**30:.2f} GB')


def package_root(v):
    """A version folder's package (base/ or updates/<version>/ of a folder dump), the folder that holds its exefs/ and romfs/: the version folder itself, or in
    OunceCake's layout program/0/ in it (each content at program/<index>/, with program/ below that when a data content shares the index). Program 0 is the
    application's own program; a Switch 2 Edition's program 1 (program/1/) is another program, which no profile of the program-0 title runs"""
    for r in (v, v / 'program/0', v / 'program/0/program'):
        if (r / 'exefs').is_dir() or (r / 'romfs').is_dir(): return r
    return v


def base_dir(dump): return package_root(dump / 'base')   # a folder dump's base package


def program_dir(dump, n):
    """Program n > 0 of a folder dump (a Switch 2 Edition's program 1: Super Mario Bros. Wonder's 040015100B514001 beside 010015100B514000): (its version, its
    package: the folder with exefs/ and romfs/) of the newest version that has its exefs/main.npdm (an update's, else the base's), or None. Where the dump tools
    keep it (github.com/a55uka/nup discover.py): program/<n>/ in the version folder in the console's layout (program/<n>/program/ when a data content shares the
    index), program<n>/ beside the version's own exefs/ and romfs/ in the flattened one (leading zeros allowed; scripts/dump_layout.py), and Yoink's switch2/base/
    and switch2/updates/<version>/ (program 1, flattened); a one-version folder's own program<n>/ is the base's. PEANUTS: in a NUP file, its program/<n>/ packages
    (android/NUP.md, Programs: base and update packages of title ID + n), the newest that has exefs/main.npdm"""
    if nup.is_nup(dump):
        n_ = nup.open_nup(dump)
        found = [(p.version if p.kind == nup.UPDATE else 0, romfs.Path(f'{n_.path}:{p.selector}')) for p in n_.packages if p.kind in (nup.BASE, nup.UPDATE) and p.program == n]
        found = [(ver, r) for ver, r in found if (r / 'exefs/main.npdm').is_file()]
        return max(found, key=lambda t: t[0]) if found else None
    def numbered(p): return sorted(((int(c.name), c) for c in p.iterdir() if c.is_dir() and c.name.isdigit()), key=lambda t: t[0]) if p.is_dir() else []
    def flat(v): return sorted(c for c in v.iterdir() if c.is_dir() and re.fullmatch(r'program0*([1-9]\d*)', c.name) and int(c.name[7:]) == n) if v.is_dir() else []
    found = [(ver, r) for ver, v in numbered(dump / 'updates') + [(0, dump / 'base'), (0, dump)]
             for r in [v / f'program/{n}', v / f'program/{n}/program', *flat(v)]]
    if n == 1: found += numbered(dump / 'switch2/updates') + [(0, dump / 'switch2/base')]
    found = [(ver, r) for ver, r in found if (r / 'exefs/main.npdm').is_file()]
    return max(found, key=lambda t: t[0]) if found else None


def updates(dump):   # {version: its package} of updates/<version>/
    return {int(p.name): package_root(p) for p in (dump / 'updates').iterdir() if p.is_dir() and p.name.isdigit()} if (dump / 'updates').is_dir() else {}


def is_dump(folder):   # whether a folder has the layout above: a main.npdm in base/exefs or an update's exefs (an update-only dump carries the whole game), and a RomFS
    # in base/ or in an update (whose RomFS is the whole patched tree, so a dump that keeps only the update's, as on a phone with little room, is complete for that update;
    # packing the base version itself then fails on its missing romfs)
    ups, base = updates(folder).values(), base_dir(folder)
    return ((base / 'exefs/main.npdm').is_file() or any((v / 'exefs/main.npdm').is_file() for v in ups)) \
        and (is_direct(folder) or (base / 'romfs').is_dir() or any((v / 'romfs').is_dir() for v in ups))   # PEANUTS: or nsp-direct.tsv (direct NSP/XCI RomFS)


def main_npdm(folder):   # the dump's main.npdm the title ID is read from: the base's, else the newest update's that has one (an update's NPDM carries the base's program ID)
    base = base_dir(folder) / 'exefs/main.npdm'
    if base.is_file(): return base
    ups = [v for _, v in sorted(updates(folder).items()) if (v / 'exefs/main.npdm').is_file()]
    return ups[-1] / 'exefs/main.npdm' if ups else base


def nup_scan(path):
    """scan() of a NUP file: its packages as romfs.Path folders named as peanuts-docs/development/android/NUP.md names them (`<file>.nup:update/<version>`, `<file>.nup:addon/<tid>/romfs`)"""
    try: n = nup.open_nup(path)
    except nup.Error as e: raise Error(str(e)) from None
    pkg = lambda p, sub='': romfs.Path(f'{n.path}:{p.selector}{sub}')
    base = [p for p in n.packages if p.kind == nup.BASE and not p.program]   # PEANUTS: program 0's (another program's are program_dir's)
    # the title ID: the base's main.npdm, else the newest update's (a NUP file with only an update package that carries the whole game)
    code = [p for p in base + sorted((p for p in n.packages if p.kind == nup.UPDATE and not p.program), key=lambda p: -p.version) if p.exefs != nup.NONE and (pkg(p) / 'exefs/main.npdm').is_file()]
    if not code: raise Error(f'{path}: no package with exefs/main.npdm (neither the base nor an update)')
    app = program_id(pkg(code[0]) / 'exefs/main.npdm')
    # a NUP file's own program is its lowest (Package.program): program 0's package is the game, or a .nup of one program alone (nximport_cli nup
    # --program n, Hotline Miami Collection's games) reads as that game: its main.npdm carries the program ID (the application's with n in its low byte), as a dump folder's program n does
    if app & 0xF00: raise Error(f'{path}: base program ID {app:016X} is not a base title ID')
    app0 = app & ~0xFF   # PEANUTS: the application: its add-ons' title IDs are the application's
    vers = {p.version: pkg(p) for p in n.packages if p.kind == nup.UPDATE and not p.program}   # PEANUTS: program 0's (another program's are program_dir's)
    if not any(p.romfs != nup.NONE for p in n.packages if p.kind in (nup.BASE, nup.UPDATE)): raise Error(f'{path}: no RomFS in the base or an update')
    dlc = {}
    for p in n.packages:
        if p.kind != nup.ADDON: continue
        if not 0 < (index := dlc_index(p.title_id, app)) <= 2000: raise Error(f'{path}: add-on {p.title_id:016X} is not a DLC of {app:016X}')
        if p.romfs == nup.NONE: raise Error(f'{path}: add-on {p.title_id:016X} has no RomFS')
        dlc[app0 + 0x1000 + index] = pkg(p, '/romfs')   # PEANUTS: app0, the application's (program N's add-ons are the application's)
    if str(n.path).endswith('.nsp'):   # NSP Box writes each DLC, and each version of the game, as an NSP of its own: the ones beside the game's that are of it (found by their content, whatever they are called)
        for f in sorted(Path(n.path).parent.glob('*.nsp')):
            if str(f) == n.path: continue
            try: m = nup.open_nup(f)
            except (nup.Error, OSError): continue
            for p in m.packages:
                if p.kind == nup.ADDON and 0 < (index := dlc_index(p.title_id, app)) <= 2000 and p.romfs != nup.NONE:
                    dlc.setdefault(app0 + 0x1000 + index, romfs.Path(f'{m.path}:{p.selector}/romfs'))   # PEANUTS: app0
                elif p.kind == nup.UPDATE and p.title_id == app and p.exefs != nup.NONE and p.romfs != nup.NONE:   # another version of the game, a snapshot of its own
                    vers.setdefault(p.version, romfs.Path(f'{m.path}:{p.selector}'))
    return app, vers, dlc


def version_dir(dump, vers, ver):   # the folder of a version scan() found: updates/<version>/ (its entry), or the base's
    return vers[ver] if ver else romfs.Path(f'{nup.open_nup(dump).path}:base') if nup.is_nup(dump) else base_dir(dump)


def html_dir(dump, vers, ver, program=0):
    """The selected package's exact html/ tree for a folder dump or a .nup file (path-backed or DM_NUP_FD descriptor-backed), or None when that
    package has no html/ tree. It inspects the selected package folder's html/ (vdir / 'html') or the .nup package root directly: it never goes
    through version_part(), which falls back from an update to the base part. A missing HtmlDocument tree is a supported absence."""
    if nup.is_nup(dump):
        try: n = nup.open_nup(dump)
        except (OSError, nup.Error): return None
        if program:
            sel = f'program/{program}/base' if ver == 0 else f'program/{program}/update/{ver}'
        else:
            sel = 'base' if ver == 0 else f'update/{ver}'
        try: p = n.select(sel)
        except nup.Error: return None
        try:
            k = n.find('html', ('pkg', p.index))
        except (OSError, FileNotFoundError): return None
        if not n.is_dir(k): return None
        return romfs.Path(f'{n.path}:{p.selector}/html')
    if program:
        # program n > 0: the exact program package of this version (no fallback to another version or program)
        if ver == 0:
            roots = [dump / 'base', dump]
        else:
            roots = [dump / 'updates' / str(ver)]
        def flat(v):
            return sorted(c for c in v.iterdir() if c.is_dir() and re.fullmatch(r'program0*([1-9]\d*)', c.name) and int(c.name[7:]) == program) if v.is_dir() else []
        for v in roots:
            for r in [v / f'program/{program}', v / f'program/{program}/program', *flat(v)]:
                if (r / 'exefs').is_dir() or (r / 'romfs').is_dir():
                    d = r / 'html'
                    return d if d.is_dir() else None
        return None
    vdir = version_dir(dump, vers, ver)
    d = vdir / 'html'
    try: return d if d.is_dir() else None
    except OSError: return None


def version_part(dump, vers, ver, part):   # a version's exefs or romfs: its own when it has one (exefs with main, romfs with files), else the base's (an update overrides
    # the base part by part: the Android launcher's DumpLayout reads dumps the same way)
    if part == 'romfs' and is_direct(dump): return romfs.Path(f'{dump / "nsp-direct.tsv"}:romfs')   # PEANUTS: direct NSP/XCI RomFS
    own = version_dir(dump, vers, ver) / part
    try: has = (own / 'main').is_file() if part == 'exefs' else own.is_dir() and any(True for _ in own.iterdir())
    except (OSError, nup.Error): has = False
    if has or not ver: return own
    base = version_dir(dump, vers, 0) / part
    try: return base if base.is_dir() else own
    except (OSError, nup.Error): return own


def scan(dump):
    """What a dump folder (or a NUP file) holds: (title ID, {update version: its folder}, {DLC title ID: its RomFS folder})"""
    if nup.is_nup(dump): return nup_scan(dump)
    if not is_dump(dump): raise Error(f'{dump}: no base/exefs/main.npdm (or an update\'s exefs/main.npdm) and base/romfs (or an update\'s romfs), '
                                      'in the console\'s layout base/program/0/ and updates/<version>/program/0/ or in the flattened one')
    # A program ID is the application's ID plus the program's index in its low byte: 0 for the game, 1 for a Switch 2 Edition's program 1 (040015100B514001 of
    # Super Mario Bros. Wonder), which gets a profile of its own under that ID. Add-ons belong to the application: they are related to its ID, the index left out
    app = program_id(main_npdm(dump))
    if app & 0xF00: raise Error(f'{dump}: base program ID {app:016X} is not a base title ID')
    vers = updates(dump)
    dlc, patches = {}, {}
    # add-ons under dlc/ or addons/ (the dump tools' names, as github.com/a55uka/nup discover.py reads them); Yoink files an add-on's data patch as a folder of
    # its own, dlc/<data patch ID>/<version>/ (flattened): its RomFS, the patched tree, then stands for the add-on's
    for d in sorted(p for r in ('dlc', 'addons') if (dump / r).is_dir() for p in (dump / r).iterdir() if p.is_dir()):
        try: tid = int(d.name, 16)
        except ValueError: raise Error(f'{d}: not a DLC title ID') from None
        if (addon := data_patch_of(d, tid)) is not None:
            if not 0 < (index := dlc_index(addon, app)) <= 2000: raise Error(f'{d}: data patch {tid:016X} of {addon:016X}, which is not a DLC of {app:016X}')
            patches[(app & ~0xFF) + 0x1000 + index] = dlc_romfs(d)
            continue
        if not 0 < (index := dlc_index(tid, app)) <= 2000: raise Error(f'{d}: {tid:016X} is not a DLC of {app:016X}')
        dlc[(app & ~0xFF) + 0x1000 + index] = dlc_romfs(d)   # named in the game's range, as nup_scan names them
    dlc.update(patches)
    # PEANUTS begin: add-on content from nsp-direct.tsv (direct NSP/XCI RomFS)
    if is_direct(dump):
        for idx, (tid, _) in sorted(_direct_manifest(dump).aoc.items()):
            if 0 < idx <= 2000:
                dlc.setdefault((app & ~0xFF) + 0x1000 + idx, romfs.Path(f'{dump / "nsp-direct.tsv"}:aoc/{idx}'))
    # PEANUTS end
    return app, vers, dlc


def data_patch_of(d, tid):
    """The add-on a flattened DLC folder (dlc/<ID>/[<version>/]) is the data patch of, or None for an add-on: its content meta record's type and DataId in
    meta/ when it has one, else the ID's 0x800 bit (a data patch's ID is its add-on's + 0x800, as an update's is its program's), as nup's discover.py decides"""
    if any((v / 'base').is_dir() or (v / 'updates').is_dir() for v in [d, *(p for p in d.iterdir() if p.is_dir())]): return None   # the console's layout: dlc_romfs
    try: recs = [cnmt.read(f) for v in [d, *sorted(p for p in d.iterdir() if p.is_dir())] for f in sorted((v / 'meta').glob('*.cnmt'))]
    except cnmt.Error as e: raise Error(str(e)) from None
    if patch := [r for r in recs if r.type == cnmt.DATA_PATCH]: return patch[0].data_id or tid - 0x800
    if any(r.type == cnmt.ADDON for r in recs) or not tid & 0x800: return None
    return tid - 0x800


def dlc_romfs(d):
    """A DLC folder's RomFS (dlc/<DLC title ID>/). The console's layout (scripts/dump_layout.py): <version>/base/program/<index>/romfs, the add-on of that version
    (data/ or program/ below the index when a program and a data content share it), and <version>/updates/<patch version>/program/<index>/romfs, its data patches.
    The newest data patch's RomFS is used, else the base's: a data patch's RomFS in a dump is the patched tree (the add-on with the patch applied, the storage the
    game mounts), like a game update's, so it is used on its own. The flattened layout: <version>/romfs (or romfs), the add-on's RomFS as it is. The console keeps
    one version of an add-on installed; of several numbered version folders the highest is taken. The content meta records in the packages' meta/ folders
    (dm/tools/cnmt.py), when the dump has them, are checked: the add-on's is this add-on, and each data patch's names it (DataId) and is the one the add-on names
    (DataPatchId); a folder of another package stops the scan instead of being packed as this add-on"""
    tid = int(d.name, 16)
    def recs(v, typ):
        try: return [r for r in cnmt.records(v) if r.type == typ]
        except cnmt.Error as e: raise Error(str(e)) from None
    def checked(n):   # an add-on version folder in the console's layout, its records checked
        addon = recs(n / 'base', cnmt.ADDON)
        if wrong := [r for r in addon if r.id != tid]: raise Error(f'{n / "base"}: its content meta record is of add-on {wrong[0].id:016X}, the folder is {tid:016X}')
        want = next((r.data_patch_id for r in addon if r.data_patch_id), None)
        for u in (n / 'updates').iterdir() if (n / 'updates').is_dir() else []:
            for r in recs(u, cnmt.DATA_PATCH):
                if r.data_id != tid or (want is not None and r.id != want):
                    raise Error(f'{u}: its content meta record is data patch {r.id:016X} of add-on {r.data_id:016X}; this is add-on {tid:016X}'
                                + (f', whose data patch is {want:016X}' if want is not None else ''))
    def found(roms):
        if len(roms) != 1: raise Error(f'{d}: expected one RomFS folder (<version>/base/program/<index>/romfs and its updates/<version>/, or <version>/romfs), found {len(roms)}'
                                       + ''.join(f'\n  {r}' for r in roms))
        return roms[0]
    def package(v):   # one content package's RomFS folders: program/<index>/romfs, or program/<index>/data/romfs when the index also has a program
        return sorted(v.glob('program/*/romfs')) + sorted(v.glob('program/*/data/romfs'))
    def version(n):   # one add-on version folder's RomFS folders: its own romfs/ (flattened), else its newest data patch's, else its base's
        if (n / 'romfs').is_dir(): return [n / 'romfs']
        checked(n)
        ups = sorted(((int(u.name), u) for u in (n / 'updates').iterdir() if u.is_dir() and u.name.isdigit()), reverse=True) if (n / 'updates').is_dir() else []
        return next((r for r in (package(v) for _, v in ups + [(0, n / 'base')]) if r), [])
    vers = [(n, r) for n in sorted(p for p in d.iterdir() if p.is_dir() and p.name != 'romfs') if (r := version(n))]
    if len(vers) > 1 and all(n.name.isdigit() for n, _ in vers): vers = [max(vers, key=lambda t: int(t[0].name))]
    if not vers: return found([d / 'romfs'] if (d / 'romfs').is_dir() else [])
    return found([r for _, rs in vers for r in rs])


def dlc_required_version(rom):
    """The game version an add-on's RomFS needs: RequiredApplicationVersion of the content meta record beside it (a data patch's, else the add-on's: the package
    the RomFS came from), 0 when there is none (the flattened layout, a NUP file). On the console an add-on below it is not used"""
    if in_nup(rom) or 'nsp-direct.tsv:' in str(rom): return 0   # PEANUTS: direct NSP/XCI add-on has no extracted meta/ folder
    metas = [m for m in (rom.parent / 'meta', rom.parent.parent / 'meta') if m.is_dir()][:1]
    try: return max((cnmt.read(f).required_version for m in metas for f in sorted(m.glob('*.cnmt'))), default=0)
    except cnmt.Error as e: raise Error(str(e)) from None


def pack_version(src, app, out, say=print):   # one version's folder (base/ or updates/<version>/) → out/ExeFS and out/RomFS.img
    if not (src / 'exefs/main').is_file() or not (src / 'exefs/main.npdm').is_file() or not (src / 'romfs').is_dir(): raise Error(f'{src}: no exefs/main, exefs/main.npdm and romfs')
    if (pid := program_id(src / 'exefs/main.npdm')) != app: raise Error(f'{src}: program ID {pid:016X}, the base is {app:016X}')
    exefs(src / 'exefs', out / 'ExeFS')
    pack(src / 'romfs', out / 'RomFS.img', say)


def pack_dlc(app, dlc, aoc, say=print):   # {DLC title ID: its RomFS folder} → aoc/<index>.img; images of DLC no longer in the folder go
    want = {f'{dlc_index(tid, app)}.img': roms for tid, roms in dlc.items()}
    if aoc.is_dir():
        for f in aoc.iterdir():
            if f.name.removesuffix('.inputs.json') not in want: f.unlink()
    for name, roms in want.items(): pack(roms, aoc / name, say)


def main():
    ap = argparse.ArgumentParser(description='Pack a dumped game (base/, updates/<version>/, dlc/) into the extraction layout of build_ipa_from_nsp.py')
    ap.add_argument('dump', type=Path, help='the dump folder (holds base/exefs, and base/romfs or an update\'s romfs), or a .nup file')
    ap.add_argument('--version', type=int, help='the update version to pack (default: the newest in updates/; 0 = the base game)')
    ap.add_argument('--work-dir', type=Path, help='the build folder (default: <dump>/<title ID>_build)')
    a = ap.parse_args()
    dump = a.dump.resolve()
    try:
        app, vers, dlc = scan(dump)
        ver = a.version if a.version is not None else max(vers, default=0)
        if ver and ver not in vers: raise Error(f'no updates/{ver} (have: {", ".join(map(str, sorted(vers))) or "none"})')
        src = version_dir(dump, vers, ver)
        work = (a.work_dir or (dump.parent if nup.is_nup(dump) else dump) / f'{app:016X}_build').resolve()
        out = work / 'extract' / f'v{ver}'
        print(f'{app:016X} version {ver}: {src}', flush=True)
        say = lambda s: print(s, flush=True)
        pack_version(src, app, out, say)
        pack_dlc(app, dlc, work / 'aoc', say)
    except Error as e: sys.exit(f'[RED] {e}')
    print(f'done: {out}' + (f', {len(dlc)} DLC in {work / "aoc"}' if dlc else ''))


if __name__ == '__main__':
    main()
