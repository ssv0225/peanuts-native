"""What goes into a build (GitHub issue #867): the player picks the update (or none) and leaves DLC out on the game page's Build area, also when one file holds the
game, its update and its DLC. The choice is dev.peanuts.build.FileChoice (plain Java: FileChoiceJvmTest); the importer's half is C (dm/peanuts/import/tests/
take_test.c). The source checks say that every way to a build carries it: the page, Build all, Resume, the control interface, Import again and the queue's file."""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
APP = REPO / 'android/app/src'
PN = APP / 'main/java/dev/peanuts'
BUILD, UI = PN / 'build', PN / 'ui'
SRC = [BUILD / n for n in ('FileChoice.java', 'Reimport.java', 'BuildRequest.java')]
TEST = APP / 'jvmtest/java/dev/peanuts/build/FileChoiceJvmTest.java'
IMPORT = REPO / 'dm/peanuts/import'


def read(p):
    return Path(p).read_text(encoding='utf-8')


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
class Jvm(unittest.TestCase):
    def test_rules(self):
        with tempfile.TemporaryDirectory() as d:
            c = subprocess.run(['javac', '-Xlint:all', '-Werror', '-encoding', 'UTF-8', '-d', d, *map(str, SRC), str(TEST)], capture_output=True, text=True)
            self.assertEqual(c.returncode, 0, c.stderr)
            r = subprocess.run(['java', '-cp', d, 'dev.peanuts.build.FileChoiceJvmTest'], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.strip(), 'ok')


class Wiring(unittest.TestCase):
    def test_the_importer(self):
        c = read(IMPORT / 'nximport.c')
        self.assertEqual(c.count('!taken(take, t)) continue;'), 4, 'both passes: what unpacking takes, the packages, and the other programs\' updates (their NCZ sizes and packages) (peanuts-docs/development/android/NUP.md, Programs)')
        self.assertIn('nximport_write_nup_take(out_nup, inputs, n_inputs, base_title_id, NULL, progress, user)', c, 'without a choice: everything, as before')
        jni = read(IMPORT / 'nximport_jni.c')
        self.assertIn('jlong update, jobjectArray without, jobject cb)', jni)
        self.assertIn('String[] inputs, String baseTitleId, long update, String[] without, Progress cb)', read(PN / 'importer/Native.java'))
        self.assertIn('add_test(NAME take_test COMMAND take_test)', read(IMPORT / 'CMakeLists.txt'))

    def test_the_build(self):
        svc = read(BUILD / 'BuildService.java')
        self.assertIn('Importer.writeNup(tmp, inputs, importId(r), r.take, (step, done, total)', svc)
        self.assertIn('Importer.sizes(inputs, importId(r), r.take)', svc, 'what stays out takes no room')
        self.assertIn('out.lastModified() >= newest && holds(out, r, inputs))', svc, 'a .nup made with another choice is not taken for this one')
        self.assertIn('for (File f : r.leftOut()) log("import: left out, a dump folder takes in only what it holds: " + f);', svc, 'a dump folder: the files it leaves out in the log (#2494)')
        self.assertIn('shadersLeftOut(r, dump) + r.leftOutNote()', svc, 'and on the ready message')
        q = read(BUILD / 'BuildQueue.java')
        self.assertIn('r.take = FileChoice.parse(flag[1]);', q)
        self.assertIn('append(r.take.all() ? "" : " " + r.take)', q)
        self.assertIn('r.take = s.take;', read(UI / 'Library.java'), 'the request from the page, Build all, Resume, Try anyway and the control interface')

    def test_the_build_area(self):
        g = read(UI / 'GameSheet.java')
        for words in ('"No update" + "\\nThe base game, "', '"Pick a file…"', '"DLC that goes in"', '"Add a file…"', '"Left out by you"', '"Imports the game files again first"'):
            self.assertIn(words, g, words)
        self.assertIn('setMultiChoiceItems(labels, in, (d, w, on) -> in[w] = on)', g)
        self.assertIn('s.take = p.take;', g, 'Import again takes what its plan says')
        self.assertIn('choice(a, t), PeanutsPrefs.roots(a)', g, "Import again's plan knows the choice")
        self.assertIn('if (title.status != LibraryScanner.Status.READY && differs(a, title))', g, 'Build: the .nup that is there does not hold the choice')
        self.assertIn('return GameSheet.found(a, r.title);', read(UI / 'Library.java'), "what was left out is not offered as found")
        self.assertIn('FileChoice.NONE : newest || u.version <= 0 ? FileChoice.ANY : u.version', g, 'the newest found stays automatic')

    def test_a_nup_made_with_another_choice(self):
        """Build asks for the import first; what cannot ask does not build the old .nup instead"""
        lib = read(UI / 'Library.java')
        self.assertIn('|| GameSheet.wouldAsk(a, t) || GameSheet.differs(a, t);', lib, 'Build all leaves it to its page')
        self.assertIn('if (GameSheet.differs(a, t)) { GameSheet.importAgain(', lib, 'Resume')
        self.assertIn('if (GameSheet.differs(a, t)) return new String[] {"refused",', read(UI / 'CtlPort.java'))
        s = read(UI / 'LibraryScanner.java')
        self.assertIn('for (Source u : t.updates) if (u.version == take) return take;', s, 'a version that is not found any more is no choice')

    def test_the_cover(self):
        s = read(UI / 'LibraryScanner.java')
        self.assertIn('Source up = update(c, t);', s, "the cover's version state is the chosen version's")
        self.assertEqual(len(re.findall(r'static Source update\(Context c, Title t\)', s)), 1)
        self.assertIn('return LibraryScanner.update(a, t);', read(UI / 'GameSheet.java'), 'one rule for which update a build takes')


if __name__ == '__main__':
    unittest.main()
