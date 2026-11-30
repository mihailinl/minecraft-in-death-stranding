package dev.rehan.passthrough;

import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import net.minecraft.core.BlockPos;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.server.MinecraftServer;
import net.minecraft.server.level.ServerLevel;
import net.minecraft.server.level.ServerPlayer;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.EquipmentSlot;
import net.minecraft.world.entity.player.Player;
import net.minecraft.world.entity.projectile.FireworkRocketEntity;
import net.minecraft.world.entity.projectile.Projectile;
import net.minecraft.world.entity.projectile.arrow.AbstractArrow;
import net.minecraft.world.item.ItemStack;
import net.minecraft.world.item.Items;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.phys.Vec3;

/** Server-side half: the host's collision as invisible barrier blocks, commands, and events back to the host. */
public final class WorldBridge {
	private static volatile MinecraftServer server;
	/** Barriers we placed (so a reset only removes ours, never the player's builds). */
	private static final Set<BlockPos> barriers = ConcurrentHashMap.newKeySet();
	/** Block changes this tick (server thread only): true = now solid, false = gone. Sent at the end of the tick. */
	private static final Map<BlockPos, Boolean> changes = new LinkedHashMap<>();
	/** While placing or removing the host's own ground: those changes aren't news to the host (server thread only). */
	private static boolean placingGround;
	/** Coordinates we ourselves set to TNT on the bridge's behalf (any thread): one entry per bridge block. */
	private static final Set<BlockPos> ownTntPlacements = ConcurrentHashMap.newKeySet();
	/** User blocks. DS filters by its registry; no duplicated block/helper list in Java. */
	private static final Map<BlockPos, String> knownCargoBlocks = new LinkedHashMap<>();

	private WorldBridge() {
	}

	static void attach(final MinecraftServer s) {
		server = s;
	}

	static void detach() {
		server = null;
		barriers.clear();
		knownCargoBlocks.clear();
		ownTntPlacements.clear();
	}

	public static boolean ready() {
		return server != null;
	}

	static MinecraftServer server() {
		return server;
	}

	/** Columns of solid ground from the host: {x, z, yBottom, yTop, ...} in block coordinates (inclusive). Only air is replaced. */
	public static void solid(final int[] columns) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			ServerLevel level = s.overworld();
			BlockState barrier = Blocks.BARRIER.defaultBlockState();
			BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();
			placingGround = true;
			for (int i = 0; i + 3 < columns.length; i += 4) {
				for (int y = columns[i + 2]; y <= columns[i + 3]; y++) {
					pos.set(columns[i], y, columns[i + 1]);
					if (level.isInWorldBounds(pos) && level.getBlockState(pos).isAir()) {
						level.setBlock(pos, barrier, Block.UPDATE_CLIENTS | Block.UPDATE_KNOWN_SHAPE);
						barriers.add(pos.immutable());
					}
				}
			}

			placingGround = false;
		});
	}

	/**
	 * What the host's collision says each column holds, in the heights it asked:
	 * {x, z, n, topY, top16, (yLo, yHi, solid) x n, ...}. Solid runs become barriers (only air is replaced); the
	 * column's surface cell (topY) then becomes a {@link GroundBlock} of height top16/16 of a block, so the aim
	 * follows Death Stranding's real surface instead of a whole block rounded up over it; in the others, barriers
	 * we put there before are taken away (collision that streamed in late, a structure built or gone).
	 */
	public static void columns(final int[] data) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			ServerLevel level = s.overworld();
			BlockState barrier = Blocks.BARRIER.defaultBlockState();
			BlockState air = Blocks.AIR.defaultBlockState();
			BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();
			placingGround = true;
			int i = 0;
			int columns = 0, added = 0, removed = 0, surfaces = 0;
			while (i + 4 < data.length) {
				int x = data[i], z = data[i + 1], n = data[i + 2], topY = data[i + 3], top16 = data[i + 4];
				i += 5;
				columns++;
				for (int r = 0; r < n && i + 2 < data.length; r++, i += 3) {
					int lo = data[i], hi = data[i + 1];
					boolean solid = data[i + 2] != 0;
					for (int y = lo; y <= hi; y++) {
						pos.set(x, y, z);
						if (!level.isInWorldBounds(pos)) {
							continue;
						}
						if (solid) {
							if (level.getBlockState(pos).isAir()) {
								level.setBlock(pos, barrier, Block.UPDATE_CLIENTS | Block.UPDATE_KNOWN_SHAPE);
								barriers.add(pos.immutable());
								added++;
							}
						} else if (barriers.remove(pos) && isGround(level.getBlockState(pos))) {
							level.setBlock(pos, air, Block.UPDATE_CLIENTS | Block.UPDATE_KNOWN_SHAPE);
							removed++;
						}
					}
				}

				// the measured surface: a partial block whose top face is the height Death Stranding found
				if (top16 >= 1 && top16 <= 15) {
					pos.set(x, topY, z);
					if (level.isInWorldBounds(pos)) {
						BlockState cur = level.getBlockState(pos);
						if (cur.is(Blocks.BARRIER) || cur.is(GroundBlock.BLOCK)) {
							BlockState surface = GroundBlock.BLOCK.defaultBlockState().setValue(GroundBlock.HEIGHT, top16);
							if (cur != surface) {
								level.setBlock(pos, surface, Block.UPDATE_CLIENTS | Block.UPDATE_KNOWN_SHAPE);
								surfaces++;
							}
							barriers.add(pos.immutable());
						}
					}
				}
			}

			placingGround = false;
			colsetMessages++;
			colsetColumns += columns;
			colsetAdded += added;
			colsetRemoved += removed;
			colsetSurfaces += surfaces;
			// DSMC diagnostics: proves whether the host's columns reach the world and put barriers down
			if (colsetMessages % 60 == 0) {
				Passthrough.LOG.info("colset: {} messages, {} columns, {} barriers added, {} removed, {} surfaces, {} live",
					colsetMessages, colsetColumns, colsetAdded, colsetRemoved, colsetSurfaces, barriers.size());
			}
		});
	}

	/** Our own ground: the plain barrier and the partial {@link GroundBlock} that replaced it where it was measured. */
	private static boolean isGround(final BlockState state) {
		return GroundBlock.isGround(state);
	}

	private static int colsetMessages, colsetColumns, colsetAdded, colsetRemoved, colsetSurfaces;

	/**
	 * True for a barrier this bridge placed: Death Stranding's own ground copied into Minecraft. It is not a
	 * Minecraft block the player may dig: breaking it took a hole out of the floor and the next scan put it back,
	 * which is what made the ground feel like an invisible field you could dig into.
	 */
	public static boolean isGroundBarrier(final BlockPos pos) {
		return barriers.contains(pos);
	}

	/** Remove every barrier we placed (e.g. when the host teleports somewhere else). */
	public static void clearSolid() {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			ServerLevel level = s.overworld();
			placingGround = true;
			for (BlockPos pos : barriers) {
				if (isGround(level.getBlockState(pos))) {
					level.setBlock(pos, Blocks.AIR.defaultBlockState(), Block.UPDATE_CLIENTS | Block.UPDATE_KNOWN_SHAPE);
				}
			}

			placingGround = false;
			barriers.clear();
		});
	}

	/** Run a command as the server (op). Results go to the log, not to chat (send_command_feedback is off). */
	public static void command(final String command) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		if (command.startsWith("setblock ") && command.endsWith(" minecraft:tnt")) {
			// the host bridge's own block: remember, so onBlockChanged doesn't announce it back to DS
			final String[] parts = command.split(" ");
			try {
				ownTntPlacements.add(new BlockPos(Integer.parseInt(parts[1]), Integer.parseInt(parts[2]), Integer.parseInt(parts[3])));
			} catch (final NumberFormatException ignored) {
			}
		}
		s.execute(() -> {
			Passthrough.LOG.info("command: {}", command);
			s.getCommands().performPrefixedCommand(s.createCommandSourceStack(), command);
		});
	}

	private static boolean solidForHost(final ServerLevel level, final BlockPos pos, final BlockState state) {
		// the Nether's ground is the host's own ground turned: nothing to collide with that isn't there already
		// (the GTA original left the Nether's ground out: it stood on GTA's own ground. In DS it gets collision too.)
		return !state.isAir() && !state.is(Blocks.BARRIER) && !state.is(GroundBlock.BLOCK)
			&& !state.getCollisionShape(level, pos).isEmpty();
	}

	/** Arrows the host already hit something with (they stay where they hit and aren't reported again). */
	private static final String HIT_TAG = "passthrough_hit";

	/** Every server tick: block changes, and projectiles in flight for the host to trace through its own world. */
	static void tick(final MinecraftServer s) {
		flush(s);
		SamFire.tick(s);
		if (Passthrough.active) {
			reportProjectiles(s.overworld());
		}

		MobWar.tick(s);
		Nether.tick(s);
	}

	/**
	 * Steve's arrows (bow, crossbow) and crossbow fireworks in flight: {"t":"proj","p":[[id,kind,x,y,z],...]}. Mobs'
	 * arrows aren't traced by the host: they hit its people's proxies here.
	 */
	private static void reportProjectiles(final ServerLevel level) {
		StringBuilder b = null;
		for (Entity e : level.getAllEntities()) {
			String kind = null;
			if (!(e instanceof Projectile projectile) || !(projectile.getOwner() instanceof Player)) {
				continue;
			}

			if (e instanceof AbstractArrow arrow && !arrow.entityTags().contains(HIT_TAG) && arrow.getDeltaMovement().lengthSqr() > 1.0E-4) {
				kind = "arrow";
			} else if (e instanceof FireworkRocketEntity rocket && rocket.isShotAtAngle()) {
				kind = "firework"; // not the ones boosting an elytra flight
			}

			if (kind != null) {
				b = b == null ? new StringBuilder("{\"t\":\"proj\",\"p\":[") : b.append(',');
				b.append(String.format(Locale.ROOT, "[%d,\"%s\",%.3f,%.3f,%.3f]", e.getId(), kind, e.getX(), e.getY(), e.getZ()));
			}
		}

		if (b != null) {
			Passthrough.events.accept(b.append("]}").toString());
		}
	}

	/**
	 * The host traced a projectile into something of its own: a firework bursts there; an arrow goes into a person
	 * or car (gone) or sticks where it hit a wall.
	 */
	public static void projectileHit(final int id, final double x, final double y, final double z, final boolean stick) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			ServerLevel level = s.overworld();
			Entity e = level.getEntity(id);
			if (e instanceof FireworkRocketEntity) {
				e.setPos(x, y, z);
				level.broadcastEntityEvent(e, (byte) 17);
				e.discard();
			} else if (e instanceof AbstractArrow) {
				if (stick) {
					e.setPos(x, y, z);
					e.setDeltaMovement(Vec3.ZERO);
					e.setNoGravity(true);
					e.addTag(HIT_TAG);
				} else {
					e.discard();
				}
			}
		});
	}

	/** {"t":"save"}: write the world to disk now (singleplayer has no save-all command); the host calls it before restarts. */
	public static void save() {
		MinecraftServer s = server;
		if (s != null) {
			s.execute(() -> {
				boolean ok = s.saveEverything(false, true, true);
				Passthrough.LOG.info("world saved on host request: {}", ok);
				Passthrough.events.accept("{\"t\":\"saved\",\"ok\":" + ok + "}");
			});
		}
	}

	/** Server thread, from Level.setBlock: remember the change; flushed once per tick. */
	public static void onBlockChanged(final ServerLevel level, final BlockPos pos, final BlockState state) {
		if (!Passthrough.active || level != level.getServer().overworld()) {
			return;
		}

		Nether.onBlockChanged(pos, state);
		if (!placingGround) {
			// Report identity transitions, not block-state-only changes. Host ground/barriers
			// must never produce thousands of cargo parcels. Removal precedes replacement.
			String id = solidForHost(level, pos, state)
				? BuiltInRegistries.BLOCK.getKey(state.getBlock()).toString() : null;
			String previous = knownCargoBlocks.get(pos);
			if (!java.util.Objects.equals(previous, id)) {
				if (previous != null) {
					knownCargoBlocks.remove(pos);
					Passthrough.events.accept(String.format(Locale.ROOT,
						"{\"t\":\"blockcargoremoved\",\"pos\":[%d,%d,%d]}", pos.getX(), pos.getY(), pos.getZ()));
				}
				if (id != null) {
					knownCargoBlocks.put(pos.immutable(), id);
					if (!state.is(Blocks.TNT) || !ownTntPlacements.remove(pos)) {
						announceCargo(pos, id);
					}
				}
			}
			changes.put(pos.immutable(), solidForHost(level, pos, state));
		}
	}

	private static void announceCargo(final BlockPos pos, final String id) {
		Passthrough.events.accept(String.format(Locale.ROOT,
			"{\"t\":\"blockcargo\",\"block\":\"%s\",\"pos\":[%d,%d,%d]}", id, pos.getX(), pos.getY(), pos.getZ()));
	}

	/**
	 * A block that must be solid for the host's player even though it was placed as ground (the Nether's netherrack,
	 * magma, soul sand...: in DS they stand in for the invisible copy of the ground, up to half a block off DS's real
	 * surface, so they get their own collision there). Server thread.
	 */
	static void reportSolid(final BlockPos pos, final boolean solid) {
		changes.put(pos.immutable(), solid);
	}

	/** While on, block changes are the host's own ground being edited (not reported as blocks to collide with). */
	static void quietGround(final boolean on) {
		placingGround = on;
	}

	/** End of each server tick: {"t":"blocks","set":[x,y,z,...],"clear":[x,y,z,...]}. */
	static void flush(final MinecraftServer s) {
		if (changes.isEmpty()) {
			return;
		}

		StringBuilder set = new StringBuilder();
		StringBuilder clear = new StringBuilder();
		for (Map.Entry<BlockPos, Boolean> e : changes.entrySet()) {
			StringBuilder b = e.getValue() ? set : clear;
			BlockPos p = e.getKey();
			b.append(b.isEmpty() ? "" : ",").append(p.getX()).append(',').append(p.getY()).append(',').append(p.getZ());
		}

		changes.clear();
		Passthrough.events.accept("{\"t\":\"blocks\",\"set\":[" + set + "],\"clear\":[" + clear + "]}");
	}

	/** Every solid block within `radius` of the player, as one "blocks" message (the host's props start from this). */
	public static void sync(final int radius) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			ServerLevel level = s.overworld();
			ServerPlayer player = s.getPlayerList().getPlayers().isEmpty() ? null : s.getPlayerList().getPlayers().get(0);
			if (player == null) {
				return;
			}

			BlockPos c = player.blockPosition();
			BlockPos.MutableBlockPos p = new BlockPos.MutableBlockPos();
			int found = 0;
			for (int x = -radius; x <= radius && found < 3000; x++) {
				for (int z = -radius; z <= radius && found < 3000; z++) {
					for (int y = -24; y <= 40; y++) {
						p.set(c.getX() + x, c.getY() + y, c.getZ() + z);
						if (!level.isInWorldBounds(p) || !level.isLoaded(p)) {
							continue;
						}

						BlockState state = level.getBlockState(p);
						if (solidForHost(level, p, state)) {
							String id = BuiltInRegistries.BLOCK.getKey(state.getBlock()).toString();
							knownCargoBlocks.put(p.immutable(), id);
							announceCargo(p, id);
							changes.put(p.immutable(), true);
							found++;
						}
					}
				}
			}

			flush(s);
		});
	}

	/** Elytra on and gliding (creative flight off), launched forward along the look; or back to creative flight. */
	public static void glide(final boolean start, final double speed) {
		MinecraftServer s = server;
		if (s == null) {
			return;
		}

		s.execute(() -> {
			if (s.getPlayerList().getPlayers().isEmpty()) {
				return;
			}

			ServerPlayer player = s.getPlayerList().getPlayers().get(0);
			if (start) {
				player.setItemSlot(EquipmentSlot.CHEST, new ItemStack(Items.ELYTRA));
				player.getAbilities().flying = false;
				player.onUpdateAbilities();
				player.setOnGround(false);
				player.startFallFlying();
				player.setDeltaMovement(player.getLookAngle().scale(speed));
				player.needsSync = true;
			} else {
				player.stopFallFlying();
				player.setItemSlot(EquipmentSlot.CHEST, ItemStack.EMPTY);
				player.getAbilities().flying = true;
				player.onUpdateAbilities();
			}
		});
	}

	/** `source`: what exploded or was blown up, e.g. "tnt", "creeper", "fireball" (a ghast's). */
	public static void onExplosion(final Vec3 center, final float radius, final String source) {
		if (Passthrough.active) {
			Passthrough.events.accept(String.format(Locale.ROOT, "{\"t\":\"explosion\",\"pos\":[%.3f,%.3f,%.3f],\"r\":%.2f,\"src\":\"%s\"}",
				center.x, center.y, center.z, radius, source));
		}
	}
}
