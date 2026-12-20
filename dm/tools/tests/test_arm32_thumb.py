"""The Thumb half of the mixed-mode program executed by t_arm32_xlate.c."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import arm32_thumb as thumb


class Thumb(unittest.TestCase):
    def test_interworking(self):
        text = struct.pack('<9I', 0xe1a0400e, 0xfa000001, 0xe12fff14, 0,
                           0x3001b510, 0xe802f000, 0xbd103004, 0xe2800002, 0xe12fff1e)
        self.assertEqual(list(struct.iter_unpack('<4I', thumb.records(thumb.decode(text)))), [
            (16, 0, 0, 0xe92d4010), (18, 0, 0, 0xe2900001), (20, 2, 4, 28),
            (24, 0, 0, 0xe2900004), (26, 0, 0, 0xe8bd8010),
        ])

    def test_literal_is_not_a_thumb_entry(self):
        self.assertEqual(thumb.decode(struct.pack('<3I', 0xfa000000, 0, 0xe12fff1e)), {})

    def test_thumb_fallback_uses_original_thumb_pc(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            exe = d / 'arm32_xlate'
            subprocess.run([
                'clang', '-O0', '-w', '-o', str(exe),
                str(REPO / 'dm/tools/arm32_xlate.c'),
            ], check=True)
            (d / 'in.text').write_bytes(struct.pack('<16I', *([0xE1A00000] * 16)))
            # A reserved SMML encoding at Thumb pc 0x10 forces the Thumb fallback path.
            records = struct.pack('<4I', 0x10, 0, 0, 0xE750F251)
            subprocess.run(
                [str(exe), '--raw', str(d / 'in.text'), str(d / 'out.tr'), str(d / 'out.idx'), '--thumb'],
                input=records, check=True, capture_output=True,
            )
            code = struct.unpack('<' + 'I' * ((d / 'out.tr').stat().st_size // 4), (d / 'out.tr').read_bytes())
            while code and code[-1] == 0xD503201F:  # NOP padding
                code = code[:-1]
            block = code[-7:]
            self.assertEqual(block[-1], 0xD63F0200)  # blr x16 (fallback trampoline)
            self.assertEqual(block[2], 0x11000000 | (0x10 << 10) | (15 << 5) | 15)  # add w15, w15, #0x10
