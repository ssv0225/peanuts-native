"""The stack-free x18 CSEL rewrite (nxnative 0b5fd602, issue #2623): no guest stack spill, same selected value, same flags.

Sunshine's pitch resampler frees sp while its phase table is live below it; a scratch save at [sp-16, sp) overwrote the last phase entries. The rewrite
must load K18 through the destination and a dead temporary instead.
"""
import ast
from itertools import combinations
from pathlib import Path
import re
import struct
import sys
import unittest

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import nso_asm

md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
md.detail = True
PATCH_BASE, KEY_PAGE = 0x10000, 0x20000
KEY_INDEX = {k: i for i, k in enumerate(('K18', 'KTLS', 'KTLR', 'KGATE'))}
scope = dict(vars(nso_asm), re=re, struct=struct, combinations=combinations, md=md, TARGET='android',
             patch=bytearray(), PATCH_BASE=PATCH_BASE, KEY_PAGE_OFF=KEY_PAGE, KEY_INDEX=KEY_INDEX, fix=[], dis=None)
functions = {'select_x18', 'select_scratch', 'site_select', 'here', 'emit', 'emit_key_addr', 'emit_slot_addr', 'emit_tp', 'MOVX',
             'num', 'regs_in', 'regset'}
constants = {'SELECT_READS', 'SELECT_WRITES'}
tree = ast.parse((TOOLS / 'patch_nso.py').read_text())
nodes = [n for n in tree.body
         if isinstance(n, ast.FunctionDef) and n.name in functions
         or isinstance(n, ast.Assign) and any(isinstance(t, ast.Name) and t.id in constants for t in n.targets)]
exec(compile(ast.Module(body=nodes, type_ignores=[]), str(TOOLS / 'patch_nso.py'), 'exec'), scope)

SITE = 0x1000
GT, LE = 12, 13


def csel(rd, rn, rm, cond):
    return 0x1A800000 | (1 << 31) | (cond << 12) | (rm << 16) | (rn << 5) | rd   # 64-bit CSEL


def decode(word, at=0):
    return next(md.disasm(struct.pack('<I', word), at))


class Select(unittest.TestCase):
    def setUp(self):
        scope['patch'] = bytearray()

    def test_recognises_x18_select(self):
        ins = decode(csel(11, 11, 18, GT))
        self.assertEqual(scope['select_x18'](ins), (11, 11, GT, True))   # gt selects x11 (the other source)
        ins = decode(csel(5, 18, 6, GT))
        self.assertEqual(scope['select_x18'](ins), (5, 6, LE, True))     # gt selects x18, so the other arm is le
        self.assertIsNone(scope['select_x18'](decode(csel(18, 1, 2, GT))))   # destination is x18
        self.assertIsNone(scope['select_x18'](decode(csel(3, 18, 18, GT))))  # both sources x18

    def test_block_never_touches_the_guest_stack(self):
        ins = decode(csel(11, 11, 18, GT), SITE)
        start = scope['site_select'](ins, (11, 11, GT, True), 13)
        words = struct.unpack('<%dI' % (len(scope['patch']) // 4), bytes(scope['patch']))
        text = ' ; '.join(f'{d.mnemonic} {d.op_str}' for d in md.disasm(bytes(scope['patch']), start))
        self.assertNotIn('sp', text)                       # no stp/ldp/str/ldr against sp
        self.assertEqual(start, PATCH_BASE)
        # the conditional branch picks the other arm, which is the last instruction here (mov x11, x11 needs no move)
        first = decode(words[0], start)
        self.assertEqual(first.mnemonic, 'b.gt')
        self.assertEqual(first.operands[-1].imm, start + 4 * (len(words) - 1))
        last = decode(words[-1], start + 4 * (len(words) - 1))
        self.assertEqual((last.mnemonic, last.op_str), ('b', '#0x%x' % (SITE + 4)))
        self.assertIn('mrs', text)
        self.assertIn('ldr x11, [x13]', text)

    def test_32bit_form_zero_extends(self):
        ins = decode(csel(5, 18, 6, GT) & ~(1 << 31), SITE)   # csel w5, w18, w6, gt
        self.assertEqual(scope['select_x18'](ins), (5, 6, LE, False))
        start = scope['site_select'](ins, (5, 6, LE, False), 13)
        text = ' ; '.join(f'{d.mnemonic} {d.op_str}' for d in md.disasm(bytes(scope['patch']), start))
        self.assertIn('ldr w5, [x13]', text)                  # zero-extends the K18 low word
        self.assertIn('mov w5, w6', text)                     # the other arm, also 32-bit

    def test_other_register_arm_moves(self):
        ins = decode(csel(5, 18, 6, GT), SITE)                # gt selects x18, so the other arm moves x6 into x5
        start = scope['site_select'](ins, (5, 6, LE, True), 13)
        text = ' ; '.join(f'{d.mnemonic} {d.op_str}' for d in md.disasm(bytes(scope['patch']), start))
        self.assertIn('mov x5, x6', text)
        self.assertNotIn('sp', text)

    def test_dead_temporary_needs_a_write_before_any_read(self):
        # mov x9, x1 ; ret  -> x9 is written before it is read on the only path
        prog = {SITE + 4: decode(0xAA0103E9), SITE + 8: decode(0xD65F03C0)}
        self.assertEqual(scope['select_scratch'](SITE, prog, SITE + 0x40, 11), 9)
        # add x0, x9, #1 ; ret -> x9 is read first, so it is never chosen (another dead register may be)
        prog = {SITE + 4: decode(0x91000520), SITE + 8: decode(0xD65F03C0)}
        self.assertNotEqual(scope['select_scratch'](SITE, prog, SITE + 0x40, 11), 9)
        # ldr x9, [x9] reads x9 as its address: not a proof
        prog = {SITE + 4: decode(0xF9400129), SITE + 8: decode(0xD65F03C0)}
        self.assertNotEqual(scope['select_scratch'](SITE, prog, SITE + 0x40, 11), 9)
        # read on one branch only: the intersection rejects it
        prog = {SITE + 4: decode(0xB4000060), SITE + 8: decode(0x91000520), SITE + 12: decode(0xD65F03C0)}   # cbz x0, +0xc ; add x0, x9, #1 ; ret
        self.assertNotEqual(scope['select_scratch'](SITE, prog, SITE + 0x40, 11), 9)
        # an unrelated instruction gives no proof at all
        prog = {SITE + 4: decode(0x94000000), SITE + 8: decode(0xD65F03C0)}   # bl
        self.assertIsNone(scope['select_scratch'](SITE, prog, SITE + 0x40, 11))


if __name__ == '__main__':
    unittest.main()
