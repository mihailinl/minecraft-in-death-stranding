#include "blast_targets_policy.h"
#include <cassert>
#include <limits>

int main()
{
	using namespace blast_targets_policy;
	assert(enemy_radius(kDefaultEnemyRadius, 4.0f) == 12.0f);
	assert(enemy_radius(24.0f, 4.0f) == 24.0f);
	assert(enemy_radius(1.0f, 4.0f) == 6.0f);
	assert(enemy_radius(50.0f, 4.0f) == 30.0f);
	assert(enemy_radius(12.0f, 24.0f) == 36.0f);
	assert(enemy_radius(std::numeric_limits<float>::quiet_NaN(), 4.0f) == 12.0f);
	const double centre[3] = {1310.0, 1754.0, 198.0};
	const double at[3] = {1310.0, 1754.0, 198.0};
	const double edge[3] = {1313.0, 1758.0, 198.0};
	const double outside[3] = {1313.0, 1758.0, 198.1};
	const double above[3] = {1310.0, 1754.0, 204.0};
	const double invalid[3] = {std::numeric_limits<double>::quiet_NaN(), 1754.0, 198.0};
	assert(within_radius(centre, at, 0));
	assert(within_radius(centre, edge, 5));
	assert(!within_radius(centre, outside, 5));
	assert(!within_radius(centre, above, 5));
	assert(!within_radius(centre, invalid, 5));
	assert(!within_radius(centre, at, -1));
	assert(!within_radius(centre, at, std::numeric_limits<double>::infinity()));
	int ai_entity = 1, boss = 2, gazer = 3, overflow = 4;
	void *targets[3]{};
	int count = 0;
	assert(append_unique(&ai_entity, targets, count, 3));
	assert(!append_unique(&ai_entity, targets, count, 3)); // AI and BT registries can overlap
	assert(append_unique(&boss, targets, count, 3)); // boss absent from AI query
	assert(append_unique(&gazer, targets, count, 3));
	assert(!append_unique(&boss, targets, count, 3));
	assert(!append_unique(&overflow, targets, count, 3));
	assert(!append_unique(nullptr, targets, count, 3));
	assert(count == 3 && targets[0] == &ai_entity && targets[1] == &boss && targets[2] == &gazer);
	count = 0;
	assert(!append_unique(&boss, targets, count, 0));
	assert(count == 0);

	// Fill only the grenade centre/radius, preserving the resource, hit key, and other event fields.
	unsigned char event[0x80];
	std::fill(event, event + sizeof(event), static_cast<unsigned char>(0xa5));
	const Explosion blast = {{1310.0, 1754.0, 198.0}, 6.0f};
	assert(configure_explosion(event, blast));
	double origin[3];
	float radius = 0.0f;
	std::memcpy(origin, event + 0x28, sizeof(origin));
	std::memcpy(&radius, event + 0x40, sizeof(radius));
	assert(origin[0] == 1310.0 && origin[1] == 1754.0 && origin[2] == 198.0 && radius == 6.0f);
	for (int i = 0; i < 0x80; ++i)
		if (i < 0x28 || i >= 0x44)
			assert(event[i] == 0xa5);
	assert(!configure_explosion(nullptr, blast));
	Explosion bad = blast;
	bad.radius = 0;
	assert(!configure_explosion(event, bad));
	bad = blast;
	bad.origin[1] = std::numeric_limits<double>::quiet_NaN();
	assert(!configure_explosion(event, bad));
}
