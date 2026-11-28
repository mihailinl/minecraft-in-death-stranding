#include "block_cargo_registry.h"
#include <array>
#include <cassert>
#include <cstring>

int main()
{
	using namespace block_cargo;
	const auto *tnt = find("minecraft:tnt"), *dirt = find("minecraft:dirt");
	assert(tnt && dirt && !find("minecraft:unregistered"));
	assert(tnt->helper == 166116228 && dirt->helper == 1634851470);
	assert(std::strcmp(tnt->name, "TNT Block") == 0 && std::strcmp(dirt->name, "Dirt Block") == 0);
	assert(std::strcmp(tnt->description, "A cubic explosive of unknown origin. Bridges advises against shaking, dropping, or introducing it to a redstone signal.") == 0);
	assert(std::strcmp(dirt->description, "Ordinary soil exhibiting an inexplicably cubic structure. Of little strategic value, despite being structurally essential to another civilization.") == 0);
	assert(tnt->properties == Explosive && dirt->properties == None);
	assert(tnt->minecraftTnt && !dirt->minecraftTnt && !dirt->icon);
	assert(tnt->icon && std::strcmp(tnt->icon, "ut_ui_icon_mc_tnt_test") == 0);
	assert(native_damage_type(None) == 0 && native_damage_type(Fragile) == 1);
	assert(native_damage_type(Explosive) == 3 && native_damage_type(DoNotSubmerge) == 6);
	assert(native_damage_type(KeepFlat) == 7 && native_damage_type(Chilled) == 8);
	assert(native_damage_type(KeepWarm) == -1 && native_damage_type(VogEmitting) == -1);
	assert(native_damage_type(Explosive | Fragile) == -1);
	assert(full_contents(100, 100) && full_contents(900, 900));
	assert(!full_contents(50, 100) && !full_contents(899, 1500));
	std::array<unsigned char, 0x70> source{}, original{}, alias{};
	source.fill(0x5a); original = source; alias.fill(0xcc);
	copy_payload(alias.data(), source.data(), 0x12345678, 0x23456789, *tnt);
	assert(source == original); // vanilla item is immutable
	for (size_t i = 0; i < alias.size(); ++i)
	{
		if (i < 0x20) assert(alias[i] == 0xcc); // preserve constructed native header
		else if ((i >= 0x20 && i < 0x30) || i == 0x3c) continue;
		else assert(alias[i] == source[i]); // helper identity, maxima, contents, etc. unchanged
	}
	assert(alias[0x3c] == 3);
	copy_payload(alias.data(), source.data(), 1, 2, *dirt);
	assert(alias[0x3c] == 0); // explicit Normal; do not inherit helper properties
	uintptr_t name, description;
	std::memcpy(&name, alias.data() + 0x20, sizeof(name));
	std::memcpy(&description, alias.data() + 0x28, sizeof(description));
	assert(name == 1 && description == 2);
	std::array<unsigned char, 0x50> contents{}, contentsOriginal{}, privateContents{};
	contents.fill(0x5a); contentsOriginal = contents; privateContents.fill(0xcc);
	copy_icon_contents_payload(privateContents.data(), contents.data());
	assert(contents == contentsOriginal);
	for (size_t i = 0; i < contents.size(); ++i)
		assert(privateContents[i] == ((i < 0x20 || (i >= 0x38 && i < 0x40)) ? 0xcc : 0x5a));
	tnt_bridge_policy::Sample s;
	s.present = true; s.index = 42; s.actor = 0x6001; s.resource = 0x123456; s.name = dirt->helper;
	assert(block_cargo::same_helper_labelled(s, 42, 0x6001, 0x123456, 0x234567));
	assert(!may_prime(s, dirt, 42, 0x6001, 0x123456, 0x234567));
	assert(!may_prime(s, nullptr, 42, 0x6001, 0x123456, 0x234567)); // ordinary vanilla cargo
	s.resource = 0x234567;
	assert(block_cargo::same_helper_labelled(s, 42, 0x6001, 0x123456, 0x234567));
	assert(!block_cargo::same_helper_labelled(s, 42, 0x6002, 0x123456, 0x234567));
	assert(!block_cargo::same_helper_labelled(s, 43, 0x6001, 0x123456, 0x234567));
	s.resource = 0x345678;
	assert(!block_cargo::same_helper_labelled(s, 42, 0x6001, 0x123456, 0x234567));
	// A different helper type still uses the existing TNT damage thresholds.
	s.name = tnt->helper; s.contents = 900; s.pos[0] = 5;
	s.resource = 0x123456;
	assert(may_prime(s, tnt, 42, 0x6001, 0x123456, 0x234567));
	assert(!may_prime(s, tnt, 42, 0x6002, 0x123456, 0x234567));
	auto hit = s; hit.contents = 780;
	assert(tnt_bridge_policy::damage_event(s, hit, tnt->helper));
	assert(!tnt_bridge_policy::damage_event(s, hit)); // legacy default is not this helper
}
