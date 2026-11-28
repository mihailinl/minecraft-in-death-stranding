#pragma once
// Shared by every add-on's main: guarded features and the guarded camera/Sam read.
// Every feature that calls into the game runs under guard::run: a fault switches that feature off
// instead of letting DS's crash handler end the game (see guard.h).
#include "game.h"
#include "guard.h"
#include <windows.h>

struct Feature
{
	const char *name;
	bool broken;
};

template <class F>
void guarded(Feature &feature, F &&f)
{
	if (!feature.broken && !guard::run(feature.name, f))
		feature.broken = true;
}

/// The camera read retries after a fault (pointers are briefly stale while the game loads).
class SnapshotReader
{
public:
	void read(game::Snapshot &snap)
	{
		if (GetTickCount64() < m_pausedUntil)
		{
			snap.ok = false;
			return;
		}
		if (!guard::run("camera read", [&snap] { game::read(snap); }))
		{
			snap.ok = false;
			m_pausedUntil = GetTickCount64() + 2000;
		}
	}

private:
	ULONGLONG m_pausedUntil = 0;
};
