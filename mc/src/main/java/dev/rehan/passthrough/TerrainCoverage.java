package dev.rehan.passthrough;

/** Cutout texels surviving discard cover opaque terrain, even when their filtered texture alpha is fractional. */
public final class TerrainCoverage {
	private static final String OUTPUT = "fragColor = calculateFinalColor(color);";
	private static final String FIX = """
		#if defined(ALPHA_CUTOUT) && !defined(OIT_ACCUMULATE)
		// DSMC: preserve opaque coverage beneath filtered cutout overlays.
		color.a = 1.0;
		#endif
		""";

	private TerrainCoverage() {
	}

	public static String patch(final String source) {
		if (source == null || source.contains("// DSMC: preserve opaque coverage")) {
			return source;
		}
		if (!source.contains("#ifdef ALPHA_CUTOUT") || source.indexOf(OUTPUT) < 0
			|| source.indexOf(OUTPUT) != source.lastIndexOf(OUTPUT)) {
			throw new IllegalStateException("Unsupported terrain fragment shader: cannot safely repair cutout coverage");
		}
		return source.replace(OUTPUT, FIX + OUTPUT);
	}
}
