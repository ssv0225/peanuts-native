"""Keep the AArch32 bridge generator's CLI and output channel in step with the Android host build.

gen_arm32_bridges.py is a generated-header step: the caller passes only the
header path, and status goes to stderr (stdout belongs to callers that emit
xcconfig lines).
"""
from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
GENERATOR = REPO / 'dm/tools/gen_arm32_bridges.py'


class HostHeaders(unittest.TestCase):
    def test_generator_writes_only_the_output_file_and_status_to_stderr(self):
        with tempfile.TemporaryDirectory() as d:
            out_h = Path(d) / 'arm32_bridges_gen.h'
            r = subprocess.run(
                [sys.executable, str(GENERATOR), str(out_h)],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertEqual(r.stdout, '', 'gen_arm32_bridges.py must write status to stderr, not stdout')
            self.assertIn('gen_arm32_bridges:', r.stderr)
            self.assertTrue(out_h.is_file())
            text = out_h.read_text()
            self.assertIn('static const arm32_bridge_ent g_gen_bridges[] = {', text)
            self.assertIn('static const size_t g_ngen_bridges = ', text)

    def test_android_cmake_invokes_generator_with_one_output_argument(self):
        cmake = (REPO / 'android/host/CMakeLists.txt').read_text()
        self.assertIn('set(ARM32_BRIDGES_H ${GEN}/arm32_bridges_gen.h)', cmake)
        self.assertIn('COMMAND ${Python3_EXECUTABLE} ${ROOT}/dm/tools/gen_arm32_bridges.py ${ARM32_BRIDGES_H}', cmake)
        self.assertIn('target_include_directories(${tgt} PRIVATE ${GEN}/${game} ${GEN}', cmake)

    def test_arm32_backend_is_built_by_the_android_cmake(self):
        # The Mac Makefile's rules went when the Mac host did; the Android host globs dm/host/*.c, so hle_arm32.c is in the build there
        cmake = (REPO / 'android/host/CMakeLists.txt').read_text()
        self.assertIn('file(GLOB HOST_C CONFIGURE_DEPENDS ${HOST}/*.c)', cmake)
        self.assertTrue((REPO / 'dm/host/hle_arm32.c').is_file())

    def test_tests_makefile_builds_translator_from_tools_directory(self):
        mk = (REPO / 'dm/host/tests/Makefile').read_text()
        self.assertIn('$(B)/arm32_xlate: ../../tools/arm32_xlate.c ../arm32.h', mk)
        self.assertIn('$(B)/t_arm32_xlate: t_arm32_xlate.c $(ARM32_ASM) ../arm32.h', mk)


if __name__ == '__main__':
    unittest.main()
