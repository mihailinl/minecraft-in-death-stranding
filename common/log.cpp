#include "log.h"
#include <windows.h>
#include <share.h>
#include <cstdarg>
#include <cstdio>

namespace
{
	FILE *g_log = nullptr;
	uint64_t g_frame = 0;
}

namespace addon_log
{
	void open(const wchar_t *file_name)
	{
		if (g_log != nullptr)
			return;
		wchar_t path[MAX_PATH];
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		wchar_t *slash = wcsrchr(path, L'\\');
		if (slash == nullptr)
			return;
		wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), file_name);
		// Readers stay allowed (_SH_DENYNO): the log is the only live diagnostic and the
		// running game must not lock it against inspection.
		g_log = _wfsopen(path, L"a", _SH_DENYNO);
	}

	void close()
	{
		if (g_log)
			std::fclose(g_log);
		g_log = nullptr;
	}

	void next_frame()
	{
		++g_frame;
	}

	uint64_t frame()
	{
		return g_frame;
	}
}

void logf(const char *fmt, ...)
{
	if (g_log == nullptr)
		return;
	SYSTEMTIME t;
	GetLocalTime(&t);
	std::fprintf(g_log, "%02d:%02d:%02d.%03d f%llu ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long long)g_frame);
	va_list args;
	va_start(args, fmt);
	std::vfprintf(g_log, fmt, args);
	va_end(args);
	std::fputc('\n', g_log);
	std::fflush(g_log);
}
