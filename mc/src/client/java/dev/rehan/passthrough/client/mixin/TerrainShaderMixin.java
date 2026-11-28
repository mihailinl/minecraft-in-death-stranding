package dev.rehan.passthrough.client.mixin;

import com.mojang.renderpearl.api.pipeline.ShaderType;
import dev.rehan.passthrough.TerrainCoverage;
import net.minecraft.resources.Identifier;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/** Repair terrain cutout coverage at compilation, without replacing shader assets or altering translucent passes. */
@Mixin(targets = "net.minecraft.client.renderer.ShaderManager$Configs")
abstract class TerrainShaderMixin {
	@Inject(method = "getShader", at = @At("RETURN"), cancellable = true)
	private void passthrough$terrainCoverage(final Identifier id, final ShaderType type,
		final CallbackInfoReturnable<String> cir) {
		if (type == ShaderType.FRAGMENT && id.toString().equals("minecraft:core/terrain")) {
			cir.setReturnValue(TerrainCoverage.patch(cir.getReturnValue()));
		}
	}
}
