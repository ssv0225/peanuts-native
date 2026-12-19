"""The offline HTML page session (dm/host/web_page.c) on Linux: dm/host/tests/t_web.c covers the page lookup, hidden and shown starts, messages both ways, the stand-in
after a failure, RequestExit, Finalize, replacing a session, the input hold and late callbacks, without plat.h or AArch64 assembly. The JVM side is test_android_web_pause."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
HOST = REPO / 'dm/host'
CC = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')


@unittest.skipUnless(CC, 'no C compiler')
class WebPageC(unittest.TestCase):
    def test_c(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 't_web'
            assert CC is not None
            subprocess.run([CC, '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I', str(HOST), '-o', str(exe),
                            str(HOST / 'web_page.c'), str(HOST / 'tests/t_web.c')], check=True, capture_output=True, text=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(r.stdout.strip(), 'ok')


if __name__ == '__main__':
    unittest.main()
