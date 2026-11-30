#pragma once
// Shared block cargo lifecycle; only owned Minecraft TNT parcels enter the TNT damage/ignition path.
#include "game.h"

namespace tnt_bridge
{
	/// Once per presented frame (the hook samples the cargo table every kSweepFrameDiv frames).
	void frame(const game::Snapshot &snap);

	/// A Minecraft explosion at DS pos with MC-block radius: damages cargo contents in the radius with
	/// linear falloff (full at the centre), scaled by each record's own contents maximum. Called from
	/// damage.cpp's TNT block under its feature guard; sufficiently damaged parcels near the blast prime
	/// immediately. The drops the TNT bridge later primes as TNT see its policy.
	void on_minecraft_blast(const double ds[3], float radius);

	/// A TNT block the player placed through the build passthrough ({"t":"tntplaced"} from the link):
	/// it joins the bridge and lights after the standard fuse like any primed cargo block.
	void on_player_tnt(int x, int y, int z);
	/// Generic block event. Unregistered identifiers are ignored; registry owns helper and behavior selection.
	void on_player_block(int x, int y, int z, const char *identifier);

	/// The player attacked a TNT block ({"t":"tntignite"} from the link): it lights immediately.
	void on_player_shot_tnt(int x, int y, int z);

	/// The TNT block at that cell is gone without this bridge putting it out ({"t":"tntremoved"}): primed
	/// with flint and steel, broken, or destroyed. Whatever lit it owns the blast, so a pending ignition is
	/// cancelled and the helper cargo (the block's own TNT) is retired instead of surviving as a second one.
	void on_block_removed(int x, int y, int z);

	/// A Minecraft attack contact with an armed TNT's parcel/hitbox (damage.cpp's traces): a ranged
	/// hit detonates the block at once; a melee hit lights the standard fuse (visible burn, then boom).
	/// Returns true when the hit consumed an armed block.
	bool on_tnt_attack_hit(void *entity, bool ranged);

	/// Overlay section: toggle, counters and the last decision text.
	void overlay();
}
