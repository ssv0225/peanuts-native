"""dm/tools/nup.py, the NUP reader (peanuts-docs/development/android/NUP.md), against files written by the clean-room writer dm/tools/nup_pack.py: raw, zstd, empty and shared (dedup) files,
the package selectors and paths after them, romfs.py's views of a package (read, seek, mmap), damaged files refused (SPEC §6.1), and the tools that take a game folder
(pack_dump.py, pack_android.py, romfs_image.py) giving the same result from the folder and from the .nup of it. No game files needed."""
import hashlib
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(REPO / 'dm/tools'), str(REPO / 'scripts')]
import nup
import romfs
import romfs_image
import pack_dump
import nso

TID = 0x010028600EBDA000   # Super Mario 3D World + Bowser's Fury: a profile in dm/games (modules main sdk)   # PEANUTS: upstream: Donkey Kong Bananza, a Switch 2 profile Peanuts does not carry
VER = 262144
DLC = TID + 0x1001


def have_zstd():
    try: nup.zstd(); return True
    except nup.Error: return False


def npdm(tid, flags=1):
    d = bytearray(0x100)
    d[:4] = b'META'
    d[0xC] = flags   # Is64BitInstruction: an AArch64 program (0: AArch32, refused by the Android packer)
    struct.pack_into('<II', d, 0x70, 0x80, 0x20)
    d[0x80:0x84] = b'ACI0'
    struct.pack_into('<Q', d, 0x90, tid)
    return bytes(d)


def module(tag):
    """A valid NSO whose text differs by tag: three uncompressed segments on pages from 0 with their hashes (as test_nso.make_nso, without lz4)"""
    hdr, body, mo = bytearray(0x100), b'', 0
    hdr[:4] = b'NSO0'; hdr[0x40:0x60] = hashlib.sha256(tag).digest()
    for i, s in enumerate((bytes(range(256)) * 20 + tag, b'read-only ' * 300, b'\x01\x02' * 0x900)):
        struct.pack_into('<III', hdr, 0x10 + i * 0x10, 0x100 + len(body), mo, len(s)); struct.pack_into('<I', hdr, 0x60 + 4 * i, len(s))
        hdr[0xa0 + 0x20 * i:0xc0 + 0x20 * i] = hashlib.sha256(s).digest()
        body += s; mo = (mo + len(s) + 0xfff) & ~0xfff
    struct.pack_into('<I', hdr, 0xc, 0x38); struct.pack_into('<I', hdr, 0x3c, 0x5000)
    return bytes(hdr + body)


BIG = bytes(range(256)) * 4096 + b'tail'   # 1 MiB + 4: compresses (zstd), and is larger than the SMALL the streaming tests set


def dump(root):
    """A folder dump (pack_dump.py's layout) with every kind of file the writer stores: compressible (zstd), incompressible (raw), empty, equal files (one extent)"""
    rnd = hashlib.sha256(b'seed').digest() * 64   # 2 KiB that zstd does not shrink much: stored raw
    for v, sub in ((0, 'base'), (VER, f'updates/{VER}')):
        d = root / sub
        (d / 'exefs').mkdir(parents=True); (d / 'romfs/Shader/deep/er').mkdir(parents=True); (d / 'romfs/Empty').mkdir()
        (d / 'exefs/main').write_bytes(module(b'main%d' % v)); (d / 'exefs/sdk').write_bytes(module(b'sdk'))
        (d / 'exefs/main.npdm').write_bytes(npdm(TID)); (d / 'exefs/.listing').write_text('dump tool listing')
        (d / 'romfs/a.txt').write_text(f'version {v}\n' * 100)
        (d / 'romfs/random.bin').write_bytes(rnd)
        (d / 'romfs/zero').touch()
        (d / 'romfs/Shader/big.bin').write_bytes(BIG)
        (d / 'romfs/Shader/deep/er/same1').write_bytes(b'same bytes ' * 50); (d / 'romfs/Shader/deep/er/same2').write_bytes(b'same bytes ' * 50)
    (root / f'updates/{VER}/romfs/only_in_update').write_text('new')
    # offline HTML trees: program 0 has two documents in the base and only html1 in the update (a lost document must not linger in a pack)
    for v, sub in ((0, 'base'), (VER, f'updates/{VER}')):
        d = root / sub
        (d / 'html/html1/html-document/launcher_pause_menu.htdocs').mkdir(parents=True)
        (d / 'html/html1/html-document/launcher_pause_menu.htdocs/index.html').write_text('base html 1' if v == 0 else 'update html 1')
    (root / 'base/html/html2/html-document/extra').mkdir(parents=True)
    (root / 'base/html/html2/html-document/extra/page.txt').write_text('base html 2')
    (root / 'dlc/010028600ebdb001/0/romfs').mkdir(parents=True)   # PEANUTS: the add-on of TID
    (root / 'dlc/010028600ebdb001/0/romfs/dlcfile').write_text('dlc ' * 10)


def write_nup(src, out, *args):
    r = subprocess.run([sys.executable, str(REPO / 'dm/tools/nup_pack.py'), str(src), str(out), *args], capture_output=True, text=True)
    if r.returncode: raise AssertionError(r.stdout + r.stderr)
    return out


def html_tree(path):
    """{relative path: bytes} of a pack html/ folder, or {} when there is none"""
    p = Path(path)
    return {f.relative_to(p).as_posix(): f.read_bytes() for f in sorted(p.rglob('*')) if f.is_file()} if p.is_dir() else {}


def multi_dump(root):
    """A multi-program folder dump: programs 0 to 3, each with its own base and update code and RomFS (the update's is the patched tree)."""
    for q in range(4):
        for v, sub in ((0, f'base/program/{q}'), (VER, f'updates/{VER}/program/{q}')):
            d = root / sub
            (d / 'exefs').mkdir(parents=True); (d / 'romfs').mkdir(parents=True)
            (d / 'exefs/main').write_bytes(module(b'program%d-%s' % (q, b'base' if v == 0 else b'update')))
            (d / 'exefs/main.npdm').write_bytes(npdm(TID + q))
            (d / 'romfs/which.txt').write_text(f'{q}-' + ('base' if v == 0 else 'update'))
            (d / 'html/html1/html-document/launcher_pause_menu.htdocs').mkdir(parents=True)
            (d / 'html/html1/html-document/launcher_pause_menu.htdocs/index.html').write_text(f'{q}-' + ('base' if v == 0 else 'update') + '-html')


class Fixture(unittest.TestCase):
    raw_only = False

    @classmethod
    def setUpClass(cls):
        cls.td = tempfile.TemporaryDirectory()
        cls.root = Path(cls.td.name).resolve()
        cls.dump = cls.root / 'Game'; dump(cls.dump)
        if not cls.raw_only and not have_zstd(): raise unittest.SkipTest('no zstd module (Python 3.14 or backports.zstd)')
        cls.nup = write_nup(cls.dump, cls.root / 'Game.nup', *(['--raw'] if cls.raw_only else []))

    @classmethod
    def tearDownClass(cls): cls.td.cleanup()

    def tree(self, top):   # {relative path: bytes or None for a directory} under a romfs.Path or a folder
        out = {}
        for p in sorted(top.rglob('*')):
            out[p.relative_to(top).as_posix()] = None if p.is_dir() else p.read_bytes()
        return out


class Read(Fixture):
    def test_packages_and_codecs(self):
        n = nup.open_nup(self.nup)
        self.assertEqual([(p.selector, p.title_id, p.version) for p in n.packages], [('base', TID, 0), (f'update/{VER}', TID, VER), (f'addon/{DLC:016x}', DLC, 0)])
        codecs = {nup.FILE.unpack_from(n.toc, n.o_file + nup.FILE.size * i)[6] for i in range(n.nf)}
        self.assertEqual(codecs, {nup.RAW, nup.ZSTD})   # random.bin and the empty files raw, the rest zstd
        k = n.node(f'update/{VER}/romfs/Shader/deep/er/same1'); k2 = n.node(f'update/{VER}/romfs/Shader/deep/er/same2')
        self.assertEqual(n.record(k)[1:3], n.record(k2)[1:3])   # one extent for equal files
        self.assertEqual(n.read(n.node('base/romfs/zero')), b'')
        self.assertTrue(all(n.verify(n.node(f'update/{VER}/romfs/{f}')) for f in ('a.txt', 'random.bin', 'zero', 'Shader/big.bin')))
        self.assertFalse((romfs.Path(f'{self.nup}:base/exefs') / '.listing').exists())   # the writer leaves dump-tool listings out (SPEC §6.3)

    def test_same_tree_as_the_folders(self):
        for sel, folder in (('base', 'base'), (f'update/{VER}', f'updates/{VER}'), (f'addon/{DLC:016x}', 'dlc/010028600ebdb001/0')):   # PEANUTS: the add-on of TID
            for sub in ('exefs', 'romfs', 'html'):
                if not (self.dump / folder / sub).is_dir(): continue
                want = {k: v for k, v in self.tree(self.dump / folder / sub).items() if not k.endswith('.listing')}
                self.assertEqual(self.tree(romfs.Path(f'{self.nup}:{sel}/{sub}')), want, f'{sel}/{sub}')

    def test_html_trees(self):
        base = 'html/html1/html-document/launcher_pause_menu.htdocs/index.html'
        self.assertEqual(romfs.Path(f'{self.nup}:base/{base}').read_text(), 'base html 1')
        self.assertEqual(romfs.Path(f'{self.nup}:base/html/html2/html-document/extra/page.txt').read_text(), 'base html 2')
        self.assertEqual(romfs.Path(f'{self.nup}:update/{VER}/{base}').read_text(), 'update html 1')
        self.assertFalse(romfs.Path(f'{self.nup}:update/{VER}/html/html2').exists())   # the update's own tree has one document

    def test_selectors(self):
        n = nup.open_nup(self.nup)
        self.assertEqual(n.select('').kind, nup.UPDATE); self.assertEqual(n.select(None).version, VER)   # no selector: the highest update
        self.assertEqual(n.select('base').kind, nup.BASE)
        self.assertEqual(n.select(f'addon/{DLC:016X}').title_id, DLC)   # hex in either case
        for bad in ('update/1', 'addon/0000000000000001'):
            with self.assertRaisesRegex(nup.Error, 'no package'): n.select(bad)
        for bad in ('updates/458752', 'update/x', 'addon/123', 'base/'):
            with self.assertRaisesRegex(nup.Error, 'not a package selector'): n.select(bad)
        self.assertEqual(nup.split(f'/a/b.nup:c/x.nup:update/{VER}/romfs'), ('/a/b.nup:c/x.nup', f'update/{VER}/romfs'))   # at the last '.nup:'
        self.assertIsNone(nup.split('/a/b/romfs'))
        self.assertEqual(nup.default_romfs(self.nup), f'{self.nup}:update/{VER}/romfs')
        self.assertEqual(nup.default_romfs(f'{self.nup}:base'), f'{self.nup}:base/romfs')
        self.assertEqual(nup.default_romfs(f'{self.nup}:base/romfs'), f'{self.nup}:base/romfs')
        self.assertEqual(nup.default_romfs(self.dump / 'base/romfs'), str(self.dump / 'base/romfs'))
        root = romfs.Path(f'{self.nup}:')
        self.assertEqual(sorted(p.name for p in root.iterdir()), ['addon', 'base', 'update'])
        self.assertEqual([p.name for p in (root / 'update').iterdir()], [str(VER)])
        self.assertTrue(romfs.Path(f'{self.nup}:update/{VER}/exefs/main').is_file())
        self.assertFalse(romfs.Path(f'{self.nup}:update/1/romfs').exists())
        self.assertFalse(romfs.Path(f'{self.nup}:base/romfs/only_in_update').exists())
        self.assertEqual(romfs.Path(f'{self.nup}:addon/{DLC:016x}/romfs/dlcfile').read_text(), 'dlc ' * 10)
        self.assertEqual(romfs.os.listdir(f'{self.nup}:addon/{DLC:016x}'), ['romfs'])   # an add-on has no exefs

    def test_streams_seek_and_mmap(self):
        for small in (nup.SMALL, 1000):   # in memory, and streamed (a seek back starts the frame again)
            with mock.patch.object(nup, 'SMALL', small):
                p = f'{self.nup}:update/{VER}/romfs/Shader/big.bin'
                self.assertEqual(romfs.os.path.getsize(p), len(BIG))
                with romfs.open(p, 'rb') as f:
                    f.seek(1000); self.assertEqual(f.read(10), BIG[1000:1010])
                    f.seek(5); self.assertEqual(f.read(3), BIG[5:8])
                    f.seek(-4, 2); self.assertEqual(f.read(), b'tail')
                    f.seek(len(BIG) + 7); self.assertEqual(f.read(), b'')
                    with romfs.mmap.mmap(f.fileno(), 0, access=romfs.mmap.ACCESS_READ) as m:   # a zstd file through a temporary file
                        self.assertEqual(len(m), len(BIG)); self.assertEqual(m[:], BIG); self.assertEqual(m.find(b'tail'), len(BIG) - 4)
                    f.seek(2); self.assertEqual(f.read(2), BIG[2:4])
                with romfs.open(f'{self.nup}:update/{VER}/romfs/a.txt') as f: self.assertEqual(f.readline(), f'version {VER}\n')
        with romfs.open(f'{self.nup}:base/romfs/random.bin', 'rb') as f, romfs.mmap.mmap(f.fileno(), 0, access=romfs.mmap.ACCESS_READ) as m:   # raw: the .nup's own pages
            self.assertEqual(m[:], (self.dump / 'base/romfs/random.bin').read_bytes())
        with self.assertRaises(OSError): romfs.open(f'{self.nup}:base/romfs/a.txt', 'wb')
        with self.assertRaises(IsADirectoryError): romfs.open(f'{self.nup}:base/romfs', 'rb')
        with self.assertRaises(FileNotFoundError): romfs.open(f'{self.nup}:base/romfs/missing', 'rb')

    def test_rewriter_reads_a_plain_copy(self):   # nso.py is one of the rewriter's files (pack_android.REWRITER): it stays as it is, the module is copied out for it
        import pack_android
        out = self.root / 'rsrc'; self.addCleanup(shutil.rmtree, out, True)
        src = romfs.Path(f'{self.nup}:update/{VER}/exefs/main'); plain = self.dump / f'updates/{VER}/exefs/main'
        f = pack_android.rewriter_src(src, out, 'main')
        self.assertTrue(f.is_file() and f.name == 'main' and f.read_bytes() == plain.read_bytes())
        self.assertEqual(nso.read(f).image, nso.read(plain).image)
        self.assertEqual(pack_android.rewriter_src(plain, out, 'main'), plain)   # a folder module is read where it is

    def test_magic_read_decodes_a_prefix(self):   # a 4-byte read (shader_split.py zip_jobs' probe) decompresses up to the read's end, not the whole file
        p = f'{self.nup}:update/{VER}/romfs/Shader/big.bin'
        for peek in (nup.PEEK, 4096):
            with mock.patch.object(nup, 'PEEK', peek), mock.patch.object(nup._Zstd, '_load', autospec=True, side_effect=nup._Zstd._load) as load:
                if peek >= io.DEFAULT_BUFFER_SIZE:   # buffered: the reader asks for its whole buffer
                    with romfs.open(p, 'rb') as f: self.assertEqual(f.read(4), BIG[:4])
                with romfs.open(p, 'rb', buffering=0) as f:
                    assert isinstance(f, nup._Zstd)   # PEANUTS(upstream-candidate): unbuffered compressed extent reader.
                    self.assertEqual(f.read(4), BIG[:4])
                    assert f.head is not None   # PEANUTS(upstream-candidate): a prefix read retains its small head.
                    self.assertLessEqual(len(f.head), 4)
                    f.seek(100); self.assertEqual(f.read(8), BIG[100:108])   # past the prefix kept: decoded again further, still not whole
                self.assertEqual(load.call_count, 0)
                with romfs.open(p, 'rb', buffering=0) as f:   # read on to the end: the whole file is loaded once and the prefix dropped
                    assert isinstance(f, nup._Zstd)   # PEANUTS(upstream-candidate): inspect the compressed reader's cached head.
                    self.assertEqual(f.read(4), BIG[:4]); self.assertEqual(f.read(), BIG[4:]); self.assertIsNone(f.head)
                self.assertEqual(load.call_count, 1)
                with romfs.open(p, 'rb', buffering=0) as f:   # chunks that run past PEEK: the same bytes as one read
                    got = b''
                    while b := f.read(3000): got += b
                    self.assertEqual(got, BIG)
        with romfs.open(f'{self.nup}:update/{VER}/romfs/a.txt', 'rb') as f: self.assertEqual(f.read(4), b'vers')   # a read that reaches the end loads the file as before


class RawOnly(Fixture):
    raw_only = True

    def test_no_zstd_module_needed(self):   # a raw-only file reads with no zstd module at all; a zstd file then names the missing module
        code = ('import sys; sys.modules["compression.zstd"] = None; sys.modules["backports"] = None; sys.path.insert(0, sys.argv[1]); import romfs, nup\n'
                'p = romfs.Path(sys.argv[2] + ":update/262144/romfs"); print(sum(len(f.read_bytes()) for f in p.rglob("*") if f.is_file()))\n')   # PEANUTS: VER
        r = subprocess.run([sys.executable, '-I', '-c', code, str(REPO / 'dm/tools'), str(self.nup)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(int(r.stdout), sum(f.stat().st_size for f in (self.dump / f'updates/{VER}/romfs').rglob('*') if f.is_file()))
        n = nup.open_nup(self.nup)
        self.assertEqual({nup.FILE.unpack_from(n.toc, n.o_file + nup.FILE.size * i)[6] for i in range(n.nf)}, {nup.RAW})


class Damaged(Fixture):
    def bad(self, data, name):
        p = self.root / name; p.write_bytes(data); self.addCleanup(p.unlink)
        return p

    def toc_fixed(self, d):   # the TOC's SHA-256 written again after a change to it, so the check after the hash is the one that refuses
        toc_size = struct.unpack_from('<Q', d, 0x10)[0]
        d[0x18:0x38] = hashlib.sha256(d[0x80:0x80 + toc_size]).digest()
        return d

    def test_refused(self):
        good = bytearray(self.nup.read_bytes()); n = nup.open_nup(self.nup)
        cases = [('truncated', good[:-100], 'bytes, the superblock says'), ('short', good[:0x40], 'shorter than its superblock'),
                 ('magic', b'NUQ' + good[3:], 'not a NUP file'), ('major', b'NUP\x02' + good[4:], 'format 2')]
        d = bytearray(good); d[0x80 + 0x40] ^= 1; cases.append(('toc hash', d, 'SHA-256'))
        d = bytearray(good); struct.pack_into('<I', d, 0x4C, 2); cases.append(('sb flags', d, 'unknown superblock flags'))
        f0 = next(i for i in range(n.nf) if n.record(n.nd + i)[0])   # a file with content
        d = bytearray(good); d[0x80 + n.o_file + nup.FILE.size * f0 + 0x40] = 3; cases.append(('codec', self.toc_fixed(d), 'unknown codec 3'))
        d = bytearray(good); d[0x80 + n.o_pkg + 0x18] = 5; cases.append(('kind', self.toc_fixed(d), 'unknown kind 5'))
        d = bytearray(good); d[0x80 + n.o_pkg + 0x19] = 2; cases.append(('pkg flags', self.toc_fixed(d), 'unknown flags'))
        d = bytearray(good); struct.pack_into('<Q', d, 0x80 + n.o_file + nup.FILE.size * f0 + 0x10, len(good) - 8)
        cases.append(('extent', self.toc_fixed(d), 'extent out of the blob region'))
        d = bytearray(good); struct.pack_into('<I', d, 0x80 + n.o_pkg + 0x10, n.nd + 5); cases.append(('dir index', self.toc_fixed(d), 'out of range'))
        for name, data, msg in cases:
            with self.subTest(name), self.assertRaisesRegex(nup.Error, msg): nup.Nup(self.bad(bytes(data), f'{name}.nup'))

    def test_damaged_zstd_frame(self):   # a frame whose bytes are wrong: an Error (or zstd's own), never short data taken as the file
        d = bytearray(self.nup.read_bytes()); n = nup.open_nup(self.nup)
        size, off, stored, _, codec = n.record(n.node(f'update/{VER}/romfs/Shader/big.bin'))
        self.assertEqual(codec, nup.ZSTD)
        d[off + stored // 2:off + stored // 2 + 16] = bytes(16)
        p = self.bad(bytes(d), 'frame.nup'); m = nup.Nup(p)
        k = m.node(f'update/{VER}/romfs/Shader/big.bin')
        try: same = m.read(k) == BIG
        except Exception: same = False
        self.assertFalse(same and m.verify(k))


class Tools(Fixture):
    def test_pack_dump_scan(self):
        app, vers, dlc = pack_dump.scan(self.nup)
        self.assertEqual((app, {v: str(p) for v, p in vers.items()}, {t: str(p) for t, p in dlc.items()}),
                         (TID, {VER: f'{self.nup}:update/{VER}'}, {DLC: f'{self.nup}:addon/{DLC:016x}/romfs'}))
        self.assertEqual(str(pack_dump.version_dir(self.nup, vers, 0)), f'{self.nup}:base')
        self.assertEqual(pack_dump.scan(self.dump)[0], app)

    def test_multi_program_selectors_and_pack_dump(self):
        # one .nup holding programs 0 to 3 (peanuts-docs/development/android/NUP.md, Programs): base/update and no selector stay program 0's, program/<n>/ names another program's
        src = self.root / 'multi'; multi_dump(src)
        nupf = write_nup(src, self.root / 'multi.nup', '--raw')
        m = nup.open_nup(nupf)
        self.assertEqual(m.programs(), [1, 2, 3])
        self.assertEqual([p.selector for p in m.packages], ['base', f'update/{VER}', 'program/1/base', f'program/1/update/{VER}', 'program/2/base',
                                                             f'program/2/update/{VER}', 'program/3/base', f'program/3/update/{VER}'])
        self.assertEqual((m.default().selector, m.default_of(2).selector), (f'update/{VER}', f'program/2/update/{VER}'))
        for q in range(4):
            bsel, usel = ('base', f'update/{VER}') if q == 0 else (f'program/{q}/base', f'program/{q}/update/{VER}')
            b, u = m.select(bsel), m.select(usel)
            self.assertEqual((b.program, u.program), (q, q))
            self.assertEqual((b.title_id & 0xF, u.title_id & 0xF), (q, q))
            self.assertEqual(m.read(m.node(f'{bsel}/exefs/main')), module(b'program%d-base' % q))
            self.assertEqual(m.read(m.node(f'{usel}/exefs/main')), module(b'program%d-update' % q))
            self.assertEqual(m.read(m.node(f'{bsel}/romfs/which.txt')), f'{q}-base'.encode())
            self.assertEqual(m.read(m.node(f'{usel}/romfs/which.txt')), f'{q}-update'.encode())
            self.assertEqual(m.read(m.node(f'{bsel}/html/html1/html-document/launcher_pause_menu.htdocs/index.html')), f'{q}-base-html'.encode())
            self.assertEqual(m.read(m.node(f'{usel}/html/html1/html-document/launcher_pause_menu.htdocs/index.html')), f'{q}-update-html'.encode())
        root = romfs.Path(f'{nupf}:')
        self.assertEqual(sorted(p.name for p in root.iterdir()), ['base', 'program', 'update'])
        self.assertEqual([p.name for p in (root / 'program').iterdir()], ['1', '2', '3'])
        self.assertTrue(romfs.Path(f'{nupf}:program/2/update/{VER}/exefs/main').is_file())
        self.assertEqual(romfs.Path(f'{nupf}:program/3/base/romfs/which.txt').read_text(), '3-base')
        app, vers, dlc = pack_dump.scan(nupf)
        self.assertEqual((app, set(vers)), (TID, {VER}))
        for q in range(4):
            got = pack_dump.program_dir(nupf, q)
            sel = f'update/{VER}' if q == 0 else f'program/{q}/update/{VER}'
            self.assertEqual(got, (VER, romfs.Path(f'{nupf}:{sel}')))
            self.assertEqual(pack_dump.program_id(got[1] / 'exefs/main.npdm'), TID + q)
            self.assertEqual(pack_dump.html_dir(nupf, vers, VER, q), romfs.Path(f'{nupf}:{sel}/html'))
            folder_vers = pack_dump.updates(src)
            self.assertEqual(pack_dump.html_dir(src, folder_vers, VER, q), src / f'updates/{VER}/program/{q}/html')

    def test_pack_dump_html_helper_exact_package(self):
        # the selected package's html/ only: base and update differ, a missing tree is None (never a fallback to the base's part)
        vers = pack_dump.updates(self.dump)
        self.assertEqual(pack_dump.html_dir(self.dump, vers, 0), self.dump / 'base/html')
        self.assertEqual(pack_dump.html_dir(self.dump, vers, VER), self.dump / f'updates/{VER}/html')
        self.assertEqual(pack_dump.html_dir(self.nup, vers, 0), romfs.Path(f'{self.nup}:base/html'))
        self.assertEqual(pack_dump.html_dir(self.nup, vers, VER), romfs.Path(f'{self.nup}:update/{VER}/html'))
        self.assertEqual(romfs.Path(f'{pack_dump.html_dir(self.nup, vers, VER)}/html1/html-document/launcher_pause_menu.htdocs/index.html').read_text(), 'update html 1')
        self.assertFalse(romfs.Path(f'{pack_dump.html_dir(self.nup, vers, VER)}/html2').exists())
        # an update without its own html/ is missing, even though the base has one (version_part would have fallen back)
        shutil.rmtree(self.dump / f'updates/{VER}/html')
        try:
            self.assertIsNone(pack_dump.html_dir(self.dump, vers, VER))
            empty = self.root / 'noupdatehtml.nup'; write_nup(self.dump, empty, '--raw')
            self.assertIsNone(pack_dump.html_dir(empty, vers, VER))
        finally:
            (self.dump / f'updates/{VER}/html/html1/html-document/launcher_pause_menu.htdocs').mkdir(parents=True)
            (self.dump / f'updates/{VER}/html/html1/html-document/launcher_pause_menu.htdocs/index.html').write_text('update html 1')

    def test_aarch32_refused_by_the_android_packer(self):
        # ordinary Android packing rejects a 32-bit ARM program before any A64 parser or the rewriter: main.npdm's 64-bit flag clear, for the game and for --program n
        try: import capstone, lz4.block   # noqa: F401  (pack_android.py checks them before any work)
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        d = self.root / 'a32'
        for q, sub in ((0, 'base'), (1, f'updates/{VER}/program/1')):
            p = d / sub
            (p / 'exefs').mkdir(parents=True); (p / 'romfs').mkdir(parents=True)
            (p / 'exefs/main').write_bytes(module(b'a32%d' % q)); (p / 'exefs/main.npdm').write_bytes(npdm(TID + q, 0))
            (p / 'romfs/which.txt').write_text(str(q))
        for more in ([], ['--program', '1']):
            argv = ['pack_android.py', str(d), *more, '--no-shaders']
            with mock.patch.object(sys, 'argv', argv), mock.patch.object(pack_android, 'rewrite', side_effect=AssertionError('the rewriter ran')), \
                 mock.patch.object(pack_android, 'dump_modules', side_effect=AssertionError('the A64 parser ran')), self.assertRaises(SystemExit) as cm:
                pack_android.main()
            self.assertIn('AArch32', str(cm.exception))

    def test_android_pack_program_from_nup(self):
        # pack_android.py --program 2 from one .nup holding programs 0 to 3: program 2's newest package is the code, program 0's newest RomFS stays named for MountRom
        try: import capstone, lz4.block   # noqa: F401
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        src = self.root / 'multi-pack'; multi_dump(src)
        nupf = write_nup(src, self.root / 'Multi.nup', '--raw')
        prof = self.root / 'profiles' / f'{TID + 2:016X}'; prof.mkdir(parents=True)
        (prof / 'game.tsv').write_text(f'title_id\t{TID + 2:016X}\nprogram_id\t{TID + 2:016X}\nname\tMulti program 2\nmodules\tmain\n')
        out = self.root / 'pack-multi-program'; self.addCleanup(shutil.rmtree, out, True)
        def fake_rewrite(py, srcs, out, jobs, g, in_process=False, xmod=None):
            for m, s in srcs.items():
                (out / f'{m}.patched.bin').write_bytes(bytes(nso.read(str(pack_android.rewriter_src(s, out, m))).image)); (out / f'{m}.android.key').write_text('test\n')
        argv = ['pack_android.py', str(nupf), '--program', '2', '--out', str(out), '--no-shaders', '--in-process']
        with mock.patch.dict(os.environ, {'DM_GAMES_DIR': str(self.root / 'profiles')}), mock.patch.object(sys, 'argv', argv), \
             mock.patch.object(pack_android, 'rewrite', fake_rewrite), mock.patch('sys.stdout', io.StringIO()):
            pack_android.main()
        rows = (out / 'pack.tsv').read_text().splitlines()
        for want in (f'title_id\t{TID + 2:016X}', 'program\t2', f'application\t{TID:016X}', f'romfs\tMulti.nup:program/2/update/{VER}/romfs',
                     f'romfs_program\t0\tMulti.nup:update/{VER}/romfs', f'romfs_program\t2\tMulti.nup:program/2/update/{VER}/romfs'):
            self.assertIn(want, rows)
        self.assertEqual((out / 'main.patched.bin').read_bytes(), bytes(nso.load(module(b'program2-update')).image))
        self.assertNotEqual((out / 'main.patched.bin').read_bytes(), bytes(nso.load(module(b'program0-update')).image))
        self.assertEqual((out / 'html/html1/html-document/launcher_pause_menu.htdocs/index.html').read_text(), '2-update-html')
        self.assertFalse((out / 'html/html2').exists())
        self.assertEqual([p.relative_to(out / 'html').as_posix() for p in (out / 'html').rglob('*') if p.is_file()],
                         ['html1/html-document/launcher_pause_menu.htdocs/index.html'])

    def test_pack_dump_scan_program_n(self):
        # a NUP file of one program of a multi-program application (nximport_cli nup --program 1): its main.npdm carries the program ID, the application's
        # with 1 in its low byte, which is the game's ID; its add-ons keep the application's range, as a dump folder's do
        src = self.root / 'Program1'; shutil.copytree(self.dump, src)
        for npd in src.glob('**/exefs/main.npdm'): npd.write_bytes(npdm(TID + 1))
        nup = write_nup(src, self.root / 'Program1.nup')
        app, vers, dlc = pack_dump.scan(nup)
        self.assertEqual((app, sorted(vers), sorted(dlc)), (TID + 1, [VER], [DLC]))
        folder_app, _, folder_dlc = pack_dump.scan(src)
        self.assertEqual((folder_app, sorted(folder_dlc)), (app, sorted(dlc)))   # the folder it was made from reads the same
        for npd in src.glob('**/exefs/main.npdm'): npd.write_bytes(npdm(TID + 0x100))   # not a program index: still refused
        with self.assertRaisesRegex(pack_dump.Error, 'is not a base title ID'): pack_dump.scan(write_nup(src, self.root / 'Bad.nup'))

    def test_pack_version_and_dlc_images_match_the_folder(self):
        out = self.root / 'packed'; self.addCleanup(shutil.rmtree, out, True)
        quiet = lambda s: None
        for tag, src in (('folder', self.dump), ('nup', self.nup)):
            app, vers, dlc = pack_dump.scan(src)
            pack_dump.pack_version(pack_dump.version_dir(src, vers, VER), app, out / tag / 'v', quiet)
            pack_dump.pack_dlc(app, dlc, out / tag / 'aoc', quiet)
        for f in ('v/ExeFS/main', 'v/ExeFS/sdk', 'v/ExeFS/main.npdm', 'v/RomFS.img', 'aoc/1.img'):
            self.assertEqual((out / 'nup' / f).read_bytes(), (out / 'folder' / f).read_bytes(), f)
        self.assertEqual(sorted(p.name for p in (out / 'nup/v/ExeFS').iterdir()), ['main', 'main.npdm', 'sdk'])
        before = os.stat(out / 'nup/v/RomFS.img').st_mtime_ns   # a reuse keeps the image from the .nup as it does one from a folder
        romfs_image.pack(f'{self.nup}:update/{VER}/romfs', out / 'nup/v/RomFS.img', reuse=True)
        self.assertEqual(os.stat(out / 'nup/v/RomFS.img').st_mtime_ns, before)

    def test_pack_android_same_pack(self):
        try: import capstone, lz4.block   # noqa: F401  (pack_android.py checks them before any work)
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        def fake_rewrite(py, srcs, out, jobs, g, in_process=False, xmod=None):   # PEANUTS: xmod, as rewrite() takes it   # the rewriter's input as it reads it (nso.py), as its output
            for m, src in srcs.items():
                (out / f'{m}.patched.bin').write_bytes(bytes(nso.read(str(pack_android.rewriter_src(src, out, m))).image)); (out / f'{m}.android.key').write_text(pack_android.rewrite_key(src, g) + '\n')
        packs = {}
        for tag, src in (('folder', self.dump), ('nup', self.nup)):
            out = self.root / f'pack-{tag}'; self.addCleanup(shutil.rmtree, out, True)
            argv = ['pack_android.py', str(src), '--out', str(out), '--no-shaders', '--in-process']
            with mock.patch.object(sys, 'argv', argv), mock.patch.object(pack_android, 'rewrite', fake_rewrite), mock.patch('sys.stdout', io.StringIO()):
                pack_android.main()
            packs[tag] = out
        rows = {t: (p / 'pack.tsv').read_text().splitlines() for t, p in packs.items()}
        self.assertIn(f'romfs\tupdates/{VER}/romfs', rows['folder']); self.assertIn('aoc\t1\tdlc/010028600ebdb001/0/romfs', rows['folder'])   # PEANUTS: the add-on of TID
        self.assertIn(f'romfs\tGame.nup:update/{VER}/romfs', rows['nup']); self.assertIn(f'aoc\t1\tGame.nup:addon/{DLC:016x}/romfs', rows['nup'])
        strip = lambda rs: [r for r in rs if not r.startswith(('romfs\t', 'aoc\t'))]
        self.assertEqual(strip(rows['nup']), strip(rows['folder']))
        for m in ('main', 'sdk'):
            self.assertEqual((packs['nup'] / f'{m}.patched.bin').read_bytes(), (packs['folder'] / f'{m}.patched.bin').read_bytes())
            self.assertEqual((packs['nup'] / f'{m}.android.key').read_text(), (packs['folder'] / f'{m}.android.key').read_text())   # the same input bytes
        self.assertEqual(html_tree(packs['nup'] / 'html'), html_tree(packs['folder'] / 'html'))
        self.assertEqual(html_tree(packs['folder'] / 'html'), {'html1/html-document/launcher_pause_menu.htdocs/index.html': b'update html 1'})

    def test_pack_android_html_mirror(self):
        try: import capstone, lz4.block   # noqa: F401
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        def fake_rewrite(py, srcs, out, jobs, g, in_process=False, xmod=None):
            for m, src in srcs.items():
                (out / f'{m}.patched.bin').write_bytes(bytes(nso.read(str(pack_android.rewriter_src(src, out, m))).image)); (out / f'{m}.android.key').write_text(pack_android.rewrite_key(src, g) + '\n')
        def packed(src, out, *more):
            argv = ['pack_android.py', str(src), '--out', str(out), '--no-shaders', '--in-process', *more]
            with mock.patch.object(sys, 'argv', argv), mock.patch.object(pack_android, 'rewrite', fake_rewrite), mock.patch('sys.stdout', io.StringIO()):
                pack_android.main()
            return out
        base_want = {'html1/html-document/launcher_pause_menu.htdocs/index.html': b'base html 1',
                     'html2/html-document/extra/page.txt': b'base html 2'}
        upd_want = {'html1/html-document/launcher_pause_menu.htdocs/index.html': b'update html 1'}
        trees = {}
        for tag, src in (('folder', self.dump), ('nup', self.nup)):
            for ver, want in ((0, base_want), (VER, upd_want)):
                out = self.root / f'pack-html-{tag}-{ver}'; self.addCleanup(shutil.rmtree, out, True)
                packed(src, out, '--version', str(ver))
                trees[(tag, ver)] = html_tree(out / 'html')
                self.assertEqual(trees[(tag, ver)], want, f'{tag} version {ver}')
        self.assertEqual(trees[('folder', 0)], trees[('nup', 0)])
        self.assertEqual(trees[('folder', VER)], trees[('nup', VER)])
        # a repeated pack replaces changed pages and removes documents the selected package no longer has
        out = self.root / 'pack-html-stale'; self.addCleanup(shutil.rmtree, out, True)
        packed(self.dump, out, '--version', '0')
        (out / 'html/html2/html-document/extra/old-page.txt').write_text('stale')
        packed(self.dump, out, '--version', str(VER))
        self.assertEqual(html_tree(out / 'html'), upd_want)
        self.assertFalse((out / 'html/html2').exists())
        # a package with no html tree leaves no html/ in the pack, removing one left by an earlier pack
        nohtml = self.root / 'no-html'; shutil.copytree(self.dump, nohtml)
        shutil.rmtree(nohtml / 'base/html'); shutil.rmtree(nohtml / f'updates/{VER}/html')
        packed(nohtml, out, '--version', '0')
        self.assertFalse((out / 'html').exists())


class Descriptor(Fixture):
    """A .nup read through a descriptor (DM_NUP_FD=<fd>:<path>, the phone's packer for a .nup picked with the file picker): the tools name it by a stand-in path where
    nothing is, and read the same bytes as from the file's own path"""
    def setUp(self):
        self.stand = self.root / 'picked' / '0123456789abcdef' / 'Game.nup'
        self.stand.parent.mkdir(parents=True, exist_ok=True)
        self.fd = os.open(self.nup, os.O_RDONLY)
        self.addCleanup(os.close, self.fd)
        env = mock.patch.dict(os.environ, {'DM_NUP_FD': f'{self.fd}:{self.stand}'})
        env.start(); self.addCleanup(env.stop)

    def test_reads_through_the_descriptor(self):
        self.assertFalse(self.stand.exists())
        self.assertTrue(nup.is_nup(self.stand))
        n = nup.open_nup(self.stand)
        self.assertEqual(n.path, str(self.stand))
        self.assertEqual([p.selector for p in n.packages], [p.selector for p in nup.open_nup(self.nup).packages])
        for sel in ('base/romfs', f'update/{VER}/romfs', f'update/{VER}/exefs', f'addon/{DLC:016x}/romfs'):
            self.assertEqual(self.tree(romfs.Path(f'{self.stand}:{sel}')), self.tree(romfs.Path(f'{self.nup}:{sel}')), sel)
        with romfs.open(f'{self.stand}:base/romfs/random.bin', 'rb') as f, romfs.mmap.mmap(f.fileno(), 0, access=romfs.mmap.ACCESS_READ) as m:
            self.assertEqual(m[:], (self.dump / 'base/romfs/random.bin').read_bytes())
        base_html = 'html/html1/html-document/launcher_pause_menu.htdocs/index.html'
        for rel, want in ((f'base/{base_html}', b'base html 1'), (f'base/html/html2/html-document/extra/page.txt', b'base html 2'),
                          (f'update/{VER}/{base_html}', b'update html 1')):
            self.assertEqual(romfs.Path(f'{self.stand}:{rel}').read_bytes(), want, rel)
            self.assertEqual(romfs.Path(f'{self.stand}:{rel}').read_bytes(), romfs.Path(f'{self.nup}:{rel}').read_bytes(), rel)
        vers = pack_dump.updates(self.dump)
        self.assertEqual(pack_dump.html_dir(self.stand, vers, VER), romfs.Path(f'{self.stand}:update/{VER}/html'))
        self.assertEqual(romfs.Path(f'{pack_dump.html_dir(self.stand, vers, VER)}/{base_html.removeprefix("html/")}').read_bytes(), b'update html 1')
        self.assertEqual(nup.default_romfs(str(self.stand)), f'{self.stand}:update/{VER}/romfs')
        self.assertEqual(os.lseek(self.fd, 0, os.SEEK_CUR), 0)   # every read is a pread of a duplicate: the descriptor's own position never moves
        self.assertEqual(os.fstat(self.fd).st_size, os.stat(self.nup).st_size)   # and it stays open

    def test_tools(self):
        app, vers, dlc = pack_dump.scan(self.stand)
        self.assertEqual((app, {v: str(p) for v, p in vers.items()}, {t: str(p) for t, p in dlc.items()}),
                         (TID, {VER: f'{self.stand}:update/{VER}'}, {DLC: f'{self.stand}:addon/{DLC:016x}/romfs'}))
        self.assertEqual(romfs.Path(f'{self.stand}:update/{VER}/exefs/main').read_bytes(), (self.dump / f'updates/{VER}/exefs/main').read_bytes())

    def test_only_the_named_path(self):
        other = self.root / 'picked' / 'fedcba9876543210' / 'Game.nup'
        with self.assertRaises(FileNotFoundError): nup.open_nup(other)
        self.assertFalse(nup.is_nup(other))
        self.assertIsNone(nup.resolve(f'{other}:base/romfs'))
        with mock.patch.dict(os.environ, {'DM_NUP_FD': ''}):
            self.assertFalse(nup.is_nup(self.stand))
            self.assertIsNone(nup.fd_of(self.stand))
        with mock.patch.dict(os.environ, {'DM_NUP_FD': f'x:{self.stand}'}): self.assertIsNone(nup.fd_of(self.stand))
        self.assertEqual(nup.fd_of(self.root / 'picked' / '0123456789abcdef' / '.' / 'Game.nup'), self.fd)   # the same path, spelled otherwise

    def test_pack_android_same_pack(self):   # the phone's rewrite and pack steps from the stand-in path: the pack of the file itself
        try: import capstone, lz4.block   # noqa: F401
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        def fake_rewrite(py, srcs, out, jobs, g, in_process=False, xmod=None):   # PEANUTS: xmod, as rewrite() takes it
            for m, src in srcs.items():
                (out / f'{m}.patched.bin').write_bytes(bytes(nso.read(str(pack_android.rewriter_src(src, out, m))).image)); (out / f'{m}.android.key').write_text(pack_android.rewrite_key(src, g) + '\n')
        packs = {}
        for tag, src in (('file', self.nup), ('fd', self.stand)):
            out = self.root / f'pack-{tag}'; self.addCleanup(shutil.rmtree, out, True)
            if tag == 'fd':   # a stale page a previous pack left: the descriptor-backed mirror removes it
                (out / 'html/html2/html-document/stale').mkdir(parents=True)
                (out / 'html/html2/html-document/stale/page.txt').write_text('stale')
            argv = ['pack_android.py', str(src), '--out', str(out), '--no-shaders', '--in-process']
            with mock.patch.object(sys, 'argv', argv), mock.patch.object(pack_android, 'rewrite', fake_rewrite), mock.patch('sys.stdout', io.StringIO()):
                pack_android.main()
            packs[tag] = out
        rows = {t: [r for r in (p / 'pack.tsv').read_text().splitlines() if not r.startswith('packer\t')] for t, p in packs.items()}
        self.assertEqual(rows['fd'], rows['file'])
        for m in ('main', 'sdk'):
            self.assertEqual((packs['fd'] / f'{m}.patched.bin').read_bytes(), (packs['file'] / f'{m}.patched.bin').read_bytes())
            self.assertEqual((packs['fd'] / f'{m}.android.key').read_text(), (packs['file'] / f'{m}.android.key').read_text())
        self.assertEqual(html_tree(packs['fd'] / 'html'), html_tree(packs['file'] / 'html'))
        self.assertEqual(html_tree(packs['fd'] / 'html'), {'html1/html-document/launcher_pause_menu.htdocs/index.html': b'update html 1'})


CC = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
LOOKUP_C = r'''
#include "web_page.h"
#include <stdio.h>
#include <string.h>
static char g_log[1024]; static int g_open;
static int f_open(const char *d, const char *p, const char *cb, int h, const dm_web_opts *o) { (void)d; (void)p; (void)cb; (void)h; (void)o; g_open++; return 0; }
static void f_noop(void) {}
static void f_send(const char *m, size_t n) { (void)m; (void)n; }
static void f_hold(int on) { (void)on; }
static void f_log(const char *l) { snprintf(g_log, sizeof g_log, "%s", l); }
static const web_page_ops ops = { f_open, f_noop, f_send, f_noop, f_hold, f_noop, f_noop, f_log };
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char dir[1024]; int found = web_find(argv[1], dir, sizeof dir);
    web_page_set_ops(&ops); dm_web_opts o = {0, 0};
    web_page_start(argv[1], "http://localhost/", 1, &o);
    char buf[8]; size_t n = 1; int ready = web_page_recv(buf, sizeof buf, &n) && n == 0;
    printf("found=%d\ndir=%s\nreal=%d\nopen=%d\nready=%d\nlog=%s\n", found, found ? dir : "", web_page_real(), g_open, ready, g_log);
    return 0;
}
'''


@unittest.skipUnless(CC, 'no C compiler')
class PackHtmlIntegration(unittest.TestCase):
    """Clean pack to host lookup: a multi-program .nup with program 2 HTML -> pack_android --program 2 -> the host's web_find/web_page_start
    with DM_HTML set only to the pack's html root and DM_ROMFS at a tree with no adjacent HTML. The old staged tree beside the RomFS cannot mask a
    missing pack copy, and a pack without html/ fails soft with the not found (DM_HTML) log and the stand-in."""
    def test_program2_pack_html_root_and_missing_soft_absence(self):
        try: import capstone, lz4.block   # noqa: F401
        except ImportError: self.skipTest('no capstone / lz4 (android/environment.yml)')
        import pack_android
        with tempfile.TemporaryDirectory(prefix='packhtml_') as t:
            root = Path(t).resolve()
            dump = root / 'Multi'; multi_dump(dump)
            nupf = write_nup(dump, root / 'Multi.nup', '--raw')
            prof = root / 'profiles' / f'{TID + 2:016X}'; prof.mkdir(parents=True)
            (prof / 'game.tsv').write_text(f'title_id\t{TID + 2:016X}\nprogram_id\t{TID + 2:016X}\nname\tMulti program 2\nmodules\tmain\n')
            out = root / 'pack'
            def fake_rewrite(py, srcs, out, jobs, g, in_process=False, xmod=None):
                for m, s in srcs.items():
                    (out / f'{m}.patched.bin').write_bytes(bytes(nso.read(str(pack_android.rewriter_src(s, out, m))).image)); (out / f'{m}.android.key').write_text('test\n')
            argv = ['pack_android.py', str(nupf), '--program', '2', '--out', str(out), '--no-shaders', '--in-process']
            with mock.patch.dict(os.environ, {'DM_GAMES_DIR': str(root / 'profiles')}), mock.patch.object(sys, 'argv', argv), \
                 mock.patch.object(pack_android, 'rewrite', fake_rewrite), mock.patch('sys.stdout', io.StringIO()):
                pack_android.main()
            page_rel = 'launcher_pause_menu.htdocs/index.html'
            html = out / 'html/html1/html-document/launcher_pause_menu.htdocs/index.html'
            self.assertEqual(html.read_text(), '2-update-html')
            src, exe = root / 'lookup.c', root / 'lookup'
            src.write_text(LOOKUP_C)
            subprocess.run([CC, '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I', str(REPO / 'dm/host'), '-o', str(exe),
                            str(REPO / 'dm/host/web_page.c'), str(src)], check=True, capture_output=True, text=True)
            # DM_ROMFS points at a tree with no html beside it; DM_HTML is only the generated pack's html root
            romfs = root / 'game/updates' / str(VER) / 'program' / '2' / 'romfs'; romfs.mkdir(parents=True)
            self.assertFalse((romfs.parent / 'html').exists())
            def lookup(**env):
                r = subprocess.run([str(exe), page_rel], env=dict(os.environ, **env), capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                return dict(line.split('=', 1) for line in r.stdout.strip().splitlines() if '=' in line)
            got = lookup(DM_ROMFS=str(romfs), DM_HTML=str(out / 'html'))
            self.assertEqual(got['found'], '1'); self.assertEqual(got['dir'], str(out / 'html/html1/html-document'))
            self.assertEqual((got['real'], got['open']), ('1', '1'))
            self.assertIn(str(out / 'html/html1/html-document'), got['log'])
            self.assertNotIn('not found', got['log'])
            # an old staged tree beside DM_ROMFS exists, yet a pack without html/ is missing: DM_HTML is set, so the stub cannot fall back to it
            staged = romfs.parent / 'html/html1/html-document/launcher_pause_menu.htdocs'
            staged.mkdir(parents=True); (staged / 'index.html').write_text('OLD-STAGED-PAGE')
            shutil.rmtree(out / 'html')
            got = lookup(DM_ROMFS=str(romfs), DM_HTML=str(out / 'html'))
            self.assertEqual(got['found'], '0'); self.assertEqual(got['dir'], '')
            self.assertEqual((got['real'], got['open'], got['ready']), ('0', '0', '1'))
            self.assertIn('not found (DM_HTML)', got['log'])
            self.assertIn('the stand-in answers', got['log'])


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
class Launcher(unittest.TestCase):
    """The launcher's side on the JVM: android/app/src/jvmtest NupJvmTest (its header) with Nup, Zstd, Pack, Profile and ShaderLibs and a stub BuildConfig: the reader,
    DM_ROMFS / DM_AOC_DIR rows, and which folders and .nup files Prepare starts from (Pack.isDump: an update, or the base game alone). The zstd fixtures need a Python with zstd"""
    STUB = '''package dev.nxnative.android;
public final class BuildConfig {
    public static final String NX_PROFILES = "040074A01BF12000\\tDonkey Kong Bananza\\t22852\\tabcdef012345\\t458752 main=aa";
    public static final String NX_DMSH_VK_CHAIN = "6607c8d19abc";
    public static final String NX_DMSH_VK_ABI = "01b52a48538b";
    public static final String NX_DMSH_VK_ABI_COMPAT = "";
}
'''

    def test_jvm(self):
        src = REPO / 'android/app/src/main/java/dev/nxnative/android'
        t = Path(tempfile.mkdtemp(prefix='nupjvm_'))
        try:
            (t / 'BuildConfig.java').write_text(self.STUB)
            subprocess.run(['javac', '-d', str(t / 'classes')] + [str(src / f'{c}.java') for c in ('Nup', 'Nsp', 'Zstd', 'Pack', 'DumpLayout', 'BuildCheck', 'RomfsCheck', 'Profile', 'ShaderLibs', 'PickedPath', 'CopyPlan')]
                           + [str(REPO / 'android/app/src/jvmtest/java/dev/nxnative/android/NupJvmTest.java'), str(t / 'BuildConfig.java')], check=True, capture_output=True, text=True)
            (t / 'run').mkdir()
            r = subprocess.run(['java', '-cp', str(t / 'classes'), 'dev.nxnative.android.NupJvmTest', str(REPO), str(t / 'run')] + ([sys.executable] if have_zstd() else []),
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
            self.assertRegex(r.stdout, r'^ok \d+')
        finally: shutil.rmtree(t, ignore_errors=True)


if __name__ == '__main__':
    unittest.main()
