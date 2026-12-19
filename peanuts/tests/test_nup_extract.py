#!/usr/bin/env python3
"""peanuts/scripts/nup-extract.py: a dump folder packed into a .nup by dm/tools/nup_pack.py (a second, clean-room writer) comes back file for file in the
layout scripts/pack_dump.py reads (base/, updates/<version>/, dlc/<title ID>/<version>/), with program 0's html/ beside exefs/ and romfs/ and program 2's
under base/program/2/ and updates/<version>/program/2/; --exefs-only leaves the RomFS and html out; --heads keeps the code modules and the NRO files whole
and every other RomFS file as a file of its real size with its first 32 bytes (what the survey reads of a game whose dump does not fit on the disk) and
leaves html out; a folder with files is refused"""
import contextlib, importlib.util, io, subprocess, sys, tempfile, unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / 'peanuts' / 'scripts' / 'nup-extract.py'
PACK = REPO / 'dm' / 'tools' / 'nup_pack.py'

spec = importlib.util.spec_from_file_location('nup_extract', SCRIPT)
ne = importlib.util.module_from_spec(spec); spec.loader.exec_module(ne)

TITLE, DLC = '0100000000AB0000', '0100000000AB1001'
FILES = {   # a dump in the flattened layout: two versions, two programs and one add-on
    'base/exefs/main': b'NSO0 base main',
    'base/exefs/main.npdm': b'META base',
    'base/romfs/data/a.bin': b'a' * 5000,
    'base/romfs/data/sub/b.txt': b'hello',
    'base/romfs/.nro/Game.nro': b'NRO0' * 50,   # a module the game loads, in a folder that is itself named .nro
    'base/html/html1/html-document/launcher_pause_menu.htdocs/index.html': b'base program 0 page',
    'base/html/html2/html-document/other/index.txt': b'base program 0 second page',
    'updates/65536/exefs/main': b'NSO0 update main',
    'updates/65536/exefs/main.npdm': b'META update',
    'updates/65536/romfs/data/a.bin': b'b' * 5000,
    'updates/65536/html/html1/html-document/launcher_pause_menu.htdocs/index.html': b'update program 0 page',
    'base/program/2/exefs/main': b'NSO0 program 2 base',
    'base/program/2/exefs/main.npdm': b'META program 2 base',
    'base/program/2/romfs/p2.bin': b'program 2 base romfs',
    'base/program/2/html/html1/html-document/sunshine.htdocs/index.html': b'program 2 base page',
    'updates/65536/program/2/exefs/main': b'NSO0 program 2 update',
    'updates/65536/program/2/exefs/main.npdm': b'META program 2 update',
    'updates/65536/program/2/romfs/p2.bin': b'program 2 update romfs',
    'updates/65536/program/2/html/html1/html-document/sunshine.htdocs/index.html': b'program 2 update page',
    f'dlc/{DLC}/0/romfs/extra.bin': b'dlc',
}


def tree(root):
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in sorted(Path(root).rglob('*')) if p.is_file()}


class Extract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        t = Path(cls.tmp.name)
        dump = t / 'dump'
        for rel, data in FILES.items():
            (dump / rel).parent.mkdir(parents=True, exist_ok=True); (dump / rel).write_bytes(data)
        cls.nup = t / f'Test [{TITLE}][v65536].nup'
        r = subprocess.run([sys.executable, str(PACK), str(dump), str(cls.nup), '--raw'], capture_output=True, text=True)
        if r.returncode: raise unittest.SkipTest(f'nup_pack.py could not write the fixture: {(r.stderr or r.stdout).strip()[-300:]}')

    @classmethod
    def tearDownClass(cls): cls.tmp.cleanup()

    def run_main(self, *args):
        with contextlib.redirect_stdout(io.StringIO()): ne.main([str(a) for a in args])

    def test_round_trip(self):
        out = Path(self.tmp.name) / 'out-all'
        self.run_main(self.nup, out)
        self.assertEqual(tree(out), FILES)
        self.assertFalse(out.with_name(out.name + '.tmp').exists())

    def test_exefs_only(self):
        out = Path(self.tmp.name) / 'out-exefs'
        self.run_main(self.nup, out, '--exefs-only')
        self.assertEqual(tree(out), {k: v for k, v in FILES.items() if '/exefs/' in k})

    def test_heads(self):
        out = Path(self.tmp.name) / 'out-heads'
        self.run_main(self.nup, out, '--heads')
        got = tree(out)
        want = {k: v for k, v in FILES.items() if '/html/' not in k}   # --heads leaves the html trees out
        self.assertEqual(sorted(got), sorted(want))   # every other file is there
        for rel, data in want.items():
            if '/exefs/' in rel or rel.endswith('.nro'): self.assertEqual(got[rel], data, rel)   # whole
            else: self.assertEqual(got[rel], data[:32] + bytes(max(0, len(data) - 32)), rel)   # its size, its first 32 bytes, zeros after them
        self.assertEqual(got['base/romfs/data/sub/b.txt'], b'hello')   # a file shorter than 32 bytes is whole
        with self.assertRaises(SystemExit): self.run_main(self.nup, Path(self.tmp.name) / 'out-both', '--heads', '--exefs-only')

    def test_refuses_a_folder_with_files(self):
        out = Path(self.tmp.name) / 'out-busy'
        out.mkdir(); (out / 'keep.txt').write_bytes(b'mine')
        with self.assertRaises(SystemExit) as e: self.run_main(self.nup, out)
        self.assertIn('[RED]', str(e.exception))
        self.assertEqual(tree(out), {'keep.txt': b'mine'})


if __name__ == '__main__':
    unittest.main()
