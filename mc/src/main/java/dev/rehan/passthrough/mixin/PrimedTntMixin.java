package dev.rehan.passthrough.mixin;

import dev.rehan.passthrough.Passthrough;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.EntityType;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.entity.item.PrimedTnt;
import net.minecraft.world.level.Explosion;
import net.minecraft.world.level.Level;
import net.minecraft.world.phys.Vec3;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * A TNT block lit in place (redstone, fire, flint and steel, a neighbouring blast) stays exactly where its block was.
 * Vanilla gives it a random hop (+0.2 up, +-0.02 sideways) and gravity, and the blast that chain-lit it pushes it
 * further: in DS that read as the block vanishing and a lit one reappearing beside it. The bridge's own summons are
 * already motionless with NoGravity; this makes vanilla priming match them.
 */
@Mixin(PrimedTnt.class)
abstract class PrimedTntMixin extends Entity {
	PrimedTntMixin(final EntityType<?> type, final Level level) {
		super(type, level);
	}

	@Inject(method = "<init>(Lnet/minecraft/world/level/Level;DDDLnet/minecraft/world/entity/LivingEntity;)V", at = @At("TAIL"))
	private void passthrough$stayInPlace(final Level level, final double x, final double y, final double z,
		final LivingEntity owner, final CallbackInfo ci) {
		if (Passthrough.active) {
			this.setDeltaMovement(Vec3.ZERO);
			this.setNoGravity(true); // DS pile terrain often has no Minecraft ground under the block
		}
	}

	/** Lit TNT takes no damage from blasts anyway; this only stops other explosions from shoving it off its cell. */
	@Override
	public boolean ignoreExplosion(final Explosion explosion) {
		return Passthrough.active || super.ignoreExplosion(explosion);
	}
}
