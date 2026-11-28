"""Source-contract checks for the collision ground scan (physground): not a native game integration test.

A column whose rays all miss (collision not streamed in, a fast travel, a region change without a re-level)
must be retried, not dropped for good: dropping it leaves a whole level with no ground barriers in
Minecraft while Death Stranding's own collision sees a floor under Sam.
"""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'ds' / 'src' / 'physground.cpp'


class GroundRetryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding='utf-8')
        cls.frame = cls.source.split('void frame(', 1)[1]

    def test_abandoned_columns_are_retried_not_skipped(self):
        self.assertIn('kRetryMinMs', self.source)
        self.assertIn('kRetryMaxMs', self.source)
        self.assertIn('col.retryAt', self.source)
        # the old permanent skip is gone
        self.assertNotIn('if (col.misses <= -kMaxMisses)\n\t\t\t\tcontinue;', self.frame)
        retry = self.frame.split('else if (col.misses <= -kMaxMisses)', 1)[1].split('}', 1)[0]
        self.assertIn('now < col.retryAt', retry)
        self.assertIn('col.misses = 0;', retry)

    def test_backoff_grows_and_resets_on_success(self):
        miss = self.frame.split('if (std::isnan(top_z))', 1)[1].split('const bool first', 1)[0]
        self.assertIn('col.retryAt = now + col.backoff;', miss)
        self.assertIn('col.backoff * 2', miss)
        ok = self.frame.split('const bool first = !col.done;', 1)[1].split('if (first)', 1)[0]
        self.assertIn('col.backoff = unsigned(kRetryMinMs);', ok)

    def test_successful_column_still_refreshes_near_sam(self):
        self.assertIn('kRefreshRadius', self.source)
        self.assertIn('col.band', self.source)
        self.assertIn('kBandShift', self.source)


class GroundBarrierProtectionTests(unittest.TestCase):
    """The host's ground barriers are the DS terrain copied in: the player must not be able to dig them."""

    @classmethod
    def setUpClass(cls):
        cls.bridge = (ROOT / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'WorldBridge.java').read_text(encoding='utf-8')
        cls.init = (ROOT / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'Passthrough.java').read_text(encoding='utf-8')

    def test_break_is_cancelled_on_our_barriers(self):
        self.assertIn('public static boolean isGroundBarrier(final BlockPos pos)', self.bridge)
        self.assertIn('return barriers.contains(pos);', self.bridge)
        self.assertIn('PlayerBlockBreakEvents.BEFORE.register(', self.init)
        registered = self.init.split('PlayerBlockBreakEvents.BEFORE.register(', 1)[1].split(';', 1)[0]
        self.assertIn('!WorldBridge.isGroundBarrier(pos)', registered)

    def test_player_blocks_stay_breakable(self):
        # only our own barriers are protected; anything the player built keeps normal creative behaviour
        self.assertIn('import net.fabricmc.fabric.api.event.player.PlayerBlockBreakEvents;', self.init)
        self.assertNotIn('isGroundBarrier(state', self.init)


class GroundSurfaceHeightTests(unittest.TestCase):
    """The ground copy must carry Death Stranding's measured surface, not a whole block rounded over it."""

    @classmethod
    def setUpClass(cls):
        cls.phys = (ROOT / 'ds' / 'src' / 'physground.cpp').read_text(encoding='utf-8')
        cls.bridge = (ROOT / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'WorldBridge.java').read_text(encoding='utf-8')
        cls.block = (ROOT / 'mc' / 'src' / 'main' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'GroundBlock.java').read_text(encoding='utf-8')

    def test_host_sends_the_surface_cell_and_sixteenths(self):
        self.assertIn('int surfTop = int(std::floor(surf));', self.phys)
        self.assertIn('int surf16 = int(std::lround((surf - surfTop) * 16.0));', self.phys)
        self.assertIn('%s%d,%d,%d,%d,%d", columns.empty() ? "" : ",", x, z, n, surfTop, surf16', self.phys)

    def test_whole_block_rounding_is_gone(self):
        # the old nearest-block rounding put the block top up to a metre over the real surface
        self.assertNotIn('std::floor(top_z + y_off + 0.5)) - 1;\n\t\t\t\n', self.phys)

    def test_mod_places_a_partial_block_for_the_surface(self):
        self.assertIn('while (i + 4 < data.length)', self.bridge)
        self.assertIn('topY = data[i + 3], top16 = data[i + 4];', self.bridge)
        self.assertIn('setValue(GroundBlock.HEIGHT, top16)', self.bridge)
        self.assertIn('GroundBlock.BLOCK', self.bridge)

    def test_ground_block_is_partial_invisible_and_unbreakable(self):
        self.assertIn('IntegerProperty.create("height", 1, 15)', self.block)
        self.assertIn('Shapes.box(0.0, 0.0, 0.0, 1.0, i / 16.0, 1.0)', self.block)
        self.assertIn('strength(-1.0F)', self.block)
        self.assertIn('protected VoxelShape getCollisionShape', self.block)
        self.assertIn('protected VoxelShape getShape', self.block)
        # renders nothing: an empty model, or the ground shows as purple blocks
        model = (ROOT / 'mc' / 'src' / 'main' / 'resources' / 'assets' / 'passthrough' / 'models' / 'block' / 'ground.json')
        self.assertTrue(model.is_file())
        self.assertIn('"elements": []', model.read_text(encoding='utf-8'))
        states = (ROOT / 'mc' / 'src' / 'main' / 'resources' / 'assets' / 'passthrough' / 'blockstates' / 'ground.json')
        text = states.read_text(encoding='utf-8')
        for h in range(1, 16):
            self.assertIn(f'"height={h}"', text)

    def test_ground_is_replaced_rather_than_built_upon(self):
        # A block placed on the host's ground lands in the cell under the crosshair (snow-layer behaviour) instead
        # of floating one cell above it, and the target frame follows.
        self.assertIn('.replaceable()', self.block)
        report = (ROOT / 'mc' / 'src' / 'client' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'client' / 'AimReport.java').read_text(encoding='utf-8')
        self.assertIn('canBeReplaced() ? at : at.relative(hit.getDirection())', report)

    def test_attacking_the_ground_is_not_forwarded(self):
        # Left-clicking the ground used to start a break the server refuses: dig sound plus the block flickering
        # out and back. The client does not forward that attack at all.
        client = (ROOT / 'mc' / 'src' / 'client' / 'java' / 'dev' / 'rehan' / 'passthrough' / 'client' / 'ClientInput.java').read_text(encoding='utf-8')
        guard = client.split('GroundBlock.isGround(minecraft.level.getBlockState(hit.getBlockPos()))', 1)[1]
        self.assertIn('return;', guard.split('}', 1)[0])
        self.assertIn('public static boolean isGround(final BlockState state)', self.block)

    def test_ground_is_not_reported_back_as_a_minecraft_block(self):
        solid = self.bridge.split('static boolean solidForHost', 1)[1].split('}', 1)[0]
        self.assertIn('!state.is(GroundBlock.BLOCK)', solid)


if __name__ == '__main__':
    unittest.main()
