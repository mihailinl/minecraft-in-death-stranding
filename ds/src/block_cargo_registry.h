#pragma once
#include "tnt_bridge_policy.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

// The only block-to-cargo configuration. Helper hashes are Personal raw-material
// entries from Workshop's DSDC baggage_rawmaterial export (not locked mission cargo).
namespace block_cargo
{
	enum Property : uint32_t
	{
		None = 0, Fragile = 1, Chilled = 2, KeepWarm = 4, Explosive = 8,
		KeepFlat = 16, DoNotSubmerge = 32, VogEmitting = 64
	};
	struct Definition
	{
		const char *block;
		uint32_t helper;
		const char *name;
		const char *description;
		uint32_t properties;
		const char *icon; // UITexture asset basename; nullptr keeps the vanilla helper icon
		bool minecraftTnt; // existing Minecraft fuse/attack behavior, independent of DS property
	};
	inline constexpr Definition registry[] = {
		{"minecraft:tnt", 166116228, "TNT Block",
		 "A cubic explosive of unknown origin. Bridges advises against shaking, dropping, or introducing it to a redstone signal.",
		 Explosive, "ut_ui_icon_mc_tnt_test", true}, // Ceramics (800)
		{"minecraft:dirt", 1634851470, "Dirt Block",
		 "Ordinary soil exhibiting an inexplicably cubic structure. Of little strategic value, despite being structurally essential to another civilization.",
		 None, nullptr, false}, // Ceramics (80)
	};
	// Native EDSGameBaggageListItem_ContentsDamageType, NOT a bitmask.
	// -1 means unsupported: never silently turn a requested property into Normal.
	constexpr int native_damage_type(uint32_t properties)
	{
		switch (properties)
		{
		case None: return 0;
		case Fragile: return 1;
		case Explosive: return 3; // Danger (antimatter bomb)
		case DoNotSubmerge: return 6; // LivingThing (vented cryptobiote container)
		case KeepFlat: return 7; // MustKeepHorizontally (pizza)
		case Chilled: return 8; // Cool
		default: return -1; // Keep Warm, Vog, or combinations need different engine mechanisms
		}
	}
	constexpr bool valid_registry()
	{
		for (const auto &d : registry)
			if (!d.block || !d.helper || !d.name || !d.description || native_damage_type(d.properties) < 0)
				return false;
		return true;
	}
	static_assert(valid_registry(), "Unsupported cargo property or incomplete block definition; see ds/CARGO_PIPELINE.md");
	inline const Definition *find(const char *id)
	{
		for (const auto &d : registry)
			if (std::strcmp(d.block, id) == 0) return &d;
		return nullptr;
	}
	inline bool same_helper(const tnt_bridge_policy::Sample &s, int row, uint32_t actor, uintptr_t resource)
	{
		return s.present && s.index == row && s.actor == actor && resource > 0x10000 && s.resource == resource;
	}
	inline bool same_helper_labelled(const tnt_bridge_policy::Sample &s, int row, uint32_t actor,
		uintptr_t source, uintptr_t alias)
	{
		return block_cargo::same_helper(s, row, actor, source) || (alias && block_cargo::same_helper(s, row, actor, alias));
	}
	inline bool may_prime(const tnt_bridge_policy::Sample &s, const Definition *definition,
		int row, uint32_t actor, uintptr_t source, uintptr_t alias)
	{
		return definition && definition->minecraftTnt && s.name == definition->helper
			&& block_cargo::same_helper_labelled(s, row, actor, source, alias);
	}
	inline bool full_contents(double contents, uint32_t maximum)
	{
		return std::isfinite(contents) && contents >= 0.0 && contents >= double(maximum) - 1.0;
	}
	inline void copy_payload(void *dest, const void *source, uintptr_t name, uintptr_t description, const Definition &d)
	{
		tnt_bridge_policy::copy_helper_label_payload(dest, source, name);
		auto *out = static_cast<unsigned char *>(dest);
		std::memcpy(out + 0x28, &description, sizeof(description));
		out[0x3c] = static_cast<uint8_t>(native_damage_type(d.properties));
	}
	// DSGameRawMaterialtListItem (0x50): retain the constructed header and native
	// String at +0x38; copy only its other payload fields. Never mutate the catalogue.
	inline void copy_icon_contents_payload(void *dest, const void *source)
	{
		auto *out = static_cast<unsigned char *>(dest);
		const auto *in = static_cast<const unsigned char *>(source);
		std::memcpy(out + 0x20, in + 0x20, 0x18);
		std::memcpy(out + 0x40, in + 0x40, 0x10);
	}
}
