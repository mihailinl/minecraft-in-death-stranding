#include "tnt_bridge_policy.h"
#include <cassert>
#include <climits>
#include <limits>

using namespace tnt_bridge_policy;

static Sample full(double contents, double coating = 900.0)
{
	Sample s;
	s.present = true;
	s.name = kCeramicsHash;
	s.actor = 0x6320;
	s.resource = 0x1000000;
	s.pos[0] = 1754.55;
	s.pos[1] = -157.72;
	s.pos[2] = 130.11;
	s.contents = contents;
	s.coating = coating;
	return s;
}

static bool near(const double p[3], double x, double y, double z)
{
	return p[0] == x && p[1] == y && p[2] == z;
}

int main()
{
	// Helper identity accepts the record's item on either side of our deliberate display swap:
	// the source item, or our private alias (and not the alias when none was built).
	{
		Sample s = full(900);
		s.index = 604;
		assert(same_helper_labelled(s, 604, 0x6320, 0x1000000, 0)); // reads the source, no alias yet
		assert(same_helper_labelled(s, 604, 0x6320, 0x1000000, 0x4000000)); // game rewrote our alias back to the owned source
		s.resource = 0x4000000;
		assert(same_helper_labelled(s, 604, 0x6320, 0x1000000, 0x4000000)); // reads our alias
		assert(!same_helper_labelled(s, 604, 0x6320, 0x1000000, 0)); // alias elected but not referenced
		assert(same_helper_labelled(s, 604, 0x6320, 0x5000000, 0x4000000)); // still reads the supplied alias
		s.resource = 0x6000000;
		assert(!same_helper_labelled(s, 604, 0x6320, 0x1000000, 0x4000000)); // neither member of the pair
		s.resource = 0x4000000;
		assert(!same_helper_labelled(s, 605, 0x6320, 0x1000000, 0x4000000));
		assert(!same_helper_labelled(s, 604, 0x6321, 0x1000000, 0x4000000));
		s.name = 42;
		assert(!same_helper_labelled(s, 604, 0x6320, 0x1000000, 0x4000000));
		s.name = kCeramicsHash;
		s.present = false;
		assert(!same_helper_labelled(s, 604, 0x6320, 0x1000000, 0x4000000));
	}

	// Carry-off detection: only Sam can move the pinned parcel, so any sustained departure from the
	// block centre counts, with the near-Sam test rejecting recycled rows and placeholder reads.
	{
		const double centre[3] = {1754.5, -157.5, 130.5};
		double standing[3] = {1754.5, -157.5, 130.5};
		assert(!carried_pickup(standing, centre));
		double nearBy[3] = {1754.4, -157.5, 130.5}; // still pinned: 10 cm
		assert(!carried_pickup(nearBy, centre));
		double held[3] = {1754.9, -157.5, 130.9}; // ~0.78 m teleport away from the block
		assert(carried_pickup(held, centre));
		double acrossRoom[3] = {1756.0, -157.5, 130.5}; // ~1.5 m
		assert(carried_pickup(acrossRoom, centre));
		double far[3] = {1754.5, -157.5, 140.5}; // 10 m: a sprint/vehicle/hitch still counts
		assert(carried_pickup(far, centre));
		double sam[3] = {1754.6, -157.4, 141.0}; // and it is riding with Sam
		assert(carried_with_sam(far, sam));
		double junk[3] = {1754.9, -157.5, 130.9 + 100.0}; // placeholder read across the map: no pickup
		assert(carried_pickup(junk, centre));               // position alone cannot tell it apart...
		assert(!carried_with_sam(junk, centre));            // ...the near-Sam test is what rejects it
		double bad[3] = {1754.9, -157.5, std::numeric_limits<double>::quiet_NaN()};
		assert(!carried_pickup(bad, centre));
		assert(!carried_with_sam(bad, centre));
		assert(kHelperCarriedM < kHelperCarriedFarM);
		assert(kHelperAwayMs > 0 && kHelperAwayMs < kCarriedTntSettleMs); // debounce, not a settle window
		assert(kHelperLostMs > 0 && kMaxHelperRelinks >= 1);
		// A surviving record gets its detector rebuilt in place; only a body-less record is
		// replaced, and only after a much longer grace period than the loss debounce.
		assert(kHelperRebindMs > kHelperLostMs && kHelperRebindMs <= 15000);
	}

	// Put-down detection for carried TNT: rested long enough, away from Sam's body, AND resting on
	// its own support — a held parcel rides about a metre above whatever is under it.
	{
		assert(carried_dropped(true, 1000, 1000 + kCarriedTntSettleMs, true, true));
		assert(!carried_dropped(true, 1000, 1000 + kCarriedTntSettleMs - 1, true, true));  // too soon after the rest
		assert(!carried_dropped(true, 1000, 1000 + kCarriedTntSettleMs, false, true));     // still in Sam's hands
		assert(!carried_dropped(false, 1000, 1000 + kCarriedTntSettleMs, true, true));     // still moving
		assert(!carried_dropped(true, 0, 1000, true, true));                               // no rest has begun
		assert(!carried_dropped(true, 1000, 1000 + kCarriedTntSettleMs, true, false));     // hovering above its support
		// hands/back readings stay inside the Sam gap; the pickup band is the tighter of the two radii
		assert(kCarriedTntSamGapM > kHelperCarriedM);
		assert(kCarriedTntRestM > 0.0 && kCarriedTntRestM < 1.2); // separates a resting bag from a held one
	}

	// Label retry budget and alias capacity guard are sane.
	assert(kLabelRetryPasses >= kBaseSweeps);
	assert(kMaxLabelAliases >= 0x1E98); // no three-source ceiling within the native cargo table
	// The cosmetic alias must leave the source, native destination header, cargo hash,
	// physical resource and all numeric payload fields unchanged. Only LocalizedName differs.
	{
		unsigned char source[kHelperItemBytes], saved[kHelperItemBytes], alias[kHelperItemBytes];
		for (size_t i = 0; i < kHelperItemBytes; ++i)
		{
			source[i] = static_cast<unsigned char>(i * 3 + 1);
			alias[i] = 0xa5;
		}
		std::memcpy(saved, source, sizeof(source));
		const uintptr_t name = 0x123456789abcdef0ULL;
		copy_helper_label_payload(alias, source, name);
		assert(std::memcmp(source, saved, sizeof(source)) == 0);
		for (size_t i = 0; i < 0x20; ++i)
			assert(alias[i] == 0xa5);
		uintptr_t got = 0;
		std::memcpy(&got, alias + 0x20, sizeof(got));
		assert(got == name);
		assert(std::memcmp(alias + 0x28, source + 0x28, kHelperItemBytes - 0x28) == 0);
	}
	// Native body/cube ownership requires the exact helper, not a recycled row or nearby cargo.
	{
		Sample s = full(900);
		s.index = 604;
		assert(same_helper(s, 604, 0x6320, 0x1000000));
		assert(!same_helper(s, 605, 0x6320, 0x1000000));
		assert(!same_helper(s, 604, 0x6321, 0x1000000));
		assert(!same_helper(s, 604, 0x6320, 0x2000000));
		s.present = false;
		assert(!same_helper(s, 604, 0x6320, 0x1000000));
		s.present = true;
		s.name = 42;
		assert(!same_helper(s, 604, 0x6320, 0x1000000));
		s.name = kCeramicsHash;
		s.resource = 0;
		assert(!same_helper(s, 604, 0x6320, 0));
	}
	// damage_event: the verified hit sizes prime, wear sizes do not, coating-only changes never do.
	assert(damage_event(full(900), full(800)));  // pistol/l rifle hit (-100/-120 observed)
	assert(damage_event(full(900), full(0)));    // an explosive draining the whole parcel
	assert(damage_event(full(900), full(839.99))); // 60.01-unit drop counts
	assert(damage_event(full(900), full(840)));    // exactly 60 counts (>=, boundary assert)
	assert(!damage_event(full(900), full(840.01))); // below the 60-unit threshold
	assert(!damage_event(full(900), full(864)));   // 36 units: the largest observed wear step, refused
	assert(!damage_event(full(800), full(900))); // gains are not hits
	assert(!damage_event(full(800), full(800))); // no change
	{
		Sample a = full(900), b = full(900);
		b.coating = 0;
		assert(!damage_event(a, b)); // coating-only: no
	}
	{
		Sample a = full(900), b = full(800);
		a.name = 4242;
		assert(!damage_event(a, b)); // wrong cargo type: unverified semantics, refused
	}
	{
		Sample a = full(900), b = full(800);
		b.present = false;
		assert(!damage_event(a, b)); // record left the table
	}
	{
		Sample a = full(900), b = full(800);
		b.resource = 0x2000000;
		assert(!damage_event(a, b)); // the slot became a different object mid-event
	}
	{
		Sample a = full(900), b = full(800);
		b.contents = std::numeric_limits<double>::quiet_NaN();
		assert(!damage_event(a, b)); // a garbage read is never a hit
	}

	// position gates
	{
		const double a[3] = {1754.55, -157.72, 130.11};
		const double b[3] = {1754.56, -157.72, 130.11}; // 1 cm drift: stable
		assert(within(a, b, kMaxPositionJitterM));
		const double c[3] = {1754.55, -157.72, 131.2}; // >= 1 m: a carried/replaced record
		assert(!within(a, c, kMaxPositionJitterM));
		const double sam[3] = {1755.49, -158.57, 129.87};
		assert(within(a, sam, kMaxDistanceM));
		const double far[3] = {sam[0] + kMaxDistanceM + 1.0, sam[1], sam[2]};
		assert(!within(far, sam, kMaxDistanceM));
		const double bad[3] = {99.63, 100.64, std::numeric_limits<double>::quiet_NaN()};
		assert(!finite_pos(bad));
	}

	// DS -> Minecraft is the documented inverse (host.h: MC(x,y,z) -> DS(x, -z, y - yOffset))
	{
		double ds[3] = {1754.55, -157.72, 130.11}, mc[3];
		to_minecraft(ds, 0.0f, mc);
		assert(near(mc, 1754.55, 130.11, 157.72));
		to_minecraft(ds, 2.5f, mc);
		assert(near(mc, 1754.55, 132.61, 157.72)); // yOffset enters MC y only
	}
	{
		double mc[3];
		to_minecraft(full(1).pos, 0.0f, mc);
		assert(near(mc, 1754.55, 130.11, 157.72));
	}

	// throttle: window refills, refusals stamp nothing
	{
		Throttle t;
		assert(t.allow(0));
		for (unsigned i = 1; i < kMaxPrimedPerWindow; ++i)
			assert(t.allow(i)); // stamps 0..7 inside the rolling window
		assert(!t.allow(8));
		assert(!t.allow(500));
		assert(!t.allow(1999));
		assert(t.allow(2000)); // stamps 0..7 are exactly kWindowMs old and expire
		for (unsigned i = 1; i < kMaxPrimedPerWindow; ++i)
			assert(t.allow(2000 + i)); // stamps 2000..2007 fill a fresh window
		assert(!t.allow(2008));
	}
	{
		Throttle t;
		for (unsigned i = 0; i < kMaxPrimedPerWindow; ++i)
			assert(t.allow(0));
		assert(!t.allow(1));
		assert(t.allow(kWindowMs));   // the whole window expires
		assert(t.allow(kWindowMs));   // the new stamp joins it
		for (unsigned i = 2; i < kMaxPrimedPerWindow; ++i)
			assert(t.allow(kWindowMs)); // fill the remaining slots before testing refusal
		assert(!t.allow(kWindowMs + 1));
	}

	assert(kMaxPrimedPerSweep >= 1);
	assert(kBaseSweeps >= 1);

	// Minecraft-blast contents falloff: full destruction at the centre, zero at the edge, scaled by the
	// record's own contents maximum; a zero maximum means "not this kind of cargo" and does nothing.
	assert(blast_drop(900, 0.0, 4.0) == 900.0);
	assert(blast_drop(900, 2.0, 4.0) == 450.0);
	assert(blast_drop(900, 1.0, 4.0) == 675.0);
	assert(blast_drop(900, 3.9, 4.0) == 23.0);  // nearest integer rounding of the linear share
	assert(blast_drop(900, 0.01, 4.0) == 898.0);
	assert(blast_drop(900, 4.0, 4.0) == 0.0);   // outside the radius: untouched
	assert(blast_drop(900, 5.0, 4.0) == 0.0);
	assert(blast_drop(0, 0.0, 4.0) == 0.0);     // zero maximum: DS displays N/A, no cap exists
	assert(blast_drop(900, 0.0, 0.5) == 0.0);   // sub-block radius: refused outright
	assert(blast_drop(5, 3.9, 4.0) == 0.0);     // rounded share under 1 unit: no change

	// self-blast window: a parcel's own detonation (fuse plus margin) is absorbed, fresh damage afterwards is not
	assert(!within_self_blast(0, 12345));          // never primed: outside by definition
	assert(within_self_blast(1000, 1000 + kSelfBlastMs - 1));
	assert(!within_self_blast(1000, 1000 + kSelfBlastMs));
	assert(within_self_blast(1000, 1000));

	// the TNT block: the old +1 floated it; floor() alone puts the bottom flush with the surface
	{
		double mc[3] = {1754.55, 130.11, 157.72};
		int cell[3];
		block_cell(mc, cell);
		assert(cell[0] == 1754 && cell[1] == 130 && cell[2] == 157);
		double neg[3] = {-0.5, 63.0, -0.5};
		block_cell(neg, cell);
		assert(cell[0] == -1 && cell[1] == 63 && cell[2] == -1);
	}

	// very nearby blasts detonate at once, distant qualifying drops keep the standing fuse
	assert(detonate_immediately(0.0));
	assert(detonate_immediately(kImmediateM));
	assert(!detonate_immediately(kImmediateM + 0.01));

	// armed-block trip distance: cell centre back in DS space, one-cell round trip through both mappings
	{
		double fwd[3] = {1754.55, -157.72, 130.11};
		double mcw[3];
		to_minecraft(fwd, 0.0f, mcw);
		int cell[3];
		block_cell(mcw, cell);
		double back[3];
		ds_from_minecraft(cell[0], cell[1], cell[2], 0.0f, back);
		assert(near(back, 1754.5, -157.5, 130.5));
	}

	// armed-link trip threshold sits above gradual wear (-12 per observed step, two ticks at most per sweep pair)
	assert(25.0f > 24.0f);
	assert(kArmedTripDrop == 25.0f);

	// weapon-class detonation: gun/explosive-sized drops fire at once, melee-sized chunks light the burn
	assert(instant_hit_drop(900.0));
	assert(instant_hit_drop(100.0)); // verified smallest pistol hit
	assert(instant_hit_drop(96.0));  // verified smallest blast drop
	assert(!instant_hit_drop(89.9)); // anything smaller lights Minecraft's own fuse (the melee class)
	assert(!instant_hit_drop(25.0)); // the armed trip threshold itself, exactly
	assert(kInstantDropUnits > kArmedTripDrop);
	return 0;
}
