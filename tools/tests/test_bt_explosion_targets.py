"""Contracts for supplemental BT targeting; not a substitute for an in-game health test."""
import os
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]


class BtExplosionTargetsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (ROOT / 'ds/src/damage.cpp').read_text(encoding='utf-8')

    def test_bt_registries_supplement_ai_query_before_damage(self):
        blast = self.source.split('// TNT\n', 1)[1].split('// Minecraft\'s fire rules', 1)[0]
        self.assertLess(blast.index('in_radius_raw('), blast.index('append_bts_raw('))
        self.assertLess(blast.index('append_bts_raw('), blast.index('hurt(found[i]'))
        self.assertIn('g_blasts.push_front(b);', blast)
        self.assertIn('++b.bt_waits <= 30', blast)
        self.assertIn('if (hurt(found[i]', blast)

    def test_snapshot_locks_are_nonblocking_and_released(self):
        for acquire, release in (('TryEnterCriticalSection(lock)', 'LeaveCriticalSection(lock)'),
                                 ('TryAcquireSRWLockShared(lock)', 'ReleaseSRWLockShared(lock)')):
            self.assertIn(acquire, self.source)
            self.assertRegex(self.source, r'__finally\s*\{\s*' + re.escape(release))
        self.assertIn('entry[0xf0] == 0', self.source)
        self.assertIn('fn<FnActorEntity>(kActorEntity)(handles[i])', self.source)

    def test_supplemental_targets_require_bt_class_and_range(self):
        helper = self.source.split('void append_bt(', 1)[1].split('bool append_catchers(', 1)[0]
        self.assertIn('classify_raw(entity) != Kind::BT', helper)
        self.assertIn('blast_targets_policy::within_radius', helper)
        self.assertIn('blast_targets_policy::append_unique', helper)

    def test_bt_tnt_uses_environmental_origin_and_checks_calculated_damage(self):
        self.assertIn('kMakeAttack)(blast ? nullptr : instigator, attack)', self.source)
        self.assertIn('blast_targets_policy::configure_explosion(info, *blast)', self.source)
        self.assertIn('f.explosion = kind == Kind::BT && src == Source::Tnt && blast;', self.source)
        self.assertIn('it->explosion ? &it->blast : nullptr', self.source)
        self.assertIn('fn<FnBloodDamage>(kBloodDamage)(msg, 0)', self.source)
        self.assertIn('g_stats.tnt_bt_engine_damage <= 0.0f', self.source)
        # Receiving a post is not evidence of health loss: sample health after deferred dispatch.
        self.assertIn('sample_bt_health();', self.source)
        self.assertIn('expected_component && component != expected_component', self.source)
        self.assertIn('now - w.tick <= 1500', self.source)

    def test_new_engine_fingerprints_match_installed_build(self):
        # DS_EXE: path to the installed Director's Cut ds.exe; without it the check is skipped
        exe = Path(os.environ.get('DS_EXE', ''))
        if not os.environ.get('DS_EXE') or not exe.is_file():
            self.skipTest('Set DS_EXE to the installed ds.exe to check the fingerprints')
        import pefile
        pe = pefile.PE(str(exe), fast_load=True)
        expected = (0x2a91618, 0x29a775f, 0x2f3f980, 0x22fa980,
                    0x298c2e0, 0x298c8b8, 0x2909b30, 0x29f0f51, 0x2a691e1)
        constants = {'kActorEntity': 0x2f3f980, 'kBloodDamage': 0x298c2e0}
        regions = re.findall(r'\{(0x[0-9a-f]+|kActorEntity|kBloodDamage), (0x[0-9a-f]+), (0x[0-9a-f]+)ull\}', self.source)
        checked = set()
        try:
            for rva, size, hash_text in regions:
                address = constants[rva] if rva in constants else int(rva, 16)
                if address not in expected:
                    continue
                data = pe.get_data(address, int(size, 16))
                self.assertEqual(len(data), int(size, 16))
                value = 0xcbf29ce484222325
                for byte in data:
                    value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
                self.assertEqual(value, int(hash_text, 16), hex(address))
                checked.add(address)
            self.assertEqual(checked, set(expected))
        finally:
            pe.close()


if __name__ == '__main__':
    unittest.main()
