#pragma once
// Pure TNT-bridge policy: tested deterministically in ds/tests/tnt_bridge_policy_test.cpp.
// Everything is derived from the 2026-11-08 verified cargo tests (test panel + external read-only probes):
//   - DS weapon damage on ordinary cargo hits CONTENTS: pistol/rifle -100..-120 per hit, blasts -96..-648
//   - gradual environmental wear appeared as -12..-36 chunks and never larger in one observed step
//   - container (coating) condition stayed untouched in every observed weapon and environmental change
//   - recycled cargo-manager rows briefly carry placeholder/garbage positions; carried cargo teleports wholesale
// The bridge never calls DS code: priming happens purely in Minecraft via the link's cmd message.
#include <cmath>
#include <cstdint>
#include <cstring>

namespace tnt_bridge_policy
{
	constexpr uint32_t kCeramicsHash = 320493965; // ordinary Ceramics (160): the only type whose damage semantics are verified
	constexpr float kMinDropUnits = 60.0f;        // between two sweeps: hits were >= 96, wear steps were <= 36
	constexpr double kMaxDistanceM = 40.0;        // priming window around Sam (the >60 m activation question stays open)
	constexpr double kMaxPositionJitterM = 1.0;   // more movement than this between sweeps: carried/replaced, do not aim there
	constexpr unsigned kBaseSweeps = 5;           // warming-up sweeps after (re)settle; their changes only re-baseline
	constexpr unsigned kParcelCooldownMs = 1500;  // one primed TNT per parcel per cooldown, however many hits land
	constexpr unsigned kSelfBlastMs = 7000;       // drops on a parcel within this window after its own prime are that
	                                              // TNT's detonation on it (fuse ~4 s + margin), absorbed, not re-primed
	constexpr unsigned kWindowMs = 2000;
	constexpr unsigned kMaxPrimedPerWindow = 8;   // global throttle so a blast into a heap cannot spam Minecraft
	constexpr unsigned kMaxPrimedPerSweep = 2;
	constexpr double kImmediateM = 3.0;  // a blast this near damage-qualifies the parcel: it detonates at once
	constexpr unsigned kTripFuseMs = 150; // short visual beat from a tripped armed block to its detonation
	constexpr float kArmedTripDrop = 25.0f;   // armed helper trip: any real hit drop; gradual wear maxed at -24 per sweep pair
	constexpr float kInstantDropUnits = 90.0f; // weapon/explosive-class drops (gun -100..-120, blasts -96..) = instant boom
	                                          // smaller chunks light the 80-tick burn (a melee hit "lights the fuse")
	constexpr unsigned kArmedHelperSpawnMs = 12000; // helper identification timeout after the creation queue
	constexpr double kHitTouchM = 2.0; // a damage-free hit this close to Sam is his grab/bump, never a round
	constexpr unsigned kHelperLateMs = 60000; // a record arriving after its cell stopped waiting is still claimed
	constexpr double kHelperFindM = 4.0; // helper identification/exclusion radius around the armed block
	constexpr size_t kHelperItemBytes = 0x70;
	constexpr unsigned kMaxLabelAliases = 8192; // bounded session roots; covers the native cargo table, not just three item instances
	constexpr unsigned kLabelRetryPasses = 64; // initial fast retries, then rate-limited retries while ownership remains valid
	constexpr double kHelperCarriedM = 0.5;    // the pinned parcel inside this radius of its block is still standing there
	constexpr double kHelperCarriedFarM = 6.0; // a carried parcel rides within this distance of Sam (rejects recycled rows)
	constexpr unsigned kHelperAwayMs = 120;    // sustained departure from the block centre before it counts as picked up
	                                          // (short: the parcel leaving its block IS the pickup; the position gates
	                                          // already exclude placeholder reads, and 400 ms read as a lag after grabbing)
	constexpr unsigned kHelperLostMs = 500;    // sustained body/identity loss before the cell is rebuilt
	constexpr unsigned kHelperRebindMs = 5000; // a surviving record with no body this long gets one fresh helper
	constexpr unsigned kMaxHelperRelinks = 3;  // fresh helpers one cell may spawn after a link loss (then it is left to Minecraft)
	constexpr unsigned kCarriedTntSettleMs = 700; // a carried TNT reading stable this long is resting somewhere
	constexpr double kCarriedTntSamGapM = 0.75;  // and that resting spot counts as Sam's HANDS until he is this far away
	constexpr double kCarriedTntSettleM = 0.5;   // reference drift allowed across the settle window
	constexpr unsigned kBodySettleMs = 400;      // a helper's body must stay the same this long before it is pinned
	constexpr unsigned kPutDownRestMs = 400;     // a put-down parcel's own body is still this long before it is pinned
	constexpr double kCarriedTntRestM = 0.8;    // a put-down bag rests within this height above its own support

	// The label is asserted on every ready pass of the LINKED branch (a pass after the link was made):
	// never inside the same pass that discovered the record, and always after owned identity was confirmed.

	// DSGameBaggageListItem: preserve the freshly constructed native object header (0..0x1f),
	// copy the original item payload, and change ONLY its LocalizedName reference. Ref ownership
	// is managed by the native caller, not this pure byte-layout operation.
	inline void copy_helper_label_payload(void *dest, const void *source, uintptr_t localized_name)
	{
		auto *out = static_cast<unsigned char *>(dest);
		const auto *in = static_cast<const unsigned char *>(source);
		std::memcpy(out + 0x20, in + 0x20, kHelperItemBytes - 0x20);
		std::memcpy(out + 0x20, &localized_name, sizeof(localized_name));
	}

	/// The Minecraft block cell whose bottom sits at the parcel's mapped ground level: MC y is the DS ground z and the
	/// re-leveled barrier surface aligns to whole blocks, so floor() keeps the block flush with the surface the cargo sits on.
	inline void block_cell(const double mc[3], int out[3])
	{
		out[0] = int(std::floor(mc[0]));
		out[1] = int(std::floor(mc[1]));
		out[2] = int(std::floor(mc[2]));
	}

	struct Sample
	{
		bool present = false;
		uint32_t name = 0;
		uint32_t actor = 0;
		uintptr_t resource = 0;
		int index = -1;
		double pos[3] = {};
		double contents = 0.0, coating = 0.0;
	};

	inline bool finite_pos(const double p[3])
	{
		return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
	}

	inline bool same_helper(const Sample &s, int row, uint32_t actor, uintptr_t resource)
	{
		return s.present && s.index == row && s.actor == actor && s.resource == resource
			&& resource > 0x10000 && s.name == kCeramicsHash;
	}

	/// Helper identity that also holds while (or after) the record's item pointer was deliberately
	/// swapped for our display alias, or when the game wrote its own item pointer back over it.
	inline bool same_helper_labelled(const Sample &s, int row, uint32_t actor, uintptr_t original, uintptr_t labelled)
	{
		if (!s.present || s.index != row || s.actor != actor || s.name != kCeramicsHash)
			return false;
		return original > 0x10000
			&& (s.resource == original || (labelled != 0 && s.resource == labelled));
	}

	/// True while a parcel's own primed TNT could still be airborne or detonating on it (fuse 80 ticks ≈ 4 s,
	/// plus link/server latency and sweep cadence): damage seen in this window on this very parcel is absorbed.
	inline bool within_self_blast(unsigned long long last_primed, unsigned long long now)
	{
		return last_primed != 0 && now - last_primed < kSelfBlastMs;
	}

	/// Armed-block detonation style per qualifying contents drop: weapon/explosive-sized chunks are a
	/// strike - the block blows at once; anything smaller (a melee-sized hit) only lights the burn,
	/// which Minecraft's own fuse then carries to the same explosion.
	inline bool instant_hit_drop(double drop)
	{
		return drop >= double(kInstantDropUnits);
	}

	/// Inverse of to_minecraft for a block cell: the DS position of the cell's centre.
	inline void ds_from_minecraft(int bx, int by, int bz, float y_offset, double out[3])
	{
		out[0] = double(bx) + 0.5;
		out[1] = -(double(bz) + 0.5);
		out[2] = double(by) + 0.5 - double(y_offset);
	}

	/// A blast that close drops at least the hit threshold on the parcel: it lights with no standing phase.
	inline bool detonate_immediately(double distance)
	{
		return distance <= kImmediateM;
	}

	inline double dist2(const double a[3], const double b[3])
	{
		const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
		return dx * dx + dy * dy + dz * dz;
	}

	inline bool within(const double a[3], const double b[3], double max_metres)
	{
		const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
		return dx * dx + dy * dy + dz * dz <= max_metres * max_metres;
	}

	/// A parcel lying inside a block's own 1 m cell (centre given in DS coordinates, z up). Generous below:
	/// a helper reloaded after a restart settles toward the floor of its cell (0.88 m below centre seen).
	inline bool in_block_cell(const double pos[3], const double centre[3])
	{
		return finite_pos(pos) && std::fabs(pos[0] - centre[0]) <= 0.5 && std::fabs(pos[1] - centre[1]) <= 0.5
			&& pos[2] - centre[2] >= -1.0 && pos[2] - centre[2] <= 0.5;
	}

	/// Sam picking the pinned helper up is the only way its position can leave the block it was
	/// pinned to (motions are static and the bridge rewrote them there). No upper bound: a carried
	/// parcel can leave the block's neighbourhood in a single pass (running, a vehicle, a hitch),
	/// and treating that as "no verdict" is what stranded a block under a parcel Sam already held.
	/// The caller debounces this over kHelperAwayMs and requires carried_with_sam.
	inline bool carried_pickup(const double pos[3], const double centre[3])
	{
		return finite_pos(pos) && !within(pos, centre, kHelperCarriedM);
	}

	/// A picked-up record stays on Sam: cargo in his hands or on his back rides within a couple of
	/// metres of him. A record that jumped across the map is a recycled row or a placeholder read,
	/// never his hands, so it must not remove a block.
	inline bool carried_with_sam(const double pos[3], const double sam[3])
	{
		return finite_pos(pos) && within(pos, sam, kHelperCarriedFarM);
	}

	/// Sam has set a carried TNT parcel down (or it otherwise came to a rest off his body): stable for
	/// the settle window, no longer in his near field, and RESTING on its support — cargo still in his
	/// hands rides well above whatever is beneath it, which is what separates a held parcel from a
	/// put-down one (melee swings can move a held parcel far from his centre, so distance alone is not
	/// enough).
	inline bool carried_dropped(bool stable, unsigned long long stable_since, unsigned long long now,
		bool apart_from_sam, bool resting_on_support)
	{
		return stable && stable_since != 0 && now - stable_since >= kCarriedTntSettleMs && apart_from_sam
			&& resting_on_support;
	}

	/// A weapon/explosive hit: a contents drop of at least kMinDropUnits between two sweeps of the same record.
	/// Coating-only changes (armour absorption, container wear) carry no hit signal; gains and identical states do not either.
	inline bool damage_event(const Sample &prev, const Sample &now, uint32_t helper = kCeramicsHash)
	{
		if (!(prev.present && now.present) || prev.name != helper || now.name != helper)
			return false;
		if (prev.resource != now.resource) // the slot went to a different object; the old one's pending damage is void
			return false;
		if (!std::isfinite(prev.contents) || !std::isfinite(now.contents))
			return false;
		return prev.contents - now.contents >= double(kMinDropUnits);
	}

	/// DS(x,y,z) -> Minecraft(x, z + yOffset, -y), the exact inverse of host.h's documented mapping
	/// (host.cpp's to_ds: MC -> DS {x, -z, y - yOffset}).
	inline void to_minecraft(const double ds[3], float y_offset, double out[3])
	{
		out[0] = ds[0];
		out[1] = ds[2] + double(y_offset);
		out[2] = -ds[1];
	}

	/// Global throttle: at most kMaxPrimedPerWindow unlocks per rolling kWindowMs. Refusals stamp nothing.
	struct Throttle
	{
		unsigned long long stamps[kMaxPrimedPerWindow] = {};
		unsigned used = 0;

		bool allow(unsigned long long now)
		{
			unsigned k = 0;
			for (unsigned i = 0; i < used; ++i)
				if (now - stamps[i] < kWindowMs)
					stamps[k++] = stamps[i];
			used = k;
			if (used >= kMaxPrimedPerWindow)
				return false;
			stamps[used++] = now;
			return true;
		}
	};

	/// Minecraft-blast contents damage on one cargo record: linear falloff, full destruction at the centre,
	/// scaled by the record's own contents maximum (a zero maximum is DS's "not this kind of cargo", no damage).
	/// Blocks (1 m) and DS metres are 1:1 (host.h), so the Minecraft explosion radius applies directly.
	inline double blast_drop(uint32_t contents_max, double distance, double radius)
	{
		if (contents_max == 0)
			return 0.0;
		if (!(radius >= 1.0) || !(distance >= 0.0) || distance >= radius)
			return 0.0;
		double drop = std::round(double(contents_max) * (1.0 - distance / radius));
		if (drop < 1.0)
			return 0.0;
		return drop;
	}
}
