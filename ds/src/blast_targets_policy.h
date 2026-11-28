#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>

namespace blast_targets_policy
{
	constexpr float kDefaultEnemyRadius = 12.0f;
	constexpr float kMinEnemyRadius = 6.0f;
	constexpr float kMaxEnemyRadius = 30.0f;

	inline float enemy_radius(float configured, float minecraft_radius)
	{
		if (!std::isfinite(configured))
			configured = kDefaultEnemyRadius;
		const float minimum = std::clamp(configured, kMinEnemyRadius, kMaxEnemyRadius);
		return std::isfinite(minecraft_radius) ? std::max(minimum, minecraft_radius * 1.5f) : minimum;
	}

	struct Explosion
	{
		double origin[3];
		float radius;
	};

	// DSAttackEventInfo: the grenade decoder reads centre +28 and radius +40.
	// Caller owns validation of the engine object and the exception boundary.
	inline bool configure_explosion(void *info, const Explosion &blast)
	{
		if (!info || !std::isfinite(blast.radius) || blast.radius <= 0.0f
			|| !std::isfinite(blast.origin[0]) || !std::isfinite(blast.origin[1]) || !std::isfinite(blast.origin[2]))
			return false;
		auto *bytes = static_cast<unsigned char *>(info);
		std::memcpy(bytes + 0x28, blast.origin, sizeof(blast.origin));
		std::memcpy(bytes + 0x40, &blast.radius, sizeof(blast.radius));
		return true;
	}

	inline bool within_radius(const double centre[3], const double position[3], double radius)
	{
		if (!std::isfinite(radius) || radius < 0.0)
			return false;
		const double dx = position[0] - centre[0], dy = position[1] - centre[1], dz = position[2] - centre[2];
		const double squared = dx * dx + dy * dy + dz * dz;
		return std::isfinite(squared) && squared <= radius * radius;
	}

	inline bool append_unique(void *entity, void **out, int &count, int capacity)
	{
		if (!entity || count < 0 || count >= capacity || std::find(out, out + count, entity) != out + count)
			return false;
		out[count++] = entity;
		return true;
	}
}
