"""gen_arm32_bridges.py: per-parameter size_t/uint64_t variant signatures, HLE_FORCE_BIG hooks and AAPCS32 8-byte struct sret ('R')."""
import importlib.util
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location('gen_arm32_bridges', REPO / 'dm/tools/gen_arm32_bridges.py')
assert spec is not None and spec.loader is not None
gb = importlib.util.module_from_spec(spec); spec.loader.exec_module(gb)


class GenArm32BridgesTest(unittest.TestCase):
    def test_nvn_separate_handles_are_structs_only_on_return(self):
        for kind in ('Texture', 'Sampler'):
            handle = f'NVNseparate{kind}Handle'
            self.assertEqual(gb.classify_ret(handle), 'R')
            self.assertEqual(gb.classify_param(handle + ' h', f'nvnCommandBufferBindSeparate{kind}', 3), 'l')
        self.assertEqual(gb.classify_ret('NVNtextureHandle'), 'l')

    def test_mount_system_data_keeps_u64_id_in_j_variant(self):
        m = '_ZN2nn2fs15MountSystemDataEPKcNS_3ncm12SystemDataIdEPvm'
        params = ['const char *name', 'uint64_t id', 'void *cache', 'size_t sz']
        arg_chs = [gb.classify_param(p, m, i) for i, p in enumerate(params)]
        self.assertEqual(arg_chs, ['P', 'l', 'P', 'i'])
        variants = dict(gb.arm32_mangled_variants(m, params, arg_chs))
        self.assertEqual(
            variants['_ZN2nn2fs15MountSystemDataEPKcNS_3ncm12SystemDataIdEPvj'],
            ['P', 'l', 'P', 'i'],
        )

    def test_query_system_data_cache_size_keeps_u64_id(self):
        m = '_ZN2nn2fs29QueryMountSystemDataCacheSizeEPmNS_3ncm12SystemDataIdE'
        params = ['size_t *out', 'uint64_t id']
        arg_chs = [gb.classify_param(p, m, i) for i, p in enumerate(params)]
        self.assertEqual(arg_chs, ['Z', 'l'])
        variants = dict(gb.arm32_mangled_variants(m, params, arg_chs))
        self.assertEqual(
            variants['_ZN2nn2fs29QueryMountSystemDataCacheSizeEPjNS_3ncm12SystemDataIdE'],
            ['Z', 'l'],
        )

    def test_pointer_to_pointer_inputs_are_p_and_declared_out_params_are_q(self):
        reg = '_ZN5movie7Decoder20RegisterClientEventsEPNS_13DecoderEventsE'
        self.assertEqual([gb.classify_param(p, reg, i) for i, p in enumerate(['void *self', 'void **ev'])], ['P', 'P'])
        commit = '_ZN2nn2fs6CommitEPKPKci'
        self.assertEqual([gb.classify_param(p, commit, i) for i, p in enumerate(['const char *const *names', 'int count'])], ['P', 's'])
        profane = '_ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKDsm'
        self.assertEqual([gb.classify_param(p, profane, i) for i, p in enumerate(
            ['void *self', 'uint32_t *out', 'unsigned mask', 'const void **words', 'uint64_t n'])], ['P', 'P', 'i', 'P', 'l'])
        self.assertEqual(gb.classify_param('void *const *gs', '_ZN2nn5audio18StartOutputStreamsEPKPNS0_16OutputStreamTypeEi', 0), 'P')
        self.assertEqual(gb.classify_param('NVNtexture *const *t', 'nvnWindowBuilderSetTextures', 2), 'P')
        self.assertEqual(gb.classify_param('const NVNtexture *const *ct', 'nvnCommandBufferSetRenderTargets', 2), 'P')
        self.assertEqual(gb.classify_param('void **out', '_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE', 0), 'Q')
        self.assertEqual(gb.classify_param('void **res', '_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_', 3), 'Q')
        self.assertEqual(gb.classify_param('void **ev', '_ZN2nn3web17OfflineWebSession5StartEPPNS_2os15SystemEventTypeERKNS0_22ShowOfflineHtmlPageArgE', 1), 'Q')

    def test_sret_u64_struct_returns(self):
        self.assertEqual(gb.classify_ret('uint64_t', '_ZN2nn2oe18GetDesiredLanguageEv'), 'R')
        self.assertEqual(gb.classify_ret('uint64_t', '_ZN2nn8settings12LanguageCode4MakeENS0_8LanguageE'), 'R')
        self.assertEqual(gb.classify_ret('int64_t', '_ZN2nn4time19StandardSteadyClock3nowEv'), 'R')
        self.assertEqual(gb.classify_ret('uint64_t', '_ZN2nn6applet23GetAppletResourceUserIdEv'), 'l')

    def test_strip_c_comments_keeps_literals_and_newlines(self):
        src = 'HLE_FORCE_BIG("m", "why ) // kept", int, f, int x, // gone, )\n int y) /* gone2, ) */'
        stripped = gb.strip_c_comments(src)
        self.assertNotIn('gone', stripped)
        self.assertIn('"why ) // kept"', stripped)
        self.assertIn('int x, \n int y)', stripped)

    def test_hle_force_big_hooks_are_emitted_as_forced_bridges(self):
        with tempfile.TemporaryDirectory() as d:
            out_h = Path(d) / 'arm32_bridges_gen.h'
            subprocess.run(
                [sys.executable, str(REPO / 'dm/tools/gen_arm32_bridges.py'), str(out_h)],
                capture_output=True, text=True, check=True,
            )
            entries = {}
            for line in out_h.read_text().splitlines():
                m = re.match(r'    \{ "([^"]+)", (NULL|"[^"]+"), "([^"]+)", NULL, (\d) \},', line)
                if m:
                    entries[m.group(1)] = (
                        None if m.group(2) == 'NULL' else m.group(2)[1:-1],
                        m.group(3),
                        int(m.group(4)),
                    )
        expected = {
            '_ZN2nn2oe25TryPopNotificationMessageEPj': (None, 'i:P', 1),
            '_ZN2nn2oe21TryPopLaunchParameterEPjPvj': (
                '_ZN2nn2oe21TryPopLaunchParameterEPmPvm', 'i:ZPi', 1),
            '_ZN2nn2oe14ExecuteProgramEiPKvj': ('_ZN2nn2oe14ExecuteProgramEiPKvm', 'v:sPi', 1),
            '_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE': (None, 'v:s', 1),
            '_ZN2nn2oe38GetDefaultDisplayResolutionChangeEventEPNS_2os11SystemEventE': (None, 'v:P', 1),
            '_ZN2nn5codec34ExecuteHardwareOpusDecoderDecodingEPNS0_30HardwareOpusDecoderManagerTypeE': (
                None, 'i:P', 1),
            '_ZN5movie7Decoder20RegisterClientEventsEPNS_13DecoderEventsE': (None, 'i:PP', 1),
        }
        for name, entry in expected.items():
            self.assertEqual(entries.get(name), entry, name)


if __name__ == '__main__':
    unittest.main()
