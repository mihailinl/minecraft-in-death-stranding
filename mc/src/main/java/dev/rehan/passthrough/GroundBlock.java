package dev.rehan.passthrough;

import net.minecraft.core.BlockPos;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.core.registries.Registries;
import net.minecraft.core.Registry;
import net.minecraft.resources.Identifier;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.BlockGetter;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockBehaviour;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.block.state.StateDefinition;
import net.minecraft.world.level.block.state.properties.IntegerProperty;
import net.minecraft.world.phys.shapes.CollisionContext;
import net.minecraft.world.phys.shapes.Shapes;
import net.minecraft.world.phys.shapes.VoxelShape;

/**
 * The host's ground in Minecraft, with the height Death Stranding actually measured.
 *
 * <p>The host used to copy its surface as a whole barrier block, rounded to the nearest block boundary: up to a metre
 * too high, so a kerb or a pavement edge stopped Minecraft's crosshair like a wall while Death Stranding's own ray
 * sailed over it. This block's collision (and outline) is the surface height in sixteenths of a block, so the aim
 * follows the real ground. It renders nothing, cannot be broken, and is not reported back as a Minecraft block.
 */
public final class GroundBlock extends Block {
	/** Surface height in sixteenths of a block: 1 (1/16 m) to 15 (15/16 m). A whole block stays a plain barrier. */
	public static final IntegerProperty HEIGHT = IntegerProperty.create("height", 1, 15);

	/**
	 * The collision/outline shape per height. Built before the block is registered: the registry initialises the
	 * default state's shape cache during construction, so a table filled in a later static block reads as null.
	 */
	private static final VoxelShape[] SHAPES = shapes();

	private static VoxelShape[] shapes() {
		VoxelShape[] all = new VoxelShape[16];
		for (int i = 1; i < all.length; i++) {
			all[i] = Shapes.box(0.0, 0.0, 0.0, 1.0, i / 16.0, 1.0);
		}

		return all;
	}

	public static final ResourceKey<Block> KEY = ResourceKey.create(Registries.BLOCK,
		Identifier.fromNamespaceAndPath(Passthrough.ID, "ground"));

	public static final GroundBlock BLOCK = Registry.register(BuiltInRegistries.BLOCK, KEY,
		new GroundBlock(BlockBehaviour.Properties.of().setId(KEY).strength(-1.0F).noOcclusion().replaceable()
			.isViewBlocking((state, level, pos, box) -> false).isSuffocating((state, level, pos) -> false)));

	private GroundBlock(final Properties properties) {
		super(properties);
		registerDefaultState(defaultBlockState().setValue(HEIGHT, 15));
	}

	/** Forces this class (and so the block registration) to run before the first world loads. */
	public static void init() {
	}

	/**
	 * True for the copies of the host's ground: the plain barrier and the partial block that replaced it where
	 * the host measured a surface. Not diggable, not reported back, and replaced (not built upon) when the
	 * player places a block on them, so a block lands where the crosshair is rather than floating a cell up.
	 */
	public static boolean isGround(final BlockState state) {
		return state.is(BLOCK) || state.is(Blocks.BARRIER);
	}

	private static VoxelShape shape(final BlockState state) {
		return SHAPES[state.getValue(HEIGHT)];
	}

	@Override
	protected VoxelShape getShape(final BlockState state, final BlockGetter level, final BlockPos pos, final CollisionContext context) {
		return shape(state);
	}

	@Override
	protected VoxelShape getCollisionShape(final BlockState state, final BlockGetter level, final BlockPos pos, final CollisionContext context) {
		return shape(state);
	}

	@Override
	protected void createBlockStateDefinition(final StateDefinition.Builder<Block, BlockState> builder) {
		builder.add(HEIGHT);
	}
}
