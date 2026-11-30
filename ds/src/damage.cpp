#include "damage.h"
#include "host.h"
#include "log.h"
#include "physics.h"
#include "tnt_bridge.h"
#include "blast_targets_policy.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>

namespace damage
{
	namespace
	{
		// ---- engine (RVAs; Steam build 13300582, fingerprinted before first use) ----
		constexpr uintptr_t kMakeAttack = 0x298ac90;   // void *(Entity *instigator, u16 attackId): DS attack context
		constexpr uintptr_t kAttackInfo = 0x294ddf0;   // DSAttackEventInfo *(void *ctx): +8 u32 per-hit key, +0xE u8
		constexpr uintptr_t kMsgDamageCtor = 0x2314190; // (msg, link, damageType, amount, const vec4 *, float, float, int)
		constexpr uintptr_t kMsgFromHit = 0x2318810;   // (msg, const Hit *)
		constexpr uintptr_t kPostDamage = 0x298bab0;   // (Entity *victim, msg): queued on the EntityManager, deferred
		constexpr uintptr_t kLinkRelease = 0x2463390;  // (msg + 0x28)
		constexpr uintptr_t kFindComponent = 0x2361990; // EntityComponent *(Entity *, const RTTI *)
		constexpr uintptr_t kInRadius = 0x367df90;     // (EntArray *, const Entity *centre, float r, bool filter)
		constexpr uintptr_t kFree = 0x19d5870;
		// BTs are not necessarily registered with AIManagerGame. The live dolphin boss was in
		// DSCatcherManager but absent from its AI radius list (2026-11-19).
		constexpr uintptr_t kCatcherManager = 0x7bee060;
		constexpr uintptr_t kGazerManager = 0x7bebec0;
		constexpr uintptr_t kActorEntity = 0x2f3f980; // DsGameActorCommand::DSGetGameActorEntity(u32 id)
		constexpr uintptr_t kBloodDamage = 0x298c2e0; // float(const MsgDamage *, int): engine's blood-damage calculation
		// (Humanoid::IsKnockedDown is NOT used: it dereferences Humanoid+0x520 before any type check, and the entities with a
		// MULE component include non-humanoids — that crashed the game. Who is down is tracked from our own hits instead.)
		constexpr uintptr_t kDefaultDamageType = 0x7bc3b80;
		constexpr uintptr_t kWeaponSystem = 0x7beb0f8; // +0x60 count, +0x68 DSAttackParameter **
		constexpr uintptr_t kRttiMule = 0x4c116f0, kRttiDemens = 0x4c1abb0, kRttiGazer = 0x4bf7670, kRttiCatcher = 0x4c00720,
							kRttiAnimal = 0x4cc0d50;

		struct WorldPosition
		{
			double x, y, z;
		};
		struct alignas(16) Hit
		{
			void *pi;
			WorldPosition pos;
			float nrm[4];
			float frac;
			uint32_t pad;
			void *mat;
		};
		static_assert(sizeof(Hit) == 0x40, "Hit layout");
		struct EntArray
		{
			int32_t count, cap;
			void **data;
		};

		using FnMakeAttack = void *(*)(void *, uint16_t);
		using FnAttackInfo = void *(*)(void *);
		uint32_t g_hitKey = 0x4D430000; // "MC" + a counter: unique, non-zero hit keys
		using FnMsgCtor = void *(*)(void *, void *, const void *, float, const float *, float, float, int32_t);
		using FnMsgFromHit = void (*)(void *, const Hit *);
		using FnPost = void (*)(void *, const void *);
		using FnRelease = void (*)(void *);
		using FnFindComponent = void *(*)(void *, const void *);
		using FnInRadius = void *(*)(EntArray *, const void *, float, bool);
		using FnFree = void (*)(void *);
		using FnActorEntity = void *(*)(uint32_t);
		using FnBloodDamage = float (*)(const void *, int);
		using BlastContext = blast_targets_policy::Explosion;

		uintptr_t g_base = 0;
		template <class T>
		T fn(uintptr_t rva)
		{
			return reinterpret_cast<T>(g_base + rva);
		}

		bool g_checked = false, g_codeOk = false, g_broken = false;
		bool g_hurtNpcs = true, g_hurtSam = true, g_humansOff = false;
		float g_tntEnemyRadius = blast_targets_policy::kDefaultEnemyRadius;
		char g_status[320] = "attack table not read yet";
		Stats g_stats{};

		// chosen attack IDs (0 = none fits)
		uint16_t g_humanArrow = 0, g_humanTnt = 0, g_btArrow = 0, g_btTnt = 0, g_samNear = 0, g_samMid = 0, g_samBurn = 0;
		// stronger hits: a BT goes down to one Minecraft hit, a human is knocked out on the second
		uint16_t g_btStrong = 0;      // the bloodiest BT attack (blood grenade blast)
		uint16_t g_humanFinisher = 0; // the non-lethal attack with the most ConsciousDamage
		uint16_t g_humanMelee = 0;    // a sword: the player's own punch when it is non-lethal
		uint16_t g_humanLight = 0;    // a Minecraft mob's blow: the non-lethal attack with the least ConsciousDamage
		uint16_t g_toss = 0;          // an iron golem's fling: a harmless shove (blast wave / push: no damage, no consciousness)
		constexpr float kTossImpulse = 12.0f;   // impulse scale of the fling (MsgDamage +0x20)
		constexpr float kTossSeverity = 1.0f;   // impact severity of the fling (MsgDamage +0x24; the game passes -1 = from the attack)
		constexpr int kMobHitsToKnockOut = 6; // mob blows until a human goes down (the last one is the finisher)
		constexpr ULONGLONG kMobHitMemoryMs = 30000;
		constexpr int kBtPosts = 3;       // posts of g_btStrong per hit on a BT
		constexpr int kFinisherPosts = 6; // posts of g_humanFinisher on a human's second hit
		constexpr ULONGLONG kHitMemoryMs = 20000; // a human's hit count resets after this long unhit
		bool g_tableRead = false;

		uint64_t fnv(const uint8_t *p, size_t n)
		{
			uint64_t h = 0xcbf29ce484222325ull;
			for (size_t i = 0; i < n; ++i)
				h = (h ^ p[i]) * 0x100000001b3ull;
			return h;
		}

		bool check_code()
		{
			if (g_checked)
				return g_codeOk;
			g_checked = true;
			g_base = uintptr_t(GetModuleHandleW(nullptr));
			struct Region
			{
				uintptr_t rva;
				size_t size;
				uint64_t hash;
			};
			const Region regions[] = {
				{kMakeAttack, 0x20, 0x405eb9821c9598b4ull}, {kMsgDamageCtor, 0x20, 0x3c9e821ff5e69578ull},
				{kMsgFromHit, 0x20, 0xf89f27752bbd9c2bull}, {kPostDamage, 0x20, 0xf55d688598186ae0ull},
				{kLinkRelease, 0x20, 0xd835044f6951be9dull}, {kInRadius, 0x20, 0x918b48b1a9e2bc0dull},
				{kFindComponent, 0x20, 0x9cbe8a46af3a8a5aull},
				{kAttackInfo, 0x20, 0x208816c2438c70e1ull},
				{0x2992e7c, 0x7b, 0x7affc24a4f0df632ull}, // the game's own MsgDamage sequence (the BT hit helper)
				{0x2a91618, 0x9c, 0x0b8d826173b4d9d8ull}, // active Catcher entries: +88/+90, stride 110, Entity+20 ref
				{0x29a775f, 0x56, 0xdb31edc10e9e2ebcull}, // Gazer handle array +78/+80, shared lock +98
				{kActorEntity, 0x3b, 0x4663da99a35e938eull}, // handle -> actor -> live entity
				{0x22fa980, 0xbb, 0x08a5e8b205818572ull}, // handle resolver used by that binding
				{kBloodDamage, 0xe0, 0x3c95373ddd83387bull},
				{0x298c8b8, 0x108, 0xe5e8217544cbabf3ull}, // blood-grenade falloff uses the instigator's position
				{0x2909b30, 0x72, 0xef3b53eebadcf547ull}, // attack-event constructor clears centre/radius
				{0x29f0f51, 0x3e, 0x4bf5b97f2e63af74ull}, // Catcher decoder consumes event centre/radius
				{0x2a691e1, 0x29, 0xed4c920ad8236c35ull}, // Catcher health at component +13c
			};
			g_codeOk = true;
			for (const Region &r : regions)
				if (fnv(reinterpret_cast<const uint8_t *>(g_base + r.rva), r.size) != r.hash)
				{
					logf("damage: code at rva %llx differs from the analysed build: damage disabled", (unsigned long long)r.rva);
					g_codeOk = false;
				}
			return g_codeOk;
		}

		// ---- the attack table ----
		struct Param
		{
			uint16_t id;
			float damage, stamina, conscious, blood;
			uint8_t reaction;
		};

		bool read_param_raw(uint16_t id, Param &out)
		{
			__try
			{
				const char *ws = *reinterpret_cast<char *const *>(g_base + kWeaponSystem);
				if (ws == nullptr)
					return false;
				const int n = *reinterpret_cast<const int *>(ws + 0x60);
				const uint8_t *const *arr = *reinterpret_cast<const uint8_t *const *const *>(ws + 0x68);
				if (arr == nullptr || n <= 0 || n > 4096)
					return false;
				for (int i = 0; i < n; ++i)
				{
					const uint8_t *p = arr[i];
					if (p == nullptr || *reinterpret_cast<const uint16_t *>(p + 0x20) != id)
						continue;
					out.id = id;
					out.damage = *reinterpret_cast<const float *>(p + 0x24);
					out.stamina = *reinterpret_cast<const float *>(p + 0x28);
					out.conscious = *reinterpret_cast<const float *>(p + 0x2c);
					out.blood = *reinterpret_cast<const float *>(p + 0x48);
					out.reaction = *(p + 0x74);
					return true;
				}
				return false;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		/// The candidate that passes `ok` with the largest `score` (0 = none).
		template <size_t N, class Pred, class Score>
		uint16_t choose_best(const char *what, const uint16_t (&candidates)[N], Pred ok, Score score)
		{
			uint16_t best = 0;
			float best_score = -1.0f;
			for (uint16_t id : candidates)
			{
				Param p{};
				if (read_param_raw(id, p) && ok(p) && score(p) > best_score)
				{
					best = id;
					best_score = score(p);
				}
			}
			if (best == 0)
				logf("damage: no attack ID fits '%s'", what);
			return best;
		}

		/// The weakest attack in the whole table that hurts (health or blood) without knocking Sam about (reaction none or
		/// flinch): a burn tick.
		bool param_at_raw(int i, Param &out)
		{
			__try
			{
				const char *ws = *reinterpret_cast<char *const *>(g_base + kWeaponSystem);
				if (ws == nullptr)
					return false;
				const int n = *reinterpret_cast<const int *>(ws + 0x60);
				const uint8_t *const *arr = *reinterpret_cast<const uint8_t *const *const *>(ws + 0x68);
				if (arr == nullptr || i < 0 || i >= n || n > 4096 || arr[i] == nullptr)
					return false;
				const uint8_t *p = arr[i];
				out.id = *reinterpret_cast<const uint16_t *>(p + 0x20);
				out.damage = *reinterpret_cast<const float *>(p + 0x24);
				out.stamina = *reinterpret_cast<const float *>(p + 0x28);
				out.conscious = *reinterpret_cast<const float *>(p + 0x2c);
				out.blood = *reinterpret_cast<const float *>(p + 0x48);
				out.reaction = *(p + 0x74);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		uint16_t weakest_hurt()
		{
			Param best{};
			float best_score = 1e30f;
			for (int i = 0; i < 4096; ++i)
			{
				Param p{};
				if (!param_at_raw(i, p))
				{
					if (i > 0)
						break;
					continue;
				}
				const bool weak = (p.damage > 0.0f && p.damage <= 80.0f) || (p.blood > 0.0f && p.blood <= 150.0f);
				const float score = p.damage + p.blood;
				if (weak && p.reaction <= 1 && score < best_score)
				{
					best = p;
					best_score = score;
				}
			}
			if (best.id != 0)
				logf("damage: burn tick = attack %u (damage %.1f blood %.1f reaction %u)", best.id, best.damage, best.blood, best.reaction);
			return best.id;
		}

		template <size_t N, class Pred>
		uint16_t choose(const char *what, const uint16_t (&candidates)[N], Pred ok)
		{
			for (uint16_t id : candidates)
			{
				Param p{};
				if (read_param_raw(id, p) && ok(p))
					return id;
			}
			logf("damage: no attack ID fits '%s'", what);
			return 0;
		}

		bool read_table()
		{
			if (g_tableRead)
				return true;
			Param probe{};
			if (!read_param_raw(66, probe) && !read_param_raw(13, probe))
				return false; // weapon system not up yet (menus)
			const uint16_t dump[] = {13, 62, 63, 64, 65, 66, 67, 68, 69, 72, 73, 74, 75, 76, 77, 108, 258, 259, 279, 280, 281, 347, 350, 351,
				355, 357, 360, 362, 376, 378, 379, 380};
			for (uint16_t id : dump)
			{
				Param p{};
				if (read_param_raw(id, p))
					logf("ATTACK %3u damage %.3f stamina %.3f conscious %.3f blood %.3f reaction %u", id, p.damage, p.stamina, p.conscious,
						p.blood, p.reaction);
				else
					logf("ATTACK %3u not in table", id);
			}
			auto nonlethal = [](const Param &p) { return p.damage == 0.0f && p.conscious > 0.0f; };
			auto bloody = [](const Param &p) { return p.blood > 0.0f; };
			auto hurts = [](const Param &p) { return p.damage > 0.0f || p.blood > 0.0f; };
			const uint16_t human_arrow[] = {66, 67, 62, 63, 68, 69, 64, 65, 259, 258};
			const uint16_t human_tnt[] = {77, 76, 75, 74, 73, 72, 69, 68};
			const uint16_t bt_arrow[] = {66, 67, 68, 69, 360};
			const uint16_t bt_tnt[] = {77, 76, 75, 362, 360};
			const uint16_t sam_near[] = {108, 13, 355, 357, 347};
			const uint16_t sam_mid[] = {351, 350};
			const uint16_t sam_burn[] = {378, 379, 376, 380};
			g_humanArrow = choose("human arrow (non-lethal)", human_arrow, nonlethal);
			g_humanTnt = choose("human TNT (non-lethal)", human_tnt, nonlethal);
			g_btArrow = choose("BT arrow", bt_arrow, bloody);
			g_btTnt = choose("BT TNT", bt_tnt, bloody);
			g_samNear = choose("Sam near explosion", sam_near, hurts);
			g_samMid = choose("Sam blast wave", sam_mid, [](const Param &) { return true; });
			g_samBurn = weakest_hurt();
			if (g_samBurn == 0)
				g_samBurn = choose("Sam burn", sam_burn, hurts);
			// hits, not zones (378-380 are gas/electric zones): the player's punches and the rubber rounds
			const uint16_t human_hits[] = {279, 280, 281, 62, 63, 64, 65, 67, 68, 69, 72, 73, 74, 76, 77};
			const uint16_t punches[] = {279, 280, 281};
			const uint16_t bt_strong[] = {362, 360, 77, 76, 69, 68, 67};
			g_humanFinisher = choose_best("human finisher (non-lethal)", human_hits, nonlethal, [](const Param &p) { return p.conscious; });
			g_humanMelee = choose_best("human melee (non-lethal)", punches, nonlethal, [](const Param &p) { return p.conscious; });
			if (g_humanMelee == 0)
				g_humanMelee = g_humanArrow;
			const uint16_t toss[] = {351, 350};
			g_toss = choose("iron golem fling (harmless)", toss, [](const Param &p) { return p.damage == 0.0f && p.conscious == 0.0f; });
			const uint16_t light[] = {378, 379, 62, 63, 64, 65, 67, 68, 69, 279, 280};
			g_humanLight = choose_best("human light (mob blow)", light, nonlethal, [](const Param &p) { return -p.conscious; });
			if (g_humanLight == 0)
				g_humanLight = g_humanMelee;
			g_btStrong = choose_best("BT strong", bt_strong, bloody, [](const Param &p) { return p.blood; });
			if (g_btStrong == 0)
				g_btStrong = g_btArrow;
			std::snprintf(g_status, sizeof(g_status),
				"attack IDs: human arrow %u, TNT %u, melee %u, finisher %u x%d; BT %u x%d; Sam near %u, blast %u, burn %u", g_humanArrow,
				g_humanTnt, g_humanMelee, g_humanFinisher, kFinisherPosts, g_btStrong, kBtPosts, g_samNear, g_samMid, g_samBurn);
			logf("damage: %s", g_status);
			g_tableRead = true;
			return true;
		}

		// ---- posting a hit, the game's way (0x142992e7c..ef2) ----
		bool post_raw(void *victim, const Hit *hit, uint16_t attack, void *instigator, const float *impulse, float scale,
			float severity = -1.0f, const BlastContext *blast = nullptr)
		{
			__try
			{
				// A Minecraft blast is environmental, not a grenade centred on Sam. Passing Sam here
				// makes the native blood calculator reject a boss hit more than 4m away from HIM.
				// Targets have already been bounded by the real Minecraft blast radius.
				void *ctx = fn<FnMakeAttack>(kMakeAttack)(blast ? nullptr : instigator, attack);
				if (ctx == nullptr)
					return false;
				// as the game does (0x142992e5e..e74): the attack info carries a per-hit key; DSMuleDamageComponent
				// ignores a key it saw recently, so a 0 key lets only the first hit on a MULE land
				char *info = static_cast<char *>(fn<FnAttackInfo>(kAttackInfo)(ctx));
				if (blast && !blast_targets_policy::configure_explosion(info, *blast))
					return false;
				if (info != nullptr)
				{
					*reinterpret_cast<uint8_t *>(info + 0xE) = 0;
					*reinterpret_cast<uint32_t *>(info + 0x8) = ++g_hitKey;
				}
				alignas(16) uint8_t msg[0xB0] = {};
				fn<FnMsgCtor>(kMsgDamageCtor)(msg, *reinterpret_cast<void **>(static_cast<char *>(ctx) + 0xE8),
					reinterpret_cast<const void *>(g_base + kDefaultDamageType), 0.0f, impulse, scale, severity, -1);
				fn<FnMsgFromHit>(kMsgFromHit)(msg, hit);
				if (blast)
				{
					g_stats.tnt_bt_engine_damage = fn<FnBloodDamage>(kBloodDamage)(msg, 0);
					if (!std::isfinite(g_stats.tnt_bt_engine_damage) || g_stats.tnt_bt_engine_damage <= 0.0f)
					{
						logf("BT TNT: engine blood damage %.3f; no damage message posted", g_stats.tnt_bt_engine_damage);
						fn<FnRelease>(kLinkRelease)(msg + 0x28);
						return false;
					}
				}
				fn<FnPost>(kPostDamage)(victim, msg);
				fn<FnRelease>(kLinkRelease)(msg + 0x28);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_broken = true;
				return false;
			}
		}

		enum class Kind
		{
			None,
			Human,
			BT,
			Animal,
		};

		Kind classify_raw(void *e)
		{
			__try
			{
				if (e == nullptr || (*reinterpret_cast<const uint64_t *>(static_cast<char *>(e) + 0x88) & 0x80))
					return Kind::None; // dead
				auto find = fn<FnFindComponent>(kFindComponent);
				auto rtti = [](uintptr_t rva) { return reinterpret_cast<const void *>(g_base + rva); };
				if (find(e, rtti(kRttiGazer)) || find(e, rtti(kRttiCatcher)))
					return Kind::BT;
				if (find(e, rtti(kRttiMule)) || find(e, rtti(kRttiDemens)))
					return Kind::Human;
				if (find(e, rtti(kRttiAnimal)))
					return Kind::Animal;
				return Kind::None;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return Kind::None;
			}
		}

		bool is_dead_raw(void *e)
		{
			__try
			{
				return (*reinterpret_cast<const uint64_t *>(static_cast<char *>(e) + 0x88) & 0x80) != 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}


		bool feet_raw(void *e, WorldPosition &out)
		{
			__try
			{
				out = *reinterpret_cast<const WorldPosition *>(static_cast<char *>(e) + 0xC8);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		int in_radius_raw(const WorldPosition *centre, float r, void **out, int max_out)
		{
			__try
			{
				EntArray a{};
				// the worker only reads centre+0xC8 (an Entity's position) with filter off: a fake centre entity
				fn<FnInRadius>(kInRadius)(&a, reinterpret_cast<const char *>(centre) - 0xC8, r, false);
				int n = 0;
				for (int i = 0; i < a.count && n < max_out; ++i)
					out[n++] = a.data[i];
				if (a.data != nullptr)
					fn<FnFree>(kFree)(a.data);
				return n;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_broken = true;
				return 0;
			}
		}

		void append_bt(const WorldPosition &centre, float radius, void *entity, void **out, int &count, int max_out)
		{
			if (entity == nullptr || count >= max_out || classify_raw(entity) != Kind::BT
				|| std::find(out, out + count, entity) != out + count)
				return;
			WorldPosition p{};
			if (!feet_raw(entity, p))
				return;
			const double c[3] = {centre.x, centre.y, centre.z}, pos[3] = {p.x, p.y, p.z};
			if (blast_targets_policy::within_radius(c, pos, radius))
				blast_targets_policy::append_unique(entity, out, count, max_out);
		}

		bool append_catchers(const WorldPosition &centre, float radius, void **out, int &count, int max_out)
		{
			char *manager = *reinterpret_cast<char **>(g_base + kCatcherManager);
			if (manager == nullptr)
				return true;
			// Same critical section used by GetActiveCatcherHealth; never block the render thread.
			auto *lock = reinterpret_cast<CRITICAL_SECTION *>(manager + 0xe8);
			if (!TryEnterCriticalSection(lock))
				return false;
			__try
			{
				const int n = *reinterpret_cast<const int *>(manager + 0x88);
				const char *entries = *reinterpret_cast<const char **>(manager + 0x90);
				if (n < 0 || n > 1024 || (n != 0 && entries == nullptr))
				{
					g_broken = true;
					logf("damage: invalid Catcher registry; damage disabled");
					return false;
				}
				for (int i = 0; i < n && count < max_out; ++i)
				{
					const char *entry = entries + i * 0x110;
					const uintptr_t ref = *reinterpret_cast<const uintptr_t *>(entry);
					if (ref >= 0x10020 && entry[0xf0] == 0)
						append_bt(centre, radius, reinterpret_cast<void *>(ref - 0x20), out, count, max_out);
				}
			}
			__finally
			{
				LeaveCriticalSection(lock);
			}
			return true;
		}

		bool append_gazers(const WorldPosition &centre, float radius, void **out, int &count, int max_out)
		{
			char *manager = *reinterpret_cast<char **>(g_base + kGazerManager);
			if (manager == nullptr)
				return true;
			auto *lock = reinterpret_cast<SRWLOCK *>(manager + 0x98);
			if (!TryAcquireSRWLockShared(lock))
				return false;
			__try
			{
				const int n = *reinterpret_cast<const int *>(manager + 0x78);
				const uint32_t *handles = *reinterpret_cast<const uint32_t **>(manager + 0x80);
				if (n < 0 || n > 4096 || (n != 0 && handles == nullptr))
				{
					g_broken = true;
					logf("damage: invalid Gazer registry; damage disabled");
					return false;
				}
				for (int i = 0; i < n && count < max_out; ++i)
					append_bt(centre, radius, fn<FnActorEntity>(kActorEntity)(handles[i]), out, count, max_out);
			}
			__finally
			{
				ReleaseSRWLockShared(lock);
			}
			return true;
		}

		bool append_bts_raw(const WorldPosition &centre, float radius, void **out, int &count, int max_out)
		{
			__try
			{
				return append_catchers(centre, radius, out, count, max_out)
					&& append_gazers(centre, radius, out, count, max_out);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_broken = true;
				logf("damage: BT registry fault; damage disabled");
				return false;
			}
		}

		bool ready()
		{
			return !g_broken && check_code() && read_table();
		}

		void *sam_entity(const game::Snapshot &s)
		{
			return reinterpret_cast<void *>(s.sam_ptr);
		}

		// a human that dies of a hit means the attack wasn't non-lethal after all: stop hurting humans
		struct Watch
		{
			void *entity;
			int frames;
		};
		std::deque<Watch> g_watch;

		enum class Source
		{
			Arrow,
			Tnt,
			Melee,
		};
		const char *source_name(Source src)
		{
			return src == Source::Arrow ? "arrow" : src == Source::Tnt ? "TNT" : "sword";
		}

		// more posts of one attack, one per frame (several in one frame may count as one hit)
		struct Followup
		{
			void *victim;
			Kind kind;
			uint16_t id;
			Hit hit;
			float impulse[4];
			void *sam;
			int remaining;
			bool explosion = false;
			BlastContext blast{};
		};
		std::deque<Followup> g_followups;

		bool catcher_health_raw(void *entity, void *expected_component, void *&component, float &health)
		{
			__try
			{
				component = fn<FnFindComponent>(kFindComponent)(entity, reinterpret_cast<const void *>(g_base + kRttiCatcher));
				if (!component || (expected_component && component != expected_component))
					return false;
				health = *reinterpret_cast<const float *>(static_cast<const char *>(component) + 0x13c);
				return std::isfinite(health) && health >= 0.0f;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		struct BtHealthWatch
		{
			void *entity, *component;
			float before;
			ULONGLONG tick;
		};
		std::deque<BtHealthWatch> g_btHealth;

		void sample_bt_health()
		{
			const ULONGLONG now = GetTickCount64();
			while (!g_btHealth.empty() && now - g_btHealth.front().tick >= 250)
			{
				const BtHealthWatch w = g_btHealth.front();
				g_btHealth.pop_front();
				void *component = nullptr;
				float after = 0.0f;
				// Never carry a health observation through a long pause/load or a component replacement.
				if (now - w.tick <= 1500 && catcher_health_raw(w.entity, w.component, component, after))
				{
					g_stats.bt_health_before = w.before;
					g_stats.bt_health_after = after;
					g_stats.bt_health_sample = true;
					logf("BT TNT health %p: %.3f -> %.3f (observed delta %.3f)", w.entity, w.before, after, w.before - after);
				}
			}
		}

		struct HitCount
		{
			int hits;
			ULONGLONG last;
		};
		std::unordered_map<void *, HitCount> g_hitCounts;
		std::unordered_map<void *, ULONGLONG> g_finished; // humans knocked out by our 2nd hit: left alone for a minute
		struct MobCount
		{
			int blows;
			ULONGLONG last;
		};
		std::unordered_map<void *, MobCount> g_mobHits;
		bool recently_finished(void *e)
		{
			const auto it = g_finished.find(e);
			return it != g_finished.end() && GetTickCount64() - it->second < 60000;
		}

		// recent hits, for the red flash (dsmc.cpp)
		RecentHit g_recent[8];
		int g_recentNext = 0;

		void remember(void *victim, Kind kind)
		{
			g_recent[g_recentNext++ % 8] = {victim, kind == Kind::BT, GetTickCount64()};
		}

		/// `force_id`: this attack `force_posts` times instead of the arrow/sword/TNT two-hit rule (mob blows).
		bool hurt(void *victim, Kind kind, const WorldPosition &at, const float dir[3], Source src, void *sam, uint16_t force_id = 0,
			int force_posts = 1, const BlastContext *blast = nullptr)
		{
			uint16_t id = 0;
			int posts = 1, nth = 0;
			if (kind == Kind::Human && !g_humansOff && force_id != 0)
			{
				id = force_id;
				posts = force_posts;
			}
			else if (kind == Kind::Human && !g_humansOff)
			{
				const ULONGLONG now = GetTickCount64();
				HitCount &hc = g_hitCounts[victim];
				if (now - hc.last > kHitMemoryMs)
					hc.hits = 0;
				hc.last = now;
				nth = ++hc.hits;
				if (nth >= 2 && g_humanFinisher != 0)
				{
					g_finished[victim] = now;
					id = g_humanFinisher; // the second hit: consciousness surely down to zero
					posts = kFinisherPosts;
					++g_stats.finishers;
				}
				else
					id = src == Source::Tnt ? g_humanTnt : src == Source::Melee ? g_humanMelee : g_humanArrow;
			}
			else if (kind == Kind::BT)
			{
				id = g_btStrong; // one hit: a blood grenade's worth, several times over
				posts = kBtPosts;
			}
			if (id == 0)
				return false;
			Followup f{};
			f.victim = victim;
			f.kind = kind;
			f.id = id;
			f.hit.pos = at;
			f.hit.nrm[0] = -dir[0];
			f.hit.nrm[1] = -dir[1];
			f.hit.nrm[2] = -dir[2];
			f.impulse[0] = dir[0];
			f.impulse[1] = dir[1];
			f.impulse[2] = dir[2];
			f.sam = sam;
			f.explosion = kind == Kind::BT && src == Source::Tnt && blast;
			if (f.explosion)
				f.blast = *blast;
			void *health_component = nullptr;
			float health_before = 0.0f;
			const bool watch_health = f.explosion && g_btHealth.size() < 8
				&& catcher_health_raw(victim, nullptr, health_component, health_before);
			alignas(16) float impulse[4] = {dir[0], dir[1], dir[2], 0.0f};
			if (!post_raw(victim, &f.hit, id, sam, impulse, 1.0f, -1.0f, f.explosion ? &f.blast : nullptr))
				return false;
			if (watch_health)
				g_btHealth.push_back({victim, health_component, health_before, GetTickCount64()});
			if (posts > 1)
			{
				f.remaining = posts - 1;
				g_followups.push_back(f);
			}
			remember(victim, kind);
			if (kind == Kind::Human)
			{
				++g_stats.knocked_out;
				g_watch.push_back({victim, 0});
			}
			logf("HIT %s %p #%d with attack %u x%d (%s)", kind == Kind::Human ? "human" : "BT", victim, nth, id, posts, source_name(src));
			return true;
		}

		/// One queued follow-up post per victim per frame.
		void post_followups()
		{
			for (auto it = g_followups.begin(); it != g_followups.end();)
			{
				if (is_dead_raw(it->victim) || (it->kind == Kind::Human && g_humansOff))
				{
					it = g_followups.erase(it);
					continue;
				}
				alignas(16) float impulse[4] = {it->impulse[0], it->impulse[1], it->impulse[2], 0.0f};
				post_raw(it->victim, &it->hit, it->id, it->sam, impulse, 1.0f, -1.0f, it->explosion ? &it->blast : nullptr);
				it = --it->remaining <= 0 ? g_followups.erase(it) : std::next(it);
			}
		}

		bool position_raw(void *e, double out[3])
		{
			__try
			{
				const auto *p = reinterpret_cast<const double *>(static_cast<char *>(e) + 0xC8);
				out[0] = p[0];
				out[1] = p[1];
				out[2] = p[2];
				return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		int g_meleeRequests = 0;

		// ---- inputs from the link ----
		struct Shot
		{
			double from[3], to[3]; // DS
			int id;
		};
		std::deque<Shot> g_shots;
		struct Blast
		{
			double ds[3];
			float radius;
			unsigned bt_waits = 0;
		};
		std::deque<Blast> g_blasts;
		std::unordered_map<int, std::pair<WorldPosition, int>> g_projectiles; // id -> last DS position, frames unseen
		std::unordered_map<long long, int> g_hot; // Minecraft hot blocks: 1 fire, 2 lava
		ULONGLONG g_nextBurn = 0, g_burnUntil = 0;
		bool g_samOnFire = false;

		long long block_key(int x, int y, int z)
		{
			return ((long long)(x & 0x1FFFFF) << 42) | ((long long)(y & 0x1FFFFF) << 21) | (long long)(z & 0x1FFFFF);
		}

		WorldPosition to_ds(double x, double y, double z)
		{
			return {x, -z, y - double(host::y_offset())};
		}

		/// kind 1 fire, 2 lava, 0 clear
		void parse_hot_list(const std::string &m, const char *key, int kind)
		{
			const size_t at = m.find(key);
			if (at == std::string::npos)
				return;
			const char *p = m.c_str() + at + std::strlen(key);
			int v[3], n = 0;
			while (*p && *p != ']')
			{
				char *end = nullptr;
				const long x = std::strtol(p, &end, 10);
				if (end == p)
					break;
				v[n++] = int(x);
				if (n == 3)
				{
					if (kind != 0)
						g_hot[block_key(v[0], v[1], v[2])] = kind;
					else
						g_hot.erase(block_key(v[0], v[1], v[2]));
					n = 0;
				}
				p = end;
				while (*p == ',' || *p == ' ')
					++p;
			}
		}
	}

	void on_explosion(double x, double y, double z, float radius)
	{
		const WorldPosition p = to_ds(x, y, z);
		g_blasts.push_back({{p.x, p.y, p.z}, radius});
	}

	void on_projectiles(const std::string &m)
	{
		// [[id,"kind",x,y,z],...]
		size_t at = m.find("\"p\":[");
		if (at == std::string::npos)
			return;
		const char *p = m.c_str() + at + 5;
		for (auto &[id, last] : g_projectiles)
			++last.second;
		while ((p = std::strchr(p, '[')) != nullptr)
		{
			++p;
			char *end = nullptr;
			const int id = int(std::strtol(p, &end, 10));
			const char *q = std::strchr(end, ',');
			if (q == nullptr)
				break;
			q = std::strchr(q + 1, ','); // skip the kind string
			if (q == nullptr)
				break;
			double c[3];
			if (std::sscanf(q + 1, "%lf,%lf,%lf", &c[0], &c[1], &c[2]) != 3)
				break;
			const WorldPosition now = to_ds(c[0], c[1], c[2]);
			auto it = g_projectiles.find(id);
			if (it != g_projectiles.end())
			{
				const WorldPosition &was = it->second.first;
				g_shots.push_back({{was.x, was.y, was.z}, {now.x, now.y, now.z}, id});
				it->second = {now, 0};
			}
			else
				g_projectiles.emplace(id, std::make_pair(now, 0));
			p = std::strchr(q, ']');
			if (p == nullptr)
				break;
		}
		for (auto it = g_projectiles.begin(); it != g_projectiles.end();)
			it = it->second.second > 40 ? g_projectiles.erase(it) : std::next(it);
	}

	void on_hot(const std::string &m)
	{
		parse_hot_list(m, "\"lava\":[", 2);
		parse_hot_list(m, "\"fire\":[", 1);
		parse_hot_list(m, "\"soul\":[", 1);
		parse_hot_list(m, "\"clear\":[", 0);
	}

	void frame(const game::Snapshot &s)
	{
		if (!s.ok || physics::thread_slot() == 0)
			return;
		const bool any = (g_hurtNpcs || g_hurtSam) && ready();
		void *sam = sam_entity(s);

		// humans hit earlier: did one die? (non-lethal or nothing)
		for (auto it = g_watch.begin(); it != g_watch.end();)
		{
			if (is_dead_raw(it->entity))
			{
				++g_stats.killed;
				g_humansOff = true;
				logf("damage: a human hit by Minecraft DIED (%p): human damage switched off", it->entity);
				it = g_watch.erase(it);
			}
			else
				it = ++it->frames > 300 ? g_watch.erase(it) : std::next(it);
		}

		if (any)
			post_followups();
		if (any)
			sample_bt_health();
		for (auto it = g_hitCounts.begin(); it != g_hitCounts.end();)
			it = GetTickCount64() - it->second.last > kHitMemoryMs ? g_hitCounts.erase(it) : std::next(it);
		for (auto it = g_finished.begin(); it != g_finished.end();)
			it = GetTickCount64() - it->second > 60000 ? g_finished.erase(it) : std::next(it);

		// sword swings: what is right in front of Sam
		for (; g_meleeRequests > 0; --g_meleeRequests)
		{
			if (!any || sam == nullptr)
				continue;
			const float *cf = s.cam.col[1];
			const double fl = std::sqrt(double(cf[0]) * cf[0] + double(cf[1]) * cf[1]);
			if (fl < 1e-3)
				continue;
			const double fx = cf[0] / fl, fy = cf[1] / fl;
			double from[3] = {s.sam.pos[0], s.sam.pos[1], s.sam.pos[2] + 1.55};
			const double to[3] = {from[0] + fx * 3.5, from[1] + fy * 3.5, from[2]};
			void *target = nullptr;
			Kind target_kind = Kind::None;
			WorldPosition at{};
			for (int attempt = 0; attempt < 2 && target == nullptr; ++attempt)
			{
				physics::Hit h;
				if (!physics::intersect_line(from, to, 54, nullptr, h) || !h.hit)
					break;
				if (h.entity == sam)
				{
					// leaving Sam's own hitbox: go on from just past it
					const double left = std::sqrt((to[0] - h.pos[0]) * (to[0] - h.pos[0]) + (to[1] - h.pos[1]) * (to[1] - h.pos[1]));
					if (left < 0.35)
						break;
					from[0] = h.pos[0] + fx * 0.3;
					from[1] = h.pos[1] + fy * 0.3;
					continue;
				}
				const Kind kind = classify_raw(h.entity);
				if (kind == Kind::Human || kind == Kind::BT)
				{
					target = h.entity;
					target_kind = kind;
					at = {h.pos[0], h.pos[1], h.pos[2]};
				}
				else if (tnt_bridge::on_tnt_attack_hit(h.entity, false)) // melee into an armed TNT lights the burn
				{
					++g_stats.tnt_hits;
					break;
				}
				break;
			}
			if (target == nullptr && g_hurtNpcs)
			{
				// nothing on the line: the nearest human/BT within reach and 60 degrees of where Sam faces
				const WorldPosition c = {s.sam.pos[0] + fx * 1.5, s.sam.pos[1] + fy * 1.5, s.sam.pos[2] + 1.0};
				void *found[32];
				const int n = in_radius_raw(&c, 2.5f, found, 32);
				double best = 1e9;
				for (int i = 0; i < n; ++i)
				{
					double p[3];
					if (found[i] == sam || !position_raw(found[i], p))
						continue;
					const double dx = p[0] - s.sam.pos[0], dy = p[1] - s.sam.pos[1], d = std::sqrt(dx * dx + dy * dy);
					if (d > 3.5 || d < 1e-3 || (dx * fx + dy * fy) / d < 0.5)
						continue;
					const Kind kind = classify_raw(found[i]);
					if ((kind == Kind::Human || kind == Kind::BT) && d < best)
					{
						best = d;
						target = found[i];
						target_kind = kind;
						at = {p[0], p[1], p[2] + 1.2};
					}
				}
			}
			if (target != nullptr)
			{
				const float dir[3] = {float(fx), float(fy), 0.0f};
				hurt(target, target_kind, at, dir, Source::Melee, sam);
				++g_stats.melee_hits;
			}
		}

		// arrows: trace each step of each projectile through DS on the bullet layer (world + character hitboxes)
		while (!g_shots.empty())
		{
			Shot sh = g_shots.front();
			g_shots.pop_front();
			if (!any)
				continue;
			for (int attempt = 0; attempt < 2; ++attempt)
			{
				physics::Hit h;
				if (!physics::intersect_line(sh.from, sh.to, 54, nullptr, h) || !h.hit)
					break;
				if (h.entity == sam && sam != nullptr)
				{
					// leaving Sam's own hitbox: go on from just past it
					double d[3] = {sh.to[0] - h.pos[0], sh.to[1] - h.pos[1], sh.to[2] - h.pos[2]};
					const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
					if (l < 0.35)
						break;
					for (int k = 0; k < 3; ++k)
						sh.from[k] = h.pos[k] + d[k] / l * 0.3;
					continue;
				}
				const Kind kind = classify_raw(h.entity);
				if (kind == Kind::Human || kind == Kind::BT)
				{
					if (!g_hurtNpcs)
						continue; // human damage switched off: the arrow just goes on
					float dir[3] = {float(sh.to[0] - sh.from[0]), float(sh.to[1] - sh.from[1]), float(sh.to[2] - sh.from[2])};
					const float l = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]) + 1e-4f;
					for (float &v : dir)
						v /= l;
					hurt(h.entity, kind, {h.pos[0], h.pos[1], h.pos[2]}, dir, Source::Arrow, sam);
					++g_stats.arrow_hits;
					// the arrow stays in whoever it hit (Minecraft coordinates)
					char msg[160];
					std::snprintf(msg, sizeof(msg), "{\"t\":\"projhit\",\"id\":%d,\"pos\":[%.3f,%.3f,%.3f],\"stick\":true}", sh.id, h.pos[0],
						h.pos[2] + double(host::y_offset()), -h.pos[1]);
					host::send_raw(msg);
					g_projectiles.erase(sh.id);
				}
				else if (tnt_bridge::on_tnt_attack_hit(h.entity, true)) // ranged into an armed TNT: fires at once
				{
					++g_stats.tnt_hits;
					g_projectiles.erase(sh.id); // the block detonates now: no stick report, the shot ends here
				}
				break;
			}
		}

		// TNT
		while (!g_blasts.empty())
		{
			Blast b = g_blasts.front();
			g_blasts.pop_front();
			if (!any)
				continue;
			const WorldPosition c = {b.ds[0], b.ds[1], b.ds[2]};
			if (g_hurtNpcs)
			{
				void *found[256];
				const float radius = blast_targets_policy::enemy_radius(g_tntEnemyRadius, b.radius);
				const BlastContext blast = {{c.x, c.y, c.z}, radius};
				int n = in_radius_raw(&c, radius, found, 64);
				if (!append_bts_raw(c, radius, found, n, 256))
				{
					if (g_broken)
						break;
					// Snapshot locks busy: retry BEFORE any damage/cargo effects, so nothing is posted twice.
					if (++b.bt_waits <= 30)
					{
						g_blasts.push_front(b);
						break;
					}
					logf("damage: BT registry busy for 30 frames; explosion using available targets only");
				}
				for (int i = 0; i < n; ++i)
				{
					if (found[i] == sam)
						continue;
					const Kind kind = classify_raw(found[i]);
					if (kind != Kind::Human && kind != Kind::BT)
						continue;
					WorldPosition p{};
					if (!feet_raw(found[i], p))
						continue;
					float dir[3] = {float(p.x - c.x), float(p.y - c.y), float(p.z - c.z)};
					const float l = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]) + 1e-4f;
					for (float &v : dir)
						v /= l;
					if (kind == Kind::BT)
						++g_stats.tnt_bt_targets;
					if (hurt(found[i], kind, {p.x, p.y, p.z + 1.0}, dir, Source::Tnt, sam, 0, 1, &blast))
					{
						++g_stats.tnt_hits;
						if (kind == Kind::BT)
							++g_stats.tnt_bt_posts;
					}
				}
			}
			if (g_hurtSam && sam != nullptr)
			{
				const double dx = s.sam.pos[0] - c.x, dy = s.sam.pos[1] - c.y, dz = s.sam.pos[2] + 1.0 - c.z;
				const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
				const uint16_t id = d <= 3.0 ? g_samNear : d <= 6.0 ? g_samMid : 0;
				if (id != 0)
				{
					alignas(16) float dir[4] = {float(dx / (d + 1e-4)), float(dy / (d + 1e-4)), float(dz / (d + 1e-4)), 0.0f};
					Hit h{};
					h.pos = {s.sam.pos[0], s.sam.pos[1], s.sam.pos[2] + 1.0};
					for (int k = 0; k < 3; ++k)
						h.nrm[k] = -dir[k];
					if (post_raw(sam, &h, id, nullptr, dir, d <= 3.0 ? 1.0f : 0.5f))
					{
						++g_stats.sam_hits;
						logf("HIT Sam: explosion %.1f m away, attack %u", d, id);
					}
				}
			}
			// Minecraft's blast also explodes DS cargo: contents damage with linear falloff, through the
			// cargo bridge module (the same verified table reader). The TNT bridge picks those drops up
			// afterwards; the throttle bounds the chain this creates.
			tnt_bridge::on_minecraft_blast(b.ds, b.radius);
		}

		// Minecraft's fire rules, roughly: stepping in fire sets Sam burning until 4 s after he leaves it, lava 8 s; while
		// burning he takes a small hit every second (two in lava), and Minecraft draws the flames on him ("samfire")
		{
			const ULONGLONG now = GetTickCount64();
			int in = 0;
			if (!g_hot.empty())
			{
				const float y_off = host::y_offset();
				const int bx = int(std::floor(s.sam.pos[0])), bz = int(std::floor(-s.sam.pos[1]));
				const int by = int(std::floor(s.sam.pos[2] + y_off + 0.05));
				for (int dy = -1; dy <= 1; ++dy)
				{
					const auto it = g_hot.find(block_key(bx, by + dy, bz));
					// the block under his feet only counts as lava (Nether lava lies where the ground was)
					if (it != g_hot.end() && (dy >= 0 || it->second == 2))
						in = std::max(in, it->second);
				}
			}
			if (in != 0)
				g_burnUntil = std::max(g_burnUntil, now + (in == 2 ? 8000 : 4000));
			const bool burning = now < g_burnUntil;
			if (burning != g_samOnFire)
			{
				g_samOnFire = burning;
				host::send_raw(burning ? "{\"t\":\"samfire\",\"on\":true}" : "{\"t\":\"samfire\",\"on\":false}");
				logf("Sam %s", burning ? "catches fire" : "stops burning");
			}
			if (burning && any && g_hurtSam && sam != nullptr && g_samBurn != 0 && now >= g_nextBurn)
			{
				alignas(16) float zero[4] = {};
				Hit h{};
				h.pos = {s.sam.pos[0], s.sam.pos[1], s.sam.pos[2] + 0.8};
				h.nrm[2] = 1.0f;
				for (int k = 0; k < (in == 2 ? 2 : 1); ++k)
					if (post_raw(sam, &h, g_samBurn, nullptr, zero, 0.0f))
						++g_stats.burns;
				g_nextBurn = now + 1000;
			}
		}
		g_stats.ready = g_tableRead && !g_broken && g_codeOk;
	}

	void on_melee()
	{
		if (g_meleeRequests < 4)
			++g_meleeRequests;
	}

	int recent_hits(RecentHit *out, int max_out, unsigned long long within_ms)
	{
		const ULONGLONG now = GetTickCount64();
		int n = 0;
		for (int i = 0; i < 8 && n < max_out; ++i)
		{
			const RecentHit &r = g_recent[(g_recentNext - 1 - i + 64) % 8];
			if (r.entity != nullptr && now - r.tick <= within_ms)
				out[n++] = r;
		}
		return n;
	}

	bool entity_position(void *entity, double out[3])
	{
		return entity != nullptr && position_raw(entity, out);
	}

	void set_hurt_npcs(bool on)
	{
		g_hurtNpcs = on; // a human death switches humans off until the game restarts, whatever this says
		logf("Minecraft weapons hurt DS characters: %s", on ? "on" : "off");
	}

	bool hurt_npcs()
	{
		return g_hurtNpcs;
	}

	void set_hurt_sam(bool on)
	{
		g_hurtSam = on;
		logf("explosions and fire hurt Sam: %s", on ? "on" : "off");
	}

	bool hurt_sam()
	{
		return g_hurtSam;
	}

	float tnt_enemy_radius()
	{
		return g_tntEnemyRadius;
	}

	void set_tnt_enemy_radius(float metres)
	{
		if (!std::isfinite(metres))
			return;
		g_tntEnemyRadius = std::clamp(metres, blast_targets_policy::kMinEnemyRadius, blast_targets_policy::kMaxEnemyRadius);
		logf("TNT minimum enemy radius: %.1f m (Sam's blast ranges unchanged)", g_tntEnemyRadius);
	}

	bool engine_ready()
	{
		return ready();
	}

	int humans_near(const double centre[3], float radius, void **out, int max_out)
	{
		if (!ready())
			return 0;
		const WorldPosition c = {centre[0], centre[1], centre[2]};
		void *found[128];
		const int n = in_radius_raw(&c, radius, found, 128);
		int k = 0;
		for (int i = 0; i < n && k < max_out; ++i)
			if (classify_raw(found[i]) == Kind::Human && !recently_finished(found[i]))
				out[k++] = found[i];
		return k;
	}

	bool entity_feet(void *entity, double out[3])
	{
		WorldPosition p{};
		if (entity == nullptr || !feet_raw(entity, p))
			return false;
		out[0] = p.x;
		out[1] = p.y;
		out[2] = p.z;
		return true;
	}

	bool hit_human(void *entity, const double at[3], const float dir[3], bool explosion, int blows)
	{
		if (!ready() || g_humansOff || classify_raw(entity) != Kind::Human)
			return false;
		const int before = g_stats.knocked_out;
		if (explosion)
		{
			// a creeper: like TNT, the second blast knocks out
			hurt(entity, Kind::Human, {at[0], at[1], at[2]}, dir, Source::Tnt, nullptr);
			return g_stats.knocked_out != before;
		}
		// zombies, skeletons, spiders...: light blows, the sixth one knocks out
		const ULONGLONG now = GetTickCount64();
		MobCount &mc = g_mobHits[entity];
		if (now - mc.last > kMobHitMemoryMs)
			mc.blows = 0;
		mc.last = now;
		mc.blows += std::max(1, blows);
		const bool finish = mc.blows >= kMobHitsToKnockOut && g_humanFinisher != 0;
		hurt(entity, Kind::Human, {at[0], at[1], at[2]}, dir, Source::Melee, nullptr, finish ? g_humanFinisher : g_humanLight,
			finish ? kFinisherPosts : 1);
		if (finish)
		{
			g_finished[entity] = now;
			mc.blows = 0;
		}
		logf("mob blow %d/%d on human %p%s", finish ? kMobHitsToKnockOut : mc.blows, kMobHitsToKnockOut, entity, finish ? ": knocked out" : "");
		return g_stats.knocked_out != before;
	}

	bool toss_human(void *entity, const double at[3], const float dir[3])
	{
		if (!ready() || g_humansOff || g_toss == 0 || classify_raw(entity) != Kind::Human)
			return false;
		// up and away from the golem, like Minecraft's iron golem throws its target
		float imp[4] = {dir[0] * 0.45f, dir[1] * 0.45f, 1.0f, 0.0f};
		const float l = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
		for (int k = 0; k < 3; ++k)
			imp[k] /= l;
		Hit h{};
		h.pos = {at[0], at[1], at[2]};
		h.nrm[0] = -imp[0];
		h.nrm[1] = -imp[1];
		h.nrm[2] = -imp[2];
		alignas(16) float impulse[4] = {imp[0], imp[1], imp[2], 0.0f};
		if (!post_raw(entity, &h, g_toss, nullptr, impulse, kTossImpulse, kTossSeverity))
			return false;
		remember(entity, Kind::Human);
		logf("TOSS human %p with attack %u (impulse x%.1f)", entity, g_toss, kTossImpulse);
		return true;
	}

	Stats stats()
	{
		return g_stats;
	}

	const char *status()
	{
		if (g_broken)
			return "damage: a call faulted, disabled";
		if (g_humansOff)
			return "damage: a hit human died, human damage OFF (BTs and Sam still on)";
		return g_status;
	}
}
