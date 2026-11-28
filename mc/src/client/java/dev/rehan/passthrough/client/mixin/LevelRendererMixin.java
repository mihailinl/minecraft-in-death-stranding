package dev.rehan.passthrough.client.mixin;

import dev.rehan.passthrough.Passthrough;
import dev.rehan.passthrough.client.HostState;
import net.minecraft.client.renderer.LevelRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** No vanilla wireframe block outline outside build mode: it reads as a stray cursor in the composite.
 *  The host turns it on for build mode (F6), where it equals the placement cursor. */
@Mixin(LevelRenderer.class)
abstract class LevelRendererMixin {
	@Inject(method = "submitBlockOutline", at = @At("HEAD"), cancellable = true)
	private void passthrough$noOutline(final CallbackInfo ci) {
		if (Passthrough.active && HostState.outlineHidden) {
			ci.cancel();
		}
	}
}
