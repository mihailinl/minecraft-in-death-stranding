package dev.rehan.passthrough;

import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.zip.ZipFile;
import org.junit.Test;

/** Regression check against the actual Minecraft shader, not a substitute fixture. */
public final class TerrainCoverageTest {
	@Test
	public void preservesOtherPassesAndRepairsCutoutCoverage() throws Exception {
		if (TerrainCoverage.patch(null) != null) {
			throw new AssertionError("Missing shader must remain missing");
		}
		try (ZipFile jar = new ZipFile(Path.of(System.getProperty("passthrough.test.minecraftJar")).toFile())) {
			String original = new String(jar.getInputStream(jar.getEntry("assets/minecraft/shaders/core/terrain.fsh")).readAllBytes(), StandardCharsets.UTF_8);
			String patched = TerrainCoverage.patch(original);
			if (!patched.contains("#if defined(ALPHA_CUTOUT) && !defined(OIT_ACCUMULATE)\n")) {
				throw new AssertionError("Coverage repair must be restricted to non-translucent cutout passes");
			}
			String prefix = patched.substring(0, patched.indexOf("// DSMC:"));
			if (!prefix.contains("discard;") || !patched.contains("executeAlphaOnlyPhase(gl_FragCoord.z, color.a);")) {
				throw new AssertionError("Cutout discard and translucent alpha-only pass must be preserved");
			}
			if (!TerrainCoverage.patch(patched).equals(patched)) {
				throw new AssertionError("Shader patch must be idempotent");
			}
		}
		for (String invalid : new String[] {"", "fragColor = calculateFinalColor(color);", "#ifdef ALPHA_CUTOUT"}) {
			try {
				TerrainCoverage.patch(invalid);
				throw new AssertionError("Unsupported shader was accepted");
			} catch (IllegalStateException expected) {
				// Shader changes must not silently bypass the repair.
			}
		}
		System.out.println("Terrain coverage regression checks passed");
	}
}
