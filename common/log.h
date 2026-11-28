#pragma once
// Each add-on's own log next to ds.exe (one line per call, flushed: survives a game crash).
// Every add-on that compiles common/ opens its own file in DllMain (dsmc.log, ds-teleport.log, ...).
#include <cstdint>

void logf(const char *fmt, ...);

namespace addon_log
{
	/// From DllMain: opens <game dir>\<file_name> for appending (readers allowed while the game runs).
	void open(const wchar_t *file_name);
	void close();
	/// Once per presented frame: the frame number every line is stamped with.
	void next_frame();
	uint64_t frame();
}
