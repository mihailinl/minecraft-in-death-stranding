"""Source-contract checks for automatic startup; not native game integration tests."""
from pathlib import Path
import unittest


SOURCE = Path(__file__).resolve().parents[2] / 'ds' / 'src' / 'tnt_bridge.cpp'
ROOT = Path(__file__).resolve().parents[2]


class AutomaticTntStartupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding='utf-8')
        cls.frame = cls.source.split('\tvoid frame(const game::Snapshot &snap)', 1)[1].split('\tvoid overlay()', 1)[0]

    def test_no_manual_activation_gate(self):
        self.assertNotIn('g_enabled', self.source)
        self.assertNotIn('g_resetPending', self.source)
        self.assertNotIn('Checkbox("Enable TNT bridge"', self.source)
        self.assertIn('helper_pass(snap);', self.frame)
        self.assertIn('sweep(snap);', self.frame)

    def test_readiness_precedes_ignition(self):
        pump = self.frame.index('pump_ignitions();')
        for gate in ('if (!snap.ok', 'if (!host::connected()', 'if (mgr == 0)',
                     'if (mgr != g_manager || epoch != g_epoch)', 'reset_context("sampling gap")'):
            self.assertLess(self.frame.index(gate), pump)

    def test_idle_reset_does_not_log_every_frame(self):
        reset = self.source.split('\t\tvoid reset_context(const char *why)', 1)[1].split('\t\tuint64_t fnv', 1)[0]
        self.assertIn('if (hadState)', reset)
        self.assertIn('g_lastSweep = 0;', reset)
        self.assertIn('g_frameDiv = 0;', reset)

    def test_helper_followups_run_before_damage_frame_divider(self):
        self.assertLess(self.frame.index('helper_pass(snap);'), self.frame.index('if (++g_frameDiv'))
        self.assertLess(self.frame.index('if (!host::connected()'), self.frame.index('helper_pass(snap);'))

    def test_rename_asserts_every_pass_and_pickup_removes_block(self):
        helper = self.source.split('\t\tvoid helper_pass(const game::Snapshot &snap)', 1)[1].split('\t\tvoid pump_ignitions()', 1)[0]
        linked = helper.split('if (cell.phase == HelperPhase::linked)', 1)[1].split('if (cell.phase == HelperPhase::arm)', 1)[0]
        discovery = helper.split('if (cell.phase == HelperPhase::waiting)', 1)[1]
        # Rename immediately after unique discovery (also for a late-arriving record); raw labeling
        # still validates the live item.
        link = self.source.split('\t\tvoid link_helper_locked(', 1)[1].split('\t\tbool fresh_helper(', 1)[0]
        self.assertIn('link_helper_locked(cell, candidates[0], "helper linked");', discovery)
        self.assertIn('link_helper_locked(*owner, c, "late helper linked");', self.source)
        self.assertIn('label_assert(cell, c);', link)
        self.assertLess(link.index('cell.helperResource = label_source_of(c.resource);'), link.index('label_assert(cell, c);'))
        self.assertNotIn('cell.linkedFrame = g_readyFrame;', discovery)
        self.assertNotIn('label_helper(cell);', helper)  # the one-shot rename is gone
        self.assertNotIn('helper_label_due', self.source)
        self.assertNotIn('labelPending', self.source)
        # identity must survive both sides of the deliberate alias swap, so a game-side item
        # rewrite repairs (re-assert) instead of reading as identity loss
        self.assertIn('same_helper_labelled(', self.source)
        # assert runs on every ready linked pass; the carry-off verdict precedes any other native work
        self.assertIn('label_assert(cell, cur);', linked)
        self.assertLess(linked.index('carried_pickup(cur.pos, centre)'), linked.index('label_assert(cell, cur);'),
            'a picked-up TNT is settled before any other native helper work')
        waiting = discovery.split('// carry-off cells', 1)[0]
        self.assertNotIn('HelperPhase::carried', waiting)  # carry-off is only decided in the linked pass
        self.assertNotIn('carried_pass(snap', waiting)    # put-down adoption may not preempt the armed pass
        self.assertIn('carried_pass(snap, now, mgr);', helper)
        # repositioning: the put-down adopts the SAME record (no second spawn) and places the block
        self.assertIn('setblock %d %d %d %s', self.source)      # block id comes from the definition
        self.assertIn('cell.definition->block', self.source)
        self.assertIn('physics::kLayerPlayerLegIK', self.source) # put-down bottoms anchor to the walkable support surface
        self.assertIn('physics::kLayerRayVsStatic', self.source) # second lane: the real terrain, not the collision copy
        self.assertIn('put-down anchor for row', self.source)    # the chosen anchor is logged with its source
        self.assertIn('still in hand', self.source)              # a held bag (above its support) never re-arms
        self.assertIn('kCarriedTntRestM', self.source)           # the drop gate is the support-height test
        self.assertIn('ground::lookup(', self.source)            # scan-cached columns outrank the ray
        self.assertIn('cell.phase = HelperPhase::linked;', self.source.split('carried_pass(const game::Snapshot', 1)[1])
        # every detonation removes the TNT record: armed trip and an explosion while carried both
        # go through the one watched deletion
        self.assertIn('delete_tnt_record_locked(resource, actor, row, why, definition);', self.source)
        self.assertIn('exploded while carried', self.source)

    def test_label_transients_back_off_without_permanent_abandonment(self):
        label = self.source.split('void label_assert(', 1)[1].split('// Resolve ONLY', 1)[0]
        self.assertNotIn('labelBlocked', self.source)
        self.assertIn('now < cell.labelRetryAt', label)
        self.assertIn('cell.labelRetryAt = now + 1000;', label)
        self.assertIn('cell.labelAttempt = 0;', label)
        policy = (SOURCE.parent / 'tnt_bridge_policy.h').read_text(encoding='utf-8')
        self.assertIn('kMaxLabelAliases = 8192;', policy)

    def test_weapon_class_detonation(self):
        # ranged-class hits (gun drops, MC arrows) fire at once; melee-class (small drops, MC melee) light the burn
        self.assertIn('ig.staged ? "" : ",fuse:1"', self.source)
        self.assertIn("trippedRows.insert({row, !tnt_bridge_policy::instant_hit_drop(drop)})", self.source)
        self.assertIn("bool on_tnt_attack_hit(void *entity, bool ranged)", self.source)
        self.assertIn('ranged ? "Minecraft ranged weapon" : "Minecraft melee", !ranged', self.source)
        # damage.cpp routes MC melee (staged) and MC ranged (instant) hits into the bridge
        damage = (Path(__file__).resolve().parents[2] / 'ds' / 'src' / 'damage.cpp').read_text(encoding='utf-8')
        self.assertIn('tnt_bridge::on_tnt_attack_hit(h.entity, false)', damage)
        self.assertIn('tnt_bridge::on_tnt_attack_hit(h.entity, true)', damage)

    def test_lit_tnt_summoned_on_its_own_cell(self):
        # "%d.5" puts block -2011's TNT at -2011.5, the centre of block -2012: one block over on negative axes
        self.assertNotIn('%d.5', self.source)
        self.assertIn('double(ig.x) + 0.5, ig.y, double(ig.z) + 0.5', self.source)

    def test_every_ammo_hit_reaches_armed_tnt(self):
        # Non-lethal rounds never damage cargo; their hit event still reaches the cargo handler 0x2c6d8c0.
        hook = self.source.split('\t\tvoid install_cargo_hit_hook()', 1)[1].split('\t\tstd::vector<uintptr_t> take_hit_entities', 1)[0]
        self.assertIn('constexpr uintptr_t kCargoHitHandlerRva = 0x2c6d8c0;', self.source)
        self.assertIn('constexpr uintptr_t kHitEventVtableRva = 0x3d07e38;', self.source)
        # patched only after the whole handler and the event constructor match this build
        self.assertIn('fnv(handler, 0x6d) != 0x1dd6e6d00ffca2c2ull', hook)
        self.assertIn('std::memcmp(handler, kCargoHitPrologueBytes, kCargoHitPrologue) != 0', hook)
        self.assertLess(hook.index('std::memcmp(handler, kCargoHitPrologueBytes'), hook.index('VirtualProtect'))
        # the detour only notes the hit and always runs the game's own handler
        detour = self.source.split('\t\tvoid cargo_hit_detour(void *entity, void *event)', 1)[1].split('\t\t///', 1)[0]
        self.assertIn('g_cargoHitOriginal(entity, event);', detour)
        # a hit without contents damage lights the fuse; a damaging hit keeps the contents verdict
        self.assertIn('trippedRows.insert({arm.helper, true}).second', self.source)
        self.assertIn('"hit without cargo damage lit the fuse"', self.source)

    def test_pickup_repair(self):
        # A parcel leaving its block must always take the block with it, and a lost helper must never
        # leave a silent block standing (that block could not be shot from DS).
        handler = self.source.split('void helper_pass(', 1)[1].split('void carried_pass(', 1)[0]
        self.assertIn('void carry_off(ArmedCell &cell, const Sample &cur)', self.source)
        self.assertIn('carry_off(cell, cur);', handler)
        self.assertIn('carry_off(cell, again);', handler)   # body change = the game handing Sam the parcel
        self.assertIn('remove_bridge_block(cell);', self.source)
        self.assertIn('void rearm_or_drop(ArmedCell &cell, const char *why)', self.source)
        # A shot re-realizes the helper: rebuild its cube on the SAME record instead of spawning a
        # second parcel (which left the block with a detector that never got a hit cube).
        self.assertIn('rebuilding its hit cube on the same record', handler)
        self.assertIn('rearm_or_drop(cell, "helper body never returned")', handler)
        self.assertIn('kHelperRebindMs', handler)
        self.assertNotIn('"helper body/identity changed"', self.source)
        # A helper record destroyed by the hit detonates its block: no silent re-arm, no deletion
        # of a record that already left (the row may even belong to other cargo now).
        self.assertIn('destroyedHelpers.push_back(cell.helper);', handler)
        self.assertIn('trip_armed_locked(it, tripAt, "helper cargo destroyed", false);', handler)
        self.assertIn('it->deleteAttempted = true;', handler)
        self.assertIn('kHelperAwayMs', handler)             # sustained departure, not a one-frame band
        self.assertIn('kHelperLostMs', handler)             # debounced body loss
        self.assertIn('carried_with_sam(', handler)         # a carried parcel rides with Sam
        # pickup removal is unconditional: the block is only the parcel's anchor
        carry = self.source.split('void carry_off(', 1)[1].split('/// The linked helper can no longer', 1)[0]
        self.assertIn('remove_bridge_block(cell);', carry)
        self.assertNotIn('placedByBridge', carry)
        # a put-down block belongs to the bridge, so its cell removes it when the helper is lost
        self.assertIn('cell.placedByBridge = true;', self.source)
        rearm = self.source.split('void rearm_or_drop(', 1)[1].split('void drain_retired_cubes(', 1)[0]
        self.assertIn('remove_bridge_block(cell);', rearm)
        self.assertIn('HelperPhase::unsure', rearm)
        self.assertIn('kMaxHelperRelinks', rearm)

    def test_helper_shot_rebuilds_or_detonates(self):
        # Regression: shooting the standing block's helper point-blank changed the parcel's body;
        # the bridge re-armed a fresh helper, which never realized a hit cube, so later shots did
        # nothing. The record that survives must keep its identity and get a rebuilt cube; a record
        # that is destroyed must fire its block.
        helper = self.source.split('\t\tvoid helper_pass(const game::Snapshot &snap)', 1)[1].split('\t\tvoid pump_ignitions()', 1)[0]
        linked = helper.split('if (cell.phase == HelperPhase::linked)', 1)[1].split('if (cell.phase == HelperPhase::arm)', 1)[0]
        self.assertIn('else if (stillOurs)', linked)
        self.assertIn('cell.physicsAttempted = false;', linked)  # fit_helper rebuilds motion/transform/cube
        self.assertIn('cell.hitCube = havokbox::spawn_owned(', self.source)
        self.assertIn('destroyedHelpers', linked)
        self.assertIn('trip_armed_locked(it, tripAt, "helper cargo destroyed", false);', helper)
        policy = (SOURCE.parent / 'tnt_bridge_policy.h').read_text(encoding='utf-8')
        self.assertIn('kHelperRebindMs = 5000;', policy)

    def test_resync_reannounces_standing_tnt_blocks(self):
        # The host's armed state does not survive a restart or level change; onBlockChanged only
        # reports new placements. The resync scan must re-announce standing TNT so it re-arms.
        bridge = (SOURCE.parents[2] / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'WorldBridge.java').read_text(encoding='utf-8')
        sync = bridge.split('public static void sync(', 1)[1].split('static void glide(', 1)[0]
        # The resync scans every solid cargo block (TNT included) and re-announces it.
        self.assertIn('solidForHost(level, p, state)', sync)
        self.assertIn('knownCargoBlocks.put(p.immutable(), id)', sync)
        self.assertIn('announceCargo(p, id)', sync)
        self.assertIn('flush(s);', sync)

    def test_orphan_helper_is_retired_before_replacement(self):
        # A surviving record with no usable body used to be replaced without deleting it: the old
        # parcel stayed in the world, became physical on the block and looked like a second helper.
        helper = self.source.split('\t\tvoid helper_pass(const game::Snapshot &snap)', 1)[1].split('\t\tvoid pump_ignitions()', 1)[0]
        tail = helper.split('kHelperRebindMs', 1)[1]
        rebind = tail.split('// else: wait for the cargo', 1)[0]
        self.assertIn('delete_tnt_record_locked(cell.helperResource, cell.helperActor, cell.helper,', rebind)
        self.assertLess(rebind.index('delete_tnt_record_locked('), rebind.index('rearm_or_drop(cell'))
        self.assertIn('bool retiring = false;', rebind)
        self.assertIn('if (retiring)', rebind)
        self.assertIn('HelperPhase::unsure', rebind)  # no replacement when the old record cannot be retired
        self.assertNotIn('g_helperRows.erase(cell.helper);', rebind)  # the guard stays until deletion is verified
        watch = self.source.split('for (auto dit = g_deletes.begin()', 1)[1].split('const float yOff', 1)[0]
        verified = watch.split('if (!mgr || !s.present)', 1)[1]
        self.assertIn('g_helperRows.erase(dit->index);', verified)
        self.assertIn('g_armedContents.erase(dit->index);', verified)

    def test_dynamic_helper_body_is_repinned(self):
        # A hit can hand the same record a DYNAMIC body: it must be frozen and moved back to the
        # block instead of being left to settle on top of the TNT as a second-looking parcel.
        self.assertIn('bool helper_pinned(uintptr_t body, const double centre[3])', self.source)
        self.assertIn("p + 0x5c) == 3", self.source)
        self.assertIn('helper_pinned(cell.body, centre)', self.source)
        repin = self.source.split('helper_pinned(cell.body, centre)', 1)[1].split('label_assert', 1)[0]
        self.assertIn('cell.physicsAttempted = false;', repin)
        self.assertIn('re-pinning the same record', self.source)

    def test_tnt_block_lit_outside_the_bridge_does_not_double(self):
        # Priming with flint and steel removes the Minecraft TNT at once; the bridge used to still think the
        # block was armed, so the blast damaged its helper, the sweep tripped the block and lit a SECOND TNT
        # while the parcel survived as Sam's cargo. The block leaving is now news.
        header = (ROOT / 'ds' / 'src' / 'tnt_bridge.h').read_text(encoding='utf-8')
        self.assertIn('void on_block_removed(int x, int y, int z);', header)
        impl = self.source.split('void on_block_removed_impl(', 1)[1].split('\n\t\t}', 1)[0]
        self.assertIn('consume_own_removal(x, y, z)', impl)  # the bridge's own removals keep their parcel
        self.assertIn('g_ignitions.erase(it)', impl)         # no second blast from a pending ignition
        self.assertIn('delete_tnt_record_locked(resource, actor, row, "its block was destroyed", definition)', impl)
        self.assertIn('erase_carried(row)', impl)  # a carried parcel is untracked with its block
        # both places that put a block out record it, so pickup/put-down and normal detonation still work
        self.assertIn('note_own_removal(cell.x, cell.y, cell.z)', self.source)
        self.assertIn('note_own_removal(ig.x, ig.y, ig.z)', self.source)

    def test_mod_reports_and_host_parses_the_block_leaving(self):
        bridge = (ROOT / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'WorldBridge.java').read_text(encoding='utf-8')
        self.assertIn('knownCargoBlocks.remove(pos)', bridge)
        self.assertIn('{\\"t\\":\\"blockcargoremoved\\",\\"pos\\":[%d,%d,%d]}', bridge)
        host = (ROOT / 'ds' / 'src' / 'host.cpp').read_text(encoding='utf-8')
        self.assertIn('m.find("\\"t\\":\\"blockcargoremoved\\"")', host)
        self.assertIn('tnt_bridge::on_block_removed(', host)

    def test_parcel_tint_removed(self):
        # The screen-space red parcel tint was removed: no bridge feed, no dsmc slots, no shader pass.
        header = (Path(__file__).resolve().parents[2] / 'ds' / 'src' / 'tnt_bridge.h').read_text(encoding='utf-8')
        self.assertNotIn('tnt_marks', header)
        self.assertNotIn('TntMark', header)
        bridge = (Path(__file__).resolve().parents[2] / 'ds' / 'src' / 'tnt_bridge.cpp').read_text(encoding='utf-8')
        self.assertNotIn('TntMark', bridge)
        dsmc = (Path(__file__).resolve().parents[2] / 'ds' / 'src' / 'dsmc.cpp').read_text(encoding='utf-8')
        self.assertNotIn('TntRect', dsmc)
        self.assertNotIn('tnt_bridge::tnt_marks', dsmc)
        shader = (Path(__file__).resolve().parents[2] / 'ds' / 'shaders' / 'DSMC_Debug.fx').read_text(encoding='utf-8')
        self.assertNotIn('TntRect', shader)
        self.assertNotIn('tnt_tint', shader)
        # the hurt flash it reused stays: only the parcel tint went away
        self.assertIn('hurt_flash(uv, FlashRect0, FlashZ0, c)', shader)


if __name__ == '__main__':
    unittest.main()
